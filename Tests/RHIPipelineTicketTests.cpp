#include "ZenRHI/TestSupport/FakeRHI.h"
#include <gtest/gtest.h>

namespace zen
{
namespace
{
struct Backend : test::fake::TestRHI
{
    explicit Backend(test::fake::DestructionLog& log) : TestRHI(log) {}
    using TestRHI::CreatePipeline;
    bool concurrent{};
    bool SupportsPipelineWorkers() const override
    {
        return concurrent;
    }
    test::fake::RHISubmissionGate* gate{nullptr};
    uint64_t                       createdId{0};
    uint64_t                       specializedId{0};
    RHIError                       graphicsFailure;
    int64_t                        aspects{0};
    float                          lineWidth{0};

    RHIPipeline* CreatePipeline(const RHIComputePipelineCreateInfo& info) override
    {
        if (!concurrent)
        {
            GetRuntime().thread.CheckOwnership();
        }
        if (gate)
        {
            gate->OnSubmission();
        }
        RHIPipeline* result = TestRHI::CreatePipeline(info);
        createdId           = result ? result->GetStableId() : 0;
        return result;
    }

    RHIPipeline* CreatePipeline(const RHIGfxPipelineCreateInfo& info) override
    {
        GetRuntime().thread.CheckOwnership();
        if (info.pRenderingLayout->hasDepthStencilRT)
        {
            aspects = info.pRenderingLayout->depthStencilRenderTarget.GetAspects();
        }
        lineWidth = info.states.rasterizationState.lineWidth;
        return TestRHI::CreatePipeline(info);
    }

