#pragma once
#include <atomic>
#include <span>
#include "ZenRHI/RHICommon.h"
#include "VulkanHeaders.h"
#include "ZenFoundation/Templates/HeapVector.h"
#include "ZenFoundation/Templates/Queue.h"
#include "ZenFoundation/Templates/SmallVector.h"

namespace zen
{
struct RHIError;
class VulkanWorkload;
class VulkanDevice;
class VulkanSemaphore;
class VulkanCommandBufferPool;

class VulkanQueue
{
public:
    VulkanQueue(VulkanDevice* pDevice, uint32_t familyIndex, uint32_t queueIndex = 0);

    ~VulkanQueue();
    RHIError GetCreationError() const;

    VulkanCommandBufferPool* AcquireCommandBufferPool();

    void RecycleCommandBufferPool(VulkanCommandBufferPool* pCmdBufferPool);

    VulkanDevice* GetDevice() const
    {
        return m_pDevice;
    }

    uint32_t GetFamilyIndex() const
    {
        return m_familyIndex;
    }

    uint32_t GetQueueIndex() const
    {
        return m_queueIndex;
    }

    VkQueue GetVkHandle() const
    {
        return m_handle;
    }

    void EnqueueWorkload(VulkanWorkload* pWorkload)
    {
        m_workloadsPendingSubmit.Push(pWorkload);
    }

    // serial is the last successfully submitted serial from this call, or zero.
    RHISubmissionResult SubmitPendingWorkloads(uint64_t& serial);

    bool HasPendingSubmissions() const
    {
        return !m_workloadsPendingSubmit.Empty();
    }

    void DiscardPendingWorkloads(bool uncertain = false);

    void ProcessPendingWorkloads(uint64_t timeToWaitNS, uint64_t maxSubmissionSerial = UINT64_MAX);

    bool WaitForCompletion(uint64_t submissionSerial, uint64_t timeToWaitNS);

    uint64_t GetLastSubmittedSerial() const
    {
        return m_lastSubmittedSerial;
    }

    uint64_t GetLastCompletedSerial() const
    {
        return m_lastCompletedSerial;
    }

private:
    // Most logical runs contain only a few lists. Larger batches reserve their full storage before linking native pointers.
    static constexpr size_t kInlineSubmitCount = 4;

    struct WorkloadMergeResult
    {
        SmallVector<VulkanWorkload*, kInlineSubmitCount> workloadsToSubmit;
        size_t                                           totalWaitSemaphoreCount{0};
        size_t                                           totalSignalSemaphoreCount{0};
        size_t                                           totalCommandBufferCount{0};
    };

    struct TimelineSubmitBatch
    {
        SmallVector<VkSubmitInfo, kInlineSubmitCount>                  submitInfos;
        SmallVector<VkTimelineSemaphoreSubmitInfo, kInlineSubmitCount> timelineSubmitInfos;
        SmallVector<VkCommandBuffer, kInlineSubmitCount>               commandBuffers;
        SmallVector<VkSemaphore, kInlineSubmitCount>                   waitSemaphores;
        SmallVector<VkSemaphore, kInlineSubmitCount>                   signalSemaphores;
        SmallVector<VkPipelineStageFlags, kInlineSubmitCount>          waitStageMasks;
        SmallVector<uint64_t, kInlineSubmitCount>                      waitSemaphoreValues;
        SmallVector<uint64_t, kInlineSubmitCount>                      signalSemaphoreValues;
    };

    static bool CanMergeWorkloads(const VulkanWorkload* pPreviousWorkload, const VulkanWorkload* pCurrentWorkload);


    RHISubmissionResult SubmitWorkloads(uint64_t& serial);

    void MergeWorkloads(std::span<VulkanWorkload* const> workloadsToSubmit, WorkloadMergeResult& outMergeResult);

    void BuildTimelineSubmitBatch(const WorkloadMergeResult& mergeResult, TimelineSubmitBatch& outSubmitBatch);

    void AppendTimelineSubmitWorkload(VulkanWorkload* pWorkload, TimelineSubmitBatch& outSubmitBatch);

    void PrepareBindlessWrites(std::span<VulkanWorkload*> workloads);
    // Accepts the workload's ownership and its merged children's for this serial.
    void AcceptWorkload(VulkanWorkload* workload, uint64_t submissionSerial);

    void QueueSubmittedWorkload(VulkanWorkload* pWorkload, uint64_t submissionSerial);

    VulkanWorkload* AcquireWorkload();

    // Release context-owned or rejected work known not to have reached the GPU.
    void DiscardWorkload(VulkanWorkload* pWorkload);

    void ReleaseWorkload(VulkanWorkload* pWorkload);

    void DestroyWorkload(VulkanWorkload* pWorkload);

    VulkanDevice* m_pDevice{nullptr};
    VkQueue       m_handle{VK_NULL_HANDLE};
    uint32_t      m_familyIndex;
    uint32_t      m_queueIndex;

    HeapVector<VulkanCommandBufferPool*> m_cmdBufferPools;
    uint32_t                             m_acquiredCommandBufferPools{0};
    HeapVector<VulkanWorkload*>          m_workloadPool;
    HeapVector<VulkanWorkload*>          m_abandonedWorkloads; // Uncertain submission; keep until device teardown.

    Queue<VulkanWorkload*> m_workloadsPendingSubmit;  // queued workloads, need to submit
    Queue<VulkanWorkload*> m_workloadsPendingProcess; // submitted workloads, need to wait
    uint64_t               m_lastSubmittedSerial{0};
    // Lifetime queries can read completion while the submission thread polls the queue.
    std::atomic<uint64_t> m_lastCompletedSerial{0};
    VulkanSemaphore*      m_pTimelineSemaphore{nullptr};

    friend class VulkanRHI;
    friend class VulkanCommandContextBase;
};
} // namespace zen
