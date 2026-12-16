#include "ZenRHI/RHICommandListExecutor.h"

namespace zen
{
namespace
{
using Specializations = std::span<const RHIShaderCreateInfo::Specialization>;

bool ValidLayout(const RHIGfxPipelineCreateInfo& info, const RHIDeviceRuntime* runtime, uint32_t maxColors)
{
    const RHIRenderingLayout* layout = info.pRenderingLayout;
    bool valid = layout && layout->numColorRenderTargets <= std::min<uint32_t>(MAX_NUM_COLOR_ATTACHMENTS, maxColors)
              && info.states.colorBlendState.attachmentIdx <= MAX_NUM_COLOR_ATTACHMENTS;
    for (uint32_t index = 0; valid && index < layout->GetTotalNumRenderTargets(); ++index)
    {
        const RHIRenderTarget& target =
            index < layout->numColorRenderTargets ? layout->colorRenderTargets[index] : layout->depthStencilRenderTarget;
        valid = (!target.pTexture || target.pTexture->GetRuntime() == runtime)
             && (!target.pTextureView
                 || (target.pTexture && target.pTextureView->GetRuntime() == runtime
                     && target.pTextureView->GetTexture() == target.pTexture));
    }
    return valid;
}

struct GraphicsRequest
{
    GraphicsRequest(const RHIGfxPipelineCreateInfo& info, Specializations constants) :
        states(info.states), layout(*info.pRenderingLayout)
    {
        // Textures own their views. No pointer into the caller's layout survives dispatch.
        for (uint32_t index = 0; index < layout.numColorRenderTargets; ++index)
        {
            textures[index].Reset(layout.colorRenderTargets[index].pTexture);
        }
        if (layout.hasDepthStencilRT)
        {
            textures[MAX_NUM_COLOR_ATTACHMENTS].Reset(layout.depthStencilRenderTarget.pTexture);
        }
        for (const RHIShaderCreateInfo::Specialization& constant : constants)
        {
            overrides.push_back(constant);
        }
    }

    RHIGfxPipelineStates                                states;
    RHIRenderingLayout                                  layout;
    RHIResourcePtr<RHITexture>                          textures[MAX_NUM_COLOR_ATTACHMENTS + 1];
    SmallVector<RHIShaderCreateInfo::Specialization, 8> overrides;
};
} // namespace

// The worker (or its cancellation callback) is the sole writer. The ticket is the
// single consumer. A dropped ticket leaves the queued job owning all remaining references.
struct RHIPipelineJob final : RefCounted
{
    explicit RHIPipelineJob(RHIShader* source) : runtime(source->GetRuntime()), shader(source)
    {
        if (runtime->thread.IsThreaded())
        {
            event.emplace();
        }
    }

    RHIResult<RHIPipeline*> Create(DynamicRHI& backend, const GraphicsRequest& request)
    {
        RHIError failure;
        if (!request.overrides.empty())
        {
            RHIShaderCreateInfo info = shader->GetCreateInfo();
            for (const RHIShaderCreateInfo::Specialization& constant : request.overrides)
            {
                info.SetSpecialization(constant.first, constant.second);
            }
            const RHIResult<RHIShader*> result = backend.CreateShaderChecked(info);
            shader                             = RHIResourcePtr<RHIShader>::Adopt(result.GetValueOr(nullptr));
            failure                            = result.GetError();
        }
        return shader ? backend.CreatePipelineChecked(RHIGfxPipelineCreateInfo{shader.Get(), request.states, &request.layout})
                      : RHIResult<RHIPipeline*>(RHIErrorOr(
                            failure, MakeRHIError(RHIErrorCode::eBackendFailure, "CreateShader", __FILE__, __LINE__)));
    }

    template <class Request> void Execute(RHICommandListExecutor& owner, const Request& request)
    {
        if (!abandoned.load(std::memory_order_acquire))
        {
            const Clock::time_point begin  = Clock::now();
            RHIResult<RHIPipeline*> result = Create(*owner.m_backend, request);
            timing.queueUs                 = std::chrono::duration_cast<std::chrono::microseconds>(begin - queued).count();
            timing.creationUs = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - begin).count();
            owner.PublishSubmissionStatus();
            pipeline       = RHIResourcePtr<RHIPipeline>::Adopt(result.GetValueOr(nullptr));
            RHIError cause = result.GetError();
            if (owner.AreSubmissionsBlocked())
            {
                cause = RHIErrorOr(cause, owner.GetTerminalError());
                pipeline.Reset();
            }
            if (!pipeline)
            {
                cause = RHIErrorOr(cause, MakeRHIError(RHIErrorCode::eBackendFailure, "CreatePipeline", __FILE__, __LINE__));
            }
            Finish(cause);
        }
    }

    template <class Request> RHIResult<RHIPipeline*> Create(DynamicRHI& backend, const Request& request)
    {
        return backend.CreatePipelineChecked(request);
    }

    void Cancelled()
    {
        Finish(RHIErrorOr(runtime->thread.GetFailure(),
                          MakeRHIError(RHIErrorCode::eCancelled, "Pipeline creation cancelled", __FILE__, __LINE__)));
    }

    void Finish(RHIError cause)
    {
        shader.Reset();
        error = cause;
        ready.store(true, std::memory_order_release);
        if (event)
        {
            event->Signal();
        }
    }

