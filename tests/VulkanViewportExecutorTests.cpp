#include "VulkanIntegrationFixture.h"
#include "ZenRHI/RHICommandListExecutor.h"
#include "ZenRHI/TestSupport/ScopedVulkanCall.h"
#include "ZenRHI/Vulkan/VulkanSurface.h"
#include <gtest/gtest.h>
#include <atomic>
#include <latch>
#include <stop_token>
#include <thread>

namespace
{
using namespace zen;

class VulkanViewportExecutorTest : public testing::TestWithParam<RHIExecutionMode>
{
protected:
    static VKAPI_ATTR VkResult VKAPI_CALL CreateSwapchain(VkDevice                        device,
                                                          const VkSwapchainCreateInfoKHR* info,
                                                          const VkAllocationCallbacks*    allocator,
                                                          VkSwapchainKHR*                 output)
    {
        ++creations;

        return originalCreate(device, info, allocator, output);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL LoseSurface(VkDevice, VkSwapchainKHR, uint64_t, VkSemaphore, VkFence, uint32_t*)
    {
        return VK_ERROR_SURFACE_LOST_KHR;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL ZeroExtent(VkPhysicalDevice, VkSurfaceKHR, VkSurfaceCapabilitiesKHR* capabilities)
    {
        *capabilities = {};
        return VK_SUCCESS;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL CountSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo* infos, VkFence fence)
    {
        ++submitCalls;

        const VkResult result =
            submitCalls == failSubmitAt ? VK_ERROR_OUT_OF_HOST_MEMORY : originalSubmit(queue, count, infos, fence);

        return result;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL CountPresent(VkQueue queue, const VkPresentInfoKHR* info)
    {
        ++presentCalls;

        return originalPresent(queue, info);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL CountAcquire(VkDevice       device,
                                                       VkSwapchainKHR swapchain,
                                                       uint64_t       timeout,
                                                       VkSemaphore    semaphore,
                                                       VkFence        fence,
                                                       uint32_t*      image)
    {
        ++acquireCalls;

        return originalAcquire(device, swapchain, timeout, semaphore, fence, image);
    }

    // Vulkan hooks have no user data. The fixture owns the process-wide hooks until the last worker call finishes.
    static inline PFN_vkQueueSubmit     originalSubmit{};
    static inline PFN_vkQueuePresentKHR originalPresent{};
    static inline uint32_t              submitCalls{0};
    static inline uint32_t              failSubmitAt{0};
    static inline uint32_t              presentCalls{0};
    static inline uint32_t              acquireCalls{0};

    void SetUp() override
    {
        backend = static_cast<VulkanRHI*>(CreateRHI(test::MakeTestDeviceDesc()));
        ASSERT_NE(backend, nullptr);
        executor        = ZEN_NEW() RHICommandListExecutor(backend, GetParam());
        originalCreate  = vkCreateSwapchainKHR;
        originalAcquire = vkAcquireNextImageKHR;
        originalSubmit  = vkQueueSubmit;
        originalPresent = vkQueuePresentKHR;

        submitCalls = failSubmitAt = presentCalls = acquireCalls = 0;
        creations                                                = 0;
        vkCreateSwapchainKHR                                     = &CreateSwapchain;
    }

    void TearDown() override
    {
        if (executor != nullptr)
        {
            executor->WaitDeviceIdle();

            if (viewport != nullptr)
            {
                executor->DestroyViewport(viewport);
            }
            vkCreateSwapchainKHR = originalCreate;
            executor->Destroy();
            ZEN_DELETE(executor);
        }
    }

    void CreateViewport(uint32_t width = 96, uint32_t height = 80)
    {
        RHIWindowHandle handle = window.GetHandle();
        ASSERT_NE(handle.window, nullptr);
        provider        = *handle.provider;
        handle.provider = &provider;
        viewport        = executor->CreateViewport(handle, width, height, false);

        // Publish the backbuffer initialization submission before snapshotting cached serials.
        executor->WaitDeviceIdle();
    }

    RHICommandListPtr RecordFrame()
    {
        RHICommandListPtr commands(RHICommandList::Create(executor->GetCommandContext(RHICommandContextType::eGraphics)));

        RHIRenderingLayout layout{};
        layout.SetRenderArea(0, 0, viewport->GetWidth(), viewport->GetHeight());
        layout.AddColorRenderTarget(viewport->GetSwapchainFormat(), viewport->GetColorBackBuffer(),
                                    RHIRenderTargetLoadOp::eClear, RHIRenderTargetStoreOp::eStore);
        commands->BeginRendering(&layout);
        commands->EndRendering();

        return commands;
    }

    static inline PFN_vkCreateSwapchainKHR  originalCreate{};
    static inline uint32_t                  creations{0};
    static inline PFN_vkAcquireNextImageKHR originalAcquire{};
    test::NativeTestWindow                  window{96, 80};
    VulkanSurfaceProvider                   provider{};
    VulkanRHI*                              backend{nullptr};
    RHICommandListExecutor*                 executor{nullptr};
    RHIViewport*                            viewport{nullptr};
};

TEST_P(VulkanViewportExecutorTest, RecreationQueryDoesNotWaitForQueuedWork)
{
    CreateViewport();
    ASSERT_NE(viewport, nullptr);
    RHIThread& thread = executor->GetRuntime().thread;
    if (GetParam() == RHIExecutionMode::eThreaded)
    {
        std::latch        started(1);
        std::atomic<bool> answered{false};
        bool              answeredBeforeWorkerResumed = false;
        thread.Dispatch([&] {
            started.count_down();
            // A synchronous query would queue a job. Let that job run so a regression fails without deadlock.
            while (!answered.load() && thread.GetActivity().queued.load() == 0)
            {
                std::this_thread::yield();
            }
            answeredBeforeWorkerResumed = answered.load();
        });
        started.wait();
        const bool pending = viewport->NeedsRecreation();
        answered.store(true);
        thread.Flush();
        EXPECT_FALSE(pending);
        EXPECT_TRUE(answeredBeforeWorkerResumed);
    }
    else
    {
        {
            // A zero-sized resize keeps the old images. Defer native creation to exercise the surface probe instead.
            test::ScopedVulkanCall zeroExtent(vkGetPhysicalDeviceSurfaceCapabilitiesKHR, &ZeroExtent);
            viewport->Resize(96, 80);
            ASSERT_TRUE(viewport->NeedsRecreation());

            std::latch   queried(1);
            std::jthread reader([&](std::stop_token stop) {
                EXPECT_TRUE(viewport->NeedsRecreation());
                EXPECT_FALSE(viewport->CanRecreate());
                queried.count_down();
                while (!stop.stop_requested() && viewport->NeedsRecreation())
                {
                    viewport->CanRecreate();
                }
            });
            queried.wait();
            viewport->Resize(96, 80);
        }
        viewport->Resize(96, 80);
        EXPECT_FALSE(viewport->NeedsRecreation());
    }
}

TEST_P(VulkanViewportExecutorTest, LostSurfaceCreationFailureBlocksWithoutCreatingSwapchain)
{
    CreateViewport();
    ASSERT_NE(viewport, nullptr);
    {
        test::ScopedVulkanCall hook(vkAcquireNextImageKHR, &LoseSurface);
        // Surface loss requests recreation. Only a failed replacement should block submissions.
        ASSERT_TRUE(executor->GetRuntime().thread.Invoke(&RHIViewport::PrepareForPresent, viewport, nullptr));
    }
    ASSERT_TRUE(viewport->NeedsRecreation());
    provider.create = [](VkInstance, void*, VkSurfaceKHR*) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    };
    viewport->Resize(96, 80);
    EXPECT_EQ(creations, 1u);
    EXPECT_EQ(viewport->GetColorBackBuffer(), nullptr);
    const RHIError terminal = executor->GetRuntime().thread.Invoke(&VulkanRHI::GetTerminalError, backend);
    EXPECT_EQ(terminal.code, RHIErrorCode::eOutOfHostMemory);
    EXPECT_EQ(terminal.nativeCode, VK_ERROR_OUT_OF_HOST_MEMORY);
    EXPECT_STREQ(terminal.operation, "CreateWindowSurface");
    EXPECT_TRUE(executor->GetRuntime().thread.Invoke(&VulkanRHI::AreSubmissionsBlocked, backend));
}

TEST_P(VulkanViewportExecutorTest, InitialZeroExtentSurfaceCreationFailureRetainsCause)
{
    CreateViewport(0, 0);
    ASSERT_NE(viewport, nullptr);
    provider.create = [](VkInstance, void*, VkSurfaceKHR*) {
        return VK_ERROR_INITIALIZATION_FAILED;
    };
    viewport->Resize(96, 80);
    EXPECT_EQ(creations, 0u);
    EXPECT_EQ(viewport->GetColorBackBuffer(), nullptr);
    const RHIError terminal = executor->GetRuntime().thread.Invoke(&VulkanRHI::GetTerminalError, backend);
    EXPECT_EQ(terminal.code, RHIErrorCode::eBackendFailure);
    EXPECT_STREQ(terminal.operation, "CreateWindowSurface");
    EXPECT_TRUE(executor->GetRuntime().thread.Invoke(&VulkanRHI::AreSubmissionsBlocked, backend));
}

TEST_P(VulkanViewportExecutorTest, BlockedResizeKeepsViewport)
{
    CreateViewport();
    ASSERT_NE(viewport, nullptr);

    RHITexture*    color  = viewport->GetColorBackBuffer();
    const uint32_t width  = viewport->GetWidth();
    const uint32_t height = viewport->GetHeight();

    executor->GetRuntime().thread.Invoke(
        &VulkanRHI::BlockSubmissions, backend,
        MakeRHIError(RHIErrorCode::eBackendFailure, "injected window test failure", __FILE__, __LINE__));

    viewport->Resize(112, 96);
    viewport->Resize(0, 0);

    EXPECT_EQ(viewport->GetColorBackBuffer(), color);
    EXPECT_EQ(viewport->GetWidth(), width);
    EXPECT_EQ(viewport->GetHeight(), height);
    EXPECT_EQ(creations, 1u);
    EXPECT_TRUE(executor->GetRuntime().thread.Invoke(&VulkanRHI::AreSubmissionsBlocked, backend));
}

TEST_P(VulkanViewportExecutorTest, PresentationCopySharesTheLastGraphicsSubmission)
{
    CreateViewport();
    ASSERT_NE(viewport, nullptr);

    const RHICommandContextType graphics = RHICommandContextType::eGraphics;
    RHICommandListPtr           commands = RecordFrame();
    const uint64_t              before   = executor->GetLastSubmittedSerial(graphics);

    submitCalls                          = 0;

    test::ScopedVulkanCall counted(vkQueueSubmit, &CountSubmit);

    const RHIBatchResult result = executor->SubmitFrame(*commands, viewport).Wait();

    EXPECT_EQ(result.submission, RHISubmissionResult::eSuccess);
    EXPECT_TRUE(result.presentation.presented);
    ASSERT_EQ(result.groups.size(), 1u);

    // The copy has its own submit info and serial; the group's accepted point stays exact.
    EXPECT_GT(result.groups[0].accepted.serial, before);
    EXPECT_EQ(result.requiredSerials.Get(graphics), result.groups[0].accepted.serial + 1);
    EXPECT_EQ(submitCalls, 1u);
}

TEST_P(VulkanViewportExecutorTest, RejectedRequiredFrameStopsWithoutAnotherAcquisition)
{
    CreateViewport();
    ASSERT_NE(viewport, nullptr);

    const RHICommandContextType graphics = RHICommandContextType::eGraphics;
    const uint64_t              before   = executor->GetLastSubmittedSerial(graphics);

    test::ScopedVulkanCall counted(vkQueueSubmit, &CountSubmit);
    test::ScopedVulkanCall presented(vkQueuePresentKHR, &CountPresent);
    test::ScopedVulkanCall acquired(vkAcquireNextImageKHR, &CountAcquire);

    failSubmitAt                = 1;
    RHICommandListPtr  commands = RecordFrame();
    RHISubmissionGroup group{commands.get(), {}};

    const RHIBatchResult rejected = executor->SubmitFrame(MakeVecView(&group, 1), viewport).Wait();

    EXPECT_EQ(rejected.submission, RHISubmissionResult::eRejected);
    EXPECT_EQ(rejected.requiredSerials.Get(graphics), 0u);
    EXPECT_EQ(executor->GetLastSubmittedSerial(graphics), before);
    EXPECT_FALSE(rejected.presentation.presented);
    EXPECT_TRUE(executor->AreSubmissionsBlocked());
    EXPECT_EQ(presentCalls, 0u);
    EXPECT_EQ(acquireCalls, 1u);
    EXPECT_TRUE(rejected.cause.IsFailure());
    EXPECT_EQ(executor->GetCommandContext(graphics), nullptr);
    EXPECT_FALSE(executor->SubmitFrame(*commands, viewport).IsValid());
    EXPECT_EQ(submitCalls, 1u);
    EXPECT_EQ(acquireCalls, 1u);
}

TEST_P(VulkanViewportExecutorTest, SynchronousFrameRejectionCanRetryWithoutAnotherAcquisition)
{
    CreateViewport();
    ASSERT_NE(viewport, nullptr);

    test::ScopedVulkanCall counted(vkQueueSubmit, &CountSubmit);
    test::ScopedVulkanCall presented(vkQueuePresentKHR, &CountPresent);
    test::ScopedVulkanCall acquired(vkAcquireNextImageKHR, &CountAcquire);

    failSubmitAt                = 1;
    RHICommandListPtr  commands = RecordFrame();
    RHISubmissionGroup group{commands.get(), {}};

    const RHIBatchResult rejected = executor->SubmitGroups(MakeVecView(&group, 1), {}, viewport);

    EXPECT_EQ(rejected.submission, RHISubmissionResult::eRejected);
    EXPECT_FALSE(executor->AreSubmissionsBlocked());
    EXPECT_EQ(acquireCalls, 1u);
    EXPECT_EQ(presentCalls, 0u);

    commands                   = RecordFrame();
    group.commands             = commands.get();

    const RHIBatchResult retry = executor->SubmitGroups(MakeVecView(&group, 1), {}, viewport);

    EXPECT_EQ(retry.submission, RHISubmissionResult::eSuccess);
    EXPECT_TRUE(retry.presentation.presented);
    EXPECT_EQ(acquireCalls, 1u);
    EXPECT_EQ(presentCalls, 1u);
}

TEST_P(VulkanViewportExecutorTest, RejectedCombinedFrameRetainsResourcesWithoutPublishingSerials)
{
    CreateViewport();
    ASSERT_NE(viewport, nullptr);

    const RHICommandContextType graphics = RHICommandContextType::eGraphics;
    const uint64_t              before   = executor->GetLastSubmittedSerial(graphics);

    RHITexture*    color                 = viewport->GetColorBackBuffer();
    const uint32_t references            = color->GetRefCount();

    test::ScopedVulkanCall counted(vkQueueSubmit, &CountSubmit);
    test::ScopedVulkanCall presented(vkQueuePresentKHR, &CountPresent);

    // Submission rejects both infos atomically, so the frame publishes no new serial.
    failSubmitAt                             = 1;
    RHICommandListPtr               commands = RecordFrame();
    const RHICommandContextType     queues[] = {graphics};
    RefCountPtr<RHISubmissionState> state    = MakeRefCountPtr<RHISubmissionState>(MakeVecView(queues, 1));

    const RHIBatchResult result              = executor->SubmitFrame(*commands, viewport, state).Wait();

    EXPECT_EQ(result.submission, RHISubmissionResult::eRejected);
    EXPECT_FALSE(result.presentation.presented);
    EXPECT_EQ(presentCalls, 0u);
    EXPECT_EQ(submitCalls, failSubmitAt);
    ASSERT_EQ(result.groups.size(), 1u);

    // A rejected group has no receipt, even if viewport initialization advanced the queue.
    EXPECT_EQ(result.groups[0].accepted.serial, 0u);
    EXPECT_EQ(result.requiredSerials.Get(graphics), 0u);
    EXPECT_EQ(executor->GetLastSubmittedSerial(graphics), before);

    RHISubmissionDependency producer;

    EXPECT_EQ(state->Resolve(0, producer), RHISubmissionPointStatus::eFailed);
    EXPECT_TRUE(executor->AreSubmissionsBlocked());

    executor->WaitDeviceIdle();

    // Failed batches retain resources until teardown, even after accepted work has completed.
    EXPECT_GT(color->GetRefCount(), references);
    EXPECT_EQ(executor->GetCommandContext(graphics), nullptr);
    EXPECT_FALSE(executor->SubmitFrame(*commands, viewport).IsValid());
    EXPECT_EQ(submitCalls, failSubmitAt);
}

INSTANTIATE_TEST_SUITE_P(ExecutionModes,
                         VulkanViewportExecutorTest,
                         testing::Values(RHIExecutionMode::eInline, RHIExecutionMode::eThreaded));
} // namespace
