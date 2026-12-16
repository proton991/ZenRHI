#include "ZenRHI/RHICommandListExecutor.h"
#include "ZenFoundation/Templates/HeapVector.h"
#include <condition_variable>
#if defined(ZEN_WIN32)
#    include <Windows.h>
#endif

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

// The render owner is the only producer. The queue owns captures until
// cancellation or dequeue. Release them outside the mutex (RHI cleanup may run).
class RHIPipelineWorkers
{
public:
    explicit RHIPipelineWorkers(uint32_t count)
    {
        m_tasks.reserve(kCapacity);
        m_threads.reserve(count);
        for (uint32_t i = 0; i < count; ++i)
        {
            m_threads.emplace_back(&RHIPipelineWorkers::Run, this);
        }
    }

    RHIJobAdmissionResult Submit(RHIPipelineJob* job, std::function<void()> execute)
    {
        RHIJobAdmissionResult result{RHIJobAdmission::eQueueFull,
                                     MakeRHIError(RHIErrorCode::eCancelled, "Pipeline queue full", __FILE__, __LINE__)};
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_stopping)
            {
                result.admission = RHIJobAdmission::eClosed;
            }
            else if (m_tasks.size() + m_active < kCapacity)
            {
                m_tasks.push_back({job, std::move(execute)});
                result = {RHIJobAdmission::eAccepted, {}};
            }
        }
        if (result)
        {
            m_available.notify_one();
        }
        return result;
    }

    bool Update(RHIPipelineJob* job, bool cancel)
    {
        Task removed;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            const auto                  found =
                std::find_if(m_tasks.begin(), m_tasks.end(), [job](const Task& task) { return task.job == job; });
            if (found != m_tasks.end())
            {
                if (cancel)
                {
                    removed = std::move(*found);
                    m_tasks.erase(found);
                    if (m_tasks.empty() && m_active == 0)
                    {
                        m_idle.notify_all();
                    }
                }
                else
                {
                    std::rotate(m_tasks.begin(), found, found + 1);
                }
            }
        }
        return removed.job != nullptr;
    }

    void Drain()
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_idle.wait(lock, [this] { return m_tasks.empty() && m_active == 0; });
    }

    void Stop()
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_stopping = true;
        }
        m_available.notify_all();
        for (std::thread& thread : m_threads)
        {
            thread.join();
        }
#if defined(ZEN_WIN32)
        ZEN_RHI_LOG_INFO("Pipeline workers count={} cpu_us={}", m_threads.size(), m_cpuUs.load());
#endif
    }

private:
    void Run()
    {
#if defined(ZEN_WIN32)
        SetThreadDescription(GetCurrentThread(), L"RHIPipeline");
#endif
        std::unique_lock<std::mutex> lock(m_mutex);
        for (;;)
        {
            m_available.wait(lock, [this] { return m_stopping || !m_tasks.empty(); });
            if (m_tasks.empty())
            {
                break;
            }
            Task task = std::move(m_tasks.front());
            m_tasks.erase(m_tasks.begin());
            ++m_active;
            lock.unlock();
            task.execute();
            task.execute = {};
            lock.lock();
            --m_active;
            if (m_tasks.empty() && m_active == 0)
            {
                m_idle.notify_all();
            }
        }
        lock.unlock();
#if defined(ZEN_WIN32)
        FILETIME creation{}, exitTime{}, kernel{}, user{};
        if (GetThreadTimes(GetCurrentThread(), &creation, &exitTime, &kernel, &user))
        {
            const uint64_t kernelTicks = (uint64_t(kernel.dwHighDateTime) << 32) | kernel.dwLowDateTime;
            const uint64_t userTicks   = (uint64_t(user.dwHighDateTime) << 32) | user.dwLowDateTime;
            m_cpuUs.fetch_add((kernelTicks + userTicks) / 10);
        }
#endif
    }

    struct Task
    {
        RHIPipelineJob*       job{};
        std::function<void()> execute;
    };
    static constexpr size_t kCapacity = 32;
    HeapVector<Task>        m_tasks;
    HeapVector<std::thread> m_threads;
    std::mutex              m_mutex;
    std::condition_variable m_available;
    std::condition_variable m_idle;
    size_t                  m_active{};
    bool                    m_stopping{};
    std::atomic<uint64_t>   m_cpuUs{};
};