    using Clock = std::chrono::steady_clock;
    Clock::time_point             queued{Clock::now()};
    RHIPipelineTiming             timing;
    RHIDeviceRuntimePtr           runtime;
    RHIResourcePtr<RHIShader>     shader;
    std::atomic<bool>             abandoned{false};
    std::atomic<bool>             ready{false};
    std::optional<RHIThreadEvent> event;
    RHIResourcePtr<RHIPipeline>   pipeline;
    RHIError                      error;
};

RHIPipelineTicket::RHIPipelineTicket()                                   = default;
RHIPipelineTicket::RHIPipelineTicket(RHIPipelineTicket&& other) noexcept = default;

RHIPipelineTicket& RHIPipelineTicket::operator=(RHIPipelineTicket&& other) noexcept
{
    if (this != &other)
    {
        Cancel();
        m_job = std::move(other.m_job);
    }
    return *this;
}

RHIPipelineTicket::~RHIPipelineTicket()
{
    Cancel();
}

void RHIPipelineTicket::Cancel()
{
    if (m_job)
    {
        m_job->abandoned.store(true, std::memory_order_release);
        m_job.Reset();
    }
}

bool RHIPipelineTicket::IsValid() const
{
    return m_job != nullptr;
}

bool RHIPipelineTicket::IsReady() const
{
    return m_job && m_job->ready.load(std::memory_order_acquire);
}

RHIWaitResult RHIPipelineTicket::Take(RHIResourcePtr<RHIPipeline>& output, bool wait, RHIPipelineTiming* timing)
{
    RHIWaitResult result;
    if (!m_job)
    {
        result = {RHIWaitOutcome::eFailed,
                  MakeRHIError(RHIErrorCode::eInvalidArgument, "Empty pipeline ticket", __FILE__, __LINE__)};
    }
    else
    {
        RHIThread& worker = m_job->runtime->thread;
        if (wait && m_job->event && !IsReady() && !worker.IsCurrentThread())
        {
            RHIWorkerTimer timer(RHIWorkerTime::eCallerBlocked);
            m_job->event->Wait("Pipeline creation", worker.GetActivity());
        }
        if (IsReady())
        {
            if (timing)
            {
                *timing = m_job->timing;
            }
            result = {m_job->error.IsFailure() ? RHIWaitOutcome::eFailed : RHIWaitOutcome::eCompleted, m_job->error};
            if (result)
            {
                output = std::move(m_job->pipeline);
            }
            m_job.Reset();
        }
    }
    return result;
}

template <class Info> RHIJobAdmissionResult RHICommandListExecutor::QueuePipeline(const Info&        info,
                                                                                  RHIPipelineTicket& ticket,
                                                                                  Specializations    constants)
{
    RHIJobAdmissionResult result{RHIJobAdmission::eFailed,
                                 MakeRHIError(RHIErrorCode::eInvalidArgument, "Pipeline request", __FILE__, __LINE__)};
    const bool            owner = std::this_thread::get_id() == m_renderThread;
    bool                  valid = false;
    if (AreSubmissionsBlocked())
    {
        result.error = GetTerminalError();
    }
    else if (owner && m_destroyed)
    {
        result = {RHIJobAdmission::eClosed,
                  MakeRHIError(RHIErrorCode::eCancelled, "RHI executor shutdown", __FILE__, __LINE__)};
    }
    else if (owner && !ticket.IsValid() && info.pShader && info.pShader->GetRuntime() == m_runtime.Get())
    {
        valid = true;
        if constexpr (std::is_same_v<Info, RHIGfxPipelineCreateInfo>)
        {
            valid = ValidLayout(info, m_runtime.Get(), m_gpuInfo.maxColorAttachments);
        }
    }
    if (valid)
    {
        RefCountPtr<RHIPipelineJob> job = MakeRefCountPtr<RHIPipelineJob>(info.pShader);
        std::function<void()>       execute;
        if constexpr (std::is_same_v<Info, RHIGfxPipelineCreateInfo>)
        {
            execute = [this, job, request = GraphicsRequest(info, constants)] {
                job->Execute(*this, request);
            };
        }
        else
        {
            execute = [this, job, info] {
                job->Execute(*this, info);
            };
        }
        result = m_runtime->thread.DispatchChecked(std::move(execute), [job] { job->Cancelled(); }, false);
        if (result)
        {
            ticket.m_job = std::move(job);
        }
    }
    return result;
}

RHIJobAdmissionResult RHICommandListExecutor::TryCreatePipeline(const RHIComputePipelineCreateInfo& info,
                                                                RHIPipelineTicket&                  ticket)
{
    return QueuePipeline(info, ticket);
}

RHIJobAdmissionResult RHICommandListExecutor::TryCreatePipeline(const RHIRayTracingPipelineCreateInfo& info,
                                                                RHIPipelineTicket&                     ticket)
{
    return QueuePipeline(info, ticket);
}

RHIJobAdmissionResult RHICommandListExecutor::TryCreatePipeline(const RHIGfxPipelineCreateInfo& info,
                                                                RHIPipelineTicket&              ticket,
                                                                Specializations                 constants)
{
    return QueuePipeline(info, ticket, constants);
}
} // namespace zen