    RHIResult<RHIPipeline*> CreatePipelineChecked(const RHIGfxPipelineCreateInfo& info) override
    {
        specializedId = info.pShader->GetStableId();
        return graphicsFailure.IsFailure() ? RHIResult<RHIPipeline*>(graphicsFailure)
                                           : RHIResult<RHIPipeline*>(CreatePipeline(info));
    }
};

struct Device
{
    explicit Device(RHIExecutionMode mode = RHIExecutionMode::eThreaded) : executor(backend, mode) {}
    ~Device()
    {
        gate.Open();
    }
    bool HoldWorker()
    {
        return worker.Dispatch([this] { gate.OnSubmission(); })
            && gate.entered.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    }
    test::fake::RHISubmissionGate gate;
    test::fake::DestructionLog    destroyed;
    Backend*                      backend{ZEN_NEW() Backend(destroyed)};
    RHICommandListExecutor        executor;
    RHIResourcePtr<RHIShader>     shader{RHIResourcePtr<RHIShader>::Adopt(executor.CreateShader({}))};
    RHIThread&                    worker{backend->GetRuntime().thread};
};

TEST(RHIPipelineTicketTest, InlinePublishesOneResultAndRetainsShader)
{
    Device            device(RHIExecutionMode::eInline);
    RHIPipelineTicket ticket;
    const uint64_t    shaderId = device.shader->GetStableId();
    ASSERT_TRUE(device.executor.TryCreatePipeline(RHIComputePipelineCreateInfo{device.shader.Get()}, ticket));
    device.shader.Reset();
    EXPECT_TRUE(ticket.IsReady());
    RHIResourcePtr<RHIPipeline> output;
    ASSERT_TRUE(ticket.Take(output));
    EXPECT_EQ(output->GetShader()->GetStableId(), shaderId);
    EXPECT_EQ(ticket.Take(output).error.code, RHIErrorCode::eInvalidArgument);
    output.Reset();
    EXPECT_TRUE(device.destroyed.contains(shaderId));
}

TEST(RHIPipelineTicketTest, CaptureOwnsLayoutTextureAndSpecializationWhileQueued)
{
    Device               device;
    RHITextureCreateInfo textureInfo;
    textureInfo.type                   = RHITextureType::e2D;
    textureInfo.format                 = DataFormat::eD32SFloatS8UInt;
    RHIResourcePtr<RHITexture> texture = RHIResourcePtr<RHITexture>::Adopt(device.executor.CreateTexture(textureInfo));
    RHITextureViewCreateInfo   viewInfo;
    viewInfo.type   = textureInfo.type;
    viewInfo.format = textureInfo.format;
    viewInfo.aspect.SetFlag(RHITextureAspectFlagBits::eStencil);
    RHITextureView* view = device.executor.CreateTextureView(texture.Get(), viewInfo);
    ASSERT_NE(view, nullptr);
    const uint64_t textureId = texture->GetStableId();
    ASSERT_TRUE(device.HoldWorker());
    RHIPipelineTicket ticket;
    {
        RHIRenderingLayout layout;
        layout.AddDepthStencilRenderTarget(view, RHIRenderTargetLoadOp::eLoad, RHIRenderTargetStoreOp::eStore);
        RHIGfxPipelineCreateInfo info{device.shader.Get(), {}, &layout};
        info.states.rasterizationState.lineWidth = 4;
        RHIShaderCreateInfo::Specialization constants[]{{123, 1.5f}};
        ASSERT_TRUE(device.executor.TryCreatePipeline(info, ticket, constants));
        constants[0].second = 15;
        layout.Reset();
        info.states.rasterizationState.lineWidth = 1;
    }
    texture.Reset();
    device.shader.Reset();
    RHIResourcePtr<RHIPipeline> pipeline;
    EXPECT_EQ(ticket.Take(pipeline).outcome, RHIWaitOutcome::eIncomplete);
    device.gate.Open();
    ASSERT_TRUE(ticket.Take(pipeline, true));
    EXPECT_EQ(device.backend->lineWidth, 4);
    EXPECT_EQ(device.backend->aspects, int64_t(RHITextureAspectFlagBits::eStencil));
    const RHIShaderCreateInfo shaderInfo = pipeline->GetShader()->GetCreateInfo();
    ASSERT_EQ(shaderInfo.specializationConstants.size(), 1);
    EXPECT_EQ(shaderInfo.specializationConstants[0].second, RHIShaderSpecializationValue(1.5f));
    device.executor.FlushRHIThread();
    EXPECT_TRUE(device.destroyed.contains(textureId));
}

TEST(RHIPipelineTicketTest, ParallelQueueReclaimsCancelledSlotsAndDoesNotWaitOnPresentation)
{
    Device device;
    device.backend->concurrent = true;
    ASSERT_EQ(device.executor.StartPipelineWorkers(1), 1u);
    test::fake::RHISubmissionGate compile;
    device.backend->gate = &compile;
    ASSERT_TRUE(device.HoldWorker());
    RHIPipelineTicket                  tickets[32];
    const RHIComputePipelineCreateInfo info{device.shader.Get()};
    for (RHIPipelineTicket& ticket : tickets)
    {
        ASSERT_TRUE(device.executor.TryCreatePipeline(info, ticket));
    }
    ASSERT_EQ(compile.entered.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    RHIPipelineTicket urgent;
    EXPECT_EQ(device.executor.TryCreatePipeline(info, urgent).admission, RHIJobAdmission::eQueueFull);
    tickets[1].Cancel();
    ASSERT_TRUE(device.executor.TryCreatePipeline(info, urgent));
    for (RHIPipelineTicket& ticket : tickets)
    {
        ticket.Cancel();
    }
    compile.Open();
    RHIResourcePtr<RHIPipeline> result;
    ASSERT_TRUE(urgent.Take(result, true));
    EXPECT_EQ(device.backend->pipelineCount, 2u);
    device.gate.Open();
    device.executor.StopPipelineWorkers();
    EXPECT_TRUE(compile.releasedInTime);
}

TEST(RHIPipelineTicketTest, ParallelDeviceFailureDiscardsLateResultAndRejectsQueuedWork)
{
    Device device;
    device.backend->concurrent = true;
    ASSERT_EQ(device.executor.StartPipelineWorkers(1), 1u);
    device.backend->gate = &device.gate;
    RHIPipelineTicket                  running;
    RHIPipelineTicket                  waiting;
    const RHIComputePipelineCreateInfo info{device.shader.Get()};
    ASSERT_TRUE(device.executor.TryCreatePipeline(info, running));
    ASSERT_EQ(device.gate.entered.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    ASSERT_TRUE(device.executor.TryCreatePipeline(info, waiting));
    device.worker.Fail(MakeRHIError(RHIErrorCode::eDeviceLost, "Parallel loss", __FILE__, __LINE__));
    device.gate.Open();
    RHIResourcePtr<RHIPipeline> result;
    EXPECT_STREQ(running.Take(result, true).error.operation, "Parallel loss");
    EXPECT_STREQ(waiting.Take(result, true).error.operation, "Parallel loss");
    EXPECT_FALSE(result);
    EXPECT_EQ(device.backend->pipelineCount, 1u);
}

TEST(RHIPipelineTicketTest, CopiesRayGroupsBeforeHandoff)
{
    Device              device;
    RHIShaderCreateInfo shaderInfo;
    shaderInfo.spirv = MakeRefCountPtr<RHIShaderGroupSPIRV>();
    const uint8_t code[]{1, 2, 3, 4};
    shaderInfo.spirv->AppendStageSPIRV(RHIShaderStage::eRayGeneration, code);
    device.shader = RHIResourcePtr<RHIShader>::Adopt(device.executor.CreateShader(shaderInfo));
    ASSERT_TRUE(device.HoldWorker());
    RHIPipelineTicket               ticket;
    RHIRayTracingPipelineCreateInfo info;
    info.pShader = device.shader.Get();
    info.groups.push_back({RHIRayTracingShaderGroupType::eRayGeneration, 0});
    ASSERT_TRUE(device.executor.TryCreatePipeline(info, ticket));
    info.groups.clear();
    device.shader.Reset();
    device.gate.Open();
    RHIResourcePtr<RHIPipeline> output;
    ASSERT_TRUE(ticket.Take(output, true));
    EXPECT_EQ(output->GetType(), RHIPipelineType::eRayTracing);
}

TEST(RHIPipelineTicketTest, AbandonmentDuringCreationAndBeforeExecutionReleasesEverythingAtShutdown)
{
    Device device;
    device.backend->gate = &device.gate;
    RHIPipelineTicket            running;
    RHIComputePipelineCreateInfo info{device.shader.Get()};
    const uint64_t               shaderId = device.shader->GetStableId();
    ASSERT_TRUE(device.executor.TryCreatePipeline(info, running));
    ASSERT_EQ(device.gate.entered.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    {
        RHIPipelineTicket queued;
        // Displace a running job, then one which has not started.
        for (uint32_t index = 0; index < 2; ++index)
        {
            ASSERT_TRUE(device.executor.TryCreatePipeline(info, queued));
            running = std::move(queued);
        }
        ASSERT_TRUE(device.executor.TryCreatePipeline(info, queued));
    }
    device.shader.Reset();
    running.Cancel();
    RHIResourcePtr<RHIPipeline> output;
    EXPECT_EQ(running.Take(output).outcome, RHIWaitOutcome::eFailed);
    device.gate.Open();
    device.executor.Destroy();
    EXPECT_TRUE(device.gate.releasedInTime);
    EXPECT_EQ(device.backend->pipelineCount, 1u);
    EXPECT_TRUE(device.destroyed.contains(device.backend->createdId));
    EXPECT_TRUE(device.destroyed.contains(shaderId));
    RHIPipelineTicket closed;
    EXPECT_EQ(device.executor.TryCreatePipeline(RHIComputePipelineCreateInfo{}, closed).admission, RHIJobAdmission::eClosed);
}

TEST(RHIPipelineTicketTest, CompletedResultIsReleasedOnDestructionOrMoveReplacement)
{
    Device                             device(RHIExecutionMode::eInline);
    const RHIComputePipelineCreateInfo info{device.shader.Get()};
    uint64_t                           second = 0;
    {
        RHIPipelineTicket ticket;
        ASSERT_TRUE(device.executor.TryCreatePipeline(info, ticket));
        const uint64_t    first = device.backend->createdId;
        RHIPipelineTicket replacement;
        ASSERT_TRUE(device.executor.TryCreatePipeline(info, replacement));
        second = device.backend->createdId;
        ticket = std::move(replacement);
        EXPECT_TRUE(device.destroyed.contains(first));
        EXPECT_FALSE(device.destroyed.contains(second));
    }
    EXPECT_TRUE(device.destroyed.contains(second));
}

TEST(RHIPipelineTicketTest, QueueRejectionAndLateDeviceFailureRemainDistinct)
{
    Device device;
    ASSERT_TRUE(device.HoldWorker());
    RHIPipelineTicket            queued;
    RHIComputePipelineCreateInfo info{device.shader.Get()};
    ASSERT_TRUE(device.executor.TryCreatePipeline(info, queued));
    for (uint32_t i = 0; i < 128 && device.worker.TryDispatch([] {}); ++i)
    {
    }
    RHIPipelineTicket rejected;
    EXPECT_EQ(device.executor.TryCreatePipeline(info, rejected).admission, RHIJobAdmission::eQueueFull);
    EXPECT_FALSE(rejected.IsValid());
    device.worker.Fail(MakeRHIError(RHIErrorCode::eDeviceLost, "Injected loss", __FILE__, __LINE__));
    device.gate.Open();
    RHIResourcePtr<RHIPipeline> output;
    const RHIWaitResult         result = queued.Take(output, true);
    EXPECT_EQ(result.error.code, RHIErrorCode::eDeviceLost);
    EXPECT_STREQ(result.error.operation, "Injected loss");
    EXPECT_FALSE(output);
    EXPECT_EQ(device.backend->pipelineCount, 0u);
}

TEST(RHIPipelineTicketTest, InvalidAndForeignRequestsDoNotReplaceAnAdmittedTicket)
{
    Device                     device(RHIExecutionMode::eInline);
    Device                     foreign(RHIExecutionMode::eInline);
    RHIPipelineTicket          ticket;
    RHIRenderingLayout         layout;
    RHIResourcePtr<RHITexture> texture = RHIResourcePtr<RHITexture>::Adopt(foreign.executor.CreateTexture({}));
    RHIGfxPipelineCreateInfo   graphics{device.shader.Get(), {}, &layout};
    layout.numColorRenderTargets = MAX_NUM_COLOR_ATTACHMENTS + 1;
    EXPECT_EQ(device.executor.TryCreatePipeline(graphics, ticket).error.code, RHIErrorCode::eInvalidArgument);
    layout.numColorRenderTargets = device.executor.QueryGPUInfo().maxColorAttachments + 1;
    EXPECT_EQ(device.executor.TryCreatePipeline(graphics, ticket).error.code, RHIErrorCode::eInvalidArgument);
    layout.numColorRenderTargets          = 1;
    layout.colorRenderTargets[0].pTexture = texture.Get();
    EXPECT_EQ(device.executor.TryCreatePipeline(graphics, ticket).error.code, RHIErrorCode::eInvalidArgument);
    RHIComputePipelineCreateInfo compute{foreign.shader.Get()};
    EXPECT_EQ(device.executor.TryCreatePipeline(compute, ticket).error.code, RHIErrorCode::eInvalidArgument);
    EXPECT_FALSE(ticket.IsValid());
    compute.pShader = device.shader.Get();
    ASSERT_TRUE(device.executor.TryCreatePipeline(compute, ticket));
    EXPECT_EQ(device.executor.TryCreatePipeline(compute, ticket).error.code, RHIErrorCode::eInvalidArgument);
    RHIResourcePtr<RHIPipeline> output;
    ASSERT_TRUE(ticket.Take(output));
    EXPECT_EQ(device.backend->pipelineCount, 1u);
}

TEST(RHIPipelineTicketTest, WorkerCannotWaitOnAQueuedCreation)
{
    RHIPipelineTicket ticket;
    RHIWaitResult     workerResult{RHIWaitOutcome::eFailed};
    Device            device;
    ASSERT_TRUE(device.HoldWorker());
    ASSERT_TRUE(device.worker.Dispatch([&device, &ticket, &workerResult] {
        RHIResourcePtr<RHIPipeline> ignored;
        if (device.gate.releasedInTime)
        {
            workerResult = ticket.Take(ignored, true);
        }
    }));
    ASSERT_TRUE(device.executor.TryCreatePipeline(RHIComputePipelineCreateInfo{device.shader.Get()}, ticket));
    device.gate.Open();
    device.executor.FlushRHIThread();
    EXPECT_EQ(workerResult.outcome, RHIWaitOutcome::eIncomplete);
    RHIResourcePtr<RHIPipeline> output;
    ASSERT_TRUE(ticket.Take(output));
}

TEST(RHIPipelineTicketTest, SpecializationAndNativeFailuresKeepOutputAndPermitRetry)
{
    Device                      device(RHIExecutionMode::eInline);
    RHIResourcePtr<RHIPipeline> output =
        RHIResourcePtr<RHIPipeline>::Adopt(device.executor.CreatePipeline(RHIComputePipelineCreateInfo{device.shader.Get()}));
    ASSERT_TRUE(output);
    const uint64_t                            previous = output->GetStableId();
    RHIPipelineTicket                         ticket;
    RHIRenderingLayout                        layout;
    RHIGfxPipelineCreateInfo                  info{device.shader.Get(), {}, &layout};
    const RHIShaderCreateInfo::Specialization constants[]{{1, 2.0f}};
    device.backend->failShaderCreation = true;
    ASSERT_TRUE(device.executor.TryCreatePipeline(info, ticket, constants));
    EXPECT_STREQ(ticket.Take(output).error.operation, "CreateShader");
    EXPECT_EQ(device.backend->specializedId, 0u);
    EXPECT_EQ(output->GetStableId(), previous);
    device.backend->failShaderCreation = false;
    device.backend->graphicsFailure    = {
        RHIErrorCode::eOutOfDeviceMemory, -27, "Injected graphics creation", __FILE__, __LINE__, 98};
    ASSERT_TRUE(device.executor.TryCreatePipeline(info, ticket, constants));
    const RHIWaitResult result = ticket.Take(output);
    EXPECT_EQ(result.outcome, RHIWaitOutcome::eFailed);
    EXPECT_EQ(result.error.nativeCode, -27);
    EXPECT_EQ(result.error.resourceId, 98u);
    EXPECT_EQ(output->GetStableId(), previous);
    EXPECT_TRUE(device.destroyed.contains(device.backend->specializedId));
    device.backend->graphicsFailure = {};
    ASSERT_TRUE(device.executor.TryCreatePipeline(info, ticket, constants));
    ASSERT_TRUE(ticket.Take(output));
    EXPECT_EQ(output->GetType(), RHIPipelineType::eGraphics);
    EXPECT_TRUE(device.destroyed.contains(previous));
}
} // namespace
} // namespace zen