uint32_t RHICommandListExecutor::StartPipelineWorkers(uint32_t requested)
{
    uint32_t count = 0;
    if (std::this_thread::get_id() == m_renderThread && !m_destroyed && !m_pipelineWorkers && m_runtime->thread.IsThreaded()
        && m_backend->SupportsPipelineWorkers() && !AreSubmissionsBlocked())
    {
        count = std::min({requested, 16u, std::max(1u, std::thread::hardware_concurrency() / 2)});
        if (count)
        {
            m_pipelineWorkers = std::make_shared<RHIPipelineWorkers>(count);
        }
    }
    return count;
}

void RHICommandListExecutor::DrainPipelineWorkers()
{
    if (m_pipelineWorkers)
    {
        m_pipelineWorkers->Drain();
    }
}

void RHICommandListExecutor::StopPipelineWorkers()
{
    if (std::this_thread::get_id() == m_renderThread && m_pipelineWorkers)
    {
        m_pipelineWorkers->Stop();
        m_pipelineWorkers.reset();
    }
}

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
        if (abandoned.load(std::memory_order_acquire) || owner.AreSubmissionsBlocked()
            || owner.m_backend->AreSubmissionsBlocked())
        {
            Cancelled(RHIErrorOr(owner.GetTerminalError(), owner.m_backend->GetTerminalError()));
        }
        else
        {
            const Clock::time_point begin  = Clock::now();
            RHIResult<RHIPipeline*> result = Create(*owner.m_backend, request);
            timing.queueUs                 = std::chrono::duration_cast<std::chrono::microseconds>(begin - queued).count();
            timing.creationUs = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - begin).count();
            if (runtime->thread.IsCurrentThread())
            {
                owner.PublishSubmissionStatus();
            }
            else if (owner.m_backend->AreSubmissionsBlocked())
            {
                runtime->thread.DispatchCleanup([&owner] { owner.PublishSubmissionStatus(); });
            }
            pipeline       = RHIResourcePtr<RHIPipeline>::Adopt(result.GetValueOr(nullptr));
            RHIError cause = result.GetError();
            if (owner.AreSubmissionsBlocked() || owner.m_backend->AreSubmissionsBlocked())
            {
                cause = RHIErrorOr(cause, RHIErrorOr(owner.GetTerminalError(), owner.m_backend->GetTerminalError()));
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

    void Cancelled(RHIError cause = {})
    {
        Finish(RHIErrorOr(RHIErrorOr(cause, runtime->thread.GetFailure()),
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

    std::weak_ptr<RHIPipelineWorkers> workers;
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
        const std::shared_ptr<RHIPipelineWorkers> workers = m_job->workers.lock();
        if (workers && workers->Update(m_job.Get(), true))
        {
            m_job->Cancelled();
        }
        m_job.Reset();
    }
}

void RHIPipelineTicket::Promote()
{
    if (m_job && !IsReady())
    {
        const std::shared_ptr<RHIPipelineWorkers> workers = m_job->workers.lock();
        if (workers)
        {
            workers->Update(m_job.Get(), false);
        }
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
            Promote();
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
        // Overrides create a shader (and intern descriptor layouts). Ray tracing
        // builds a binding table. Both still require the ordered backend owner.
        if (m_pipelineWorkers && constants.empty() && !std::is_same_v<Info, RHIRayTracingPipelineCreateInfo>)
        {
            job->workers = m_pipelineWorkers;
            result       = m_pipelineWorkers->Submit(job.Get(), std::move(execute));
        }
        else
        {
            result = m_runtime->thread.DispatchChecked(std::move(execute), [job] { job->Cancelled(); }, false);
        }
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
