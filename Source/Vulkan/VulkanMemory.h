#pragma once
#include <vk_mem_alloc.h>
#include <mutex>
#include "ZenRHI/RHICommon.h"
#include "ZenRHI/RHIError.h"
#include "ZenRHI/RHIGPUMemoryStats.h"

namespace zen
{
VmaAllocationCreateInfo MakeVmaBufferAllocation(RHIBufferAllocateType allocType, bool budget);

struct VulkanMemoryAttribution
{
    RHIGPUMemoryCategory category{RHIGPUMemoryCategory::eOther};
    uint64_t             logicalBytes{0};
    bool                 logicalSizeAvailable{false};
};

struct VulkanMemoryAllocation
{
    VmaAllocation        handle{VK_NULL_HANDLE};
    VmaAllocationInfo    info{};
    uint64_t             logicalBytes{0};
    RHIGPUMemoryCategory category{RHIGPUMemoryCategory::eOther};
    bool                 hostUpload{false};
    bool                 deviceLocal{false};
    bool                 logicalSizeAvailable{false};
    bool                 tracked{false};
    bool                 retiring{false};
};

class VulkanRHI;

struct VulkanMemoryAllocatorDesc
{
    bool     bufferDeviceAddress{false};
    bool     memoryBudget{false};
    uint64_t deviceMemoryLimit{0}; // RHIDeviceDesc::DeviceMemoryLimit
    bool     logMemoryStats{false};
};

class VulkanMemoryAllocator
{
public:
    // pRHI receives creation failures.
    explicit VulkanMemoryAllocator(VulkanRHI* pRHI) : m_pRHI(pRHI) {}

    ~VulkanMemoryAllocator();

    VkResult Init(VkInstance instance, VkPhysicalDevice gpu, VkDevice device, const VulkanMemoryAllocatorDesc& desc);

    void BeginFrame(uint32_t frame);

    RHIGPUMemoryStats GetGPUMemoryStats() const;

    RHIError AllocImage(const VkImageCreateInfo*       pImageCI,
                        bool                           cpuReadable,
                        VkImage*                       pImage,
                        VulkanMemoryAllocation*        pAllocation,
                        const VulkanMemoryAttribution& attribution = {});

    void FreeImage(VkImage image, const VulkanMemoryAllocation& memAlloc);

    RHIError AllocBuffer(const VkBufferCreateInfo* pBufferCI,
                         RHIBufferAllocateType     allocType,
                         VkBuffer*                 pBuffer,
                         VulkanMemoryAllocation*   pAllocation,
                         RHIGPUMemoryCategory      category = RHIGPUMemoryCategory::eOther);

    void FreeBuffer(VkBuffer buffer, const VulkanMemoryAllocation& memAlloc);

    void MarkAllocationRetiring(VulkanMemoryAllocation& allocation);

    VmaAllocator GetVmaAllocator() const
    {
        return m_vmaAllocator;
    }

private:
    VulkanRHI* m_pRHI{nullptr};

    static void VKAPI_PTR
    MemoryAllocated(VmaAllocator allocator, uint32_t memoryType, VkDeviceMemory memory, VkDeviceSize size, void* userData);

    static void VKAPI_PTR
    MemoryFreed(VmaAllocator allocator, uint32_t memoryType, VkDeviceMemory memory, VkDeviceSize size, void* userData);

    bool IsDeviceLocalMemoryType(uint32_t memoryType) const;

    void TrackMemory(uint32_t memoryType, VkDeviceSize size, bool allocated);

    void RecordAllocationStats(const VulkanMemoryAllocation& memAlloc);

    void ReleaseAllocationStats(const VulkanMemoryAllocation& memAlloc);

    VmaAllocator m_vmaAllocator{VK_NULL_HANDLE};
    // VMA block commitments, including retained pools and resources awaiting retirement.
    // Driver-private and swapchain allocations are outside this allocator's scope.
    VkPhysicalDeviceMemoryProperties m_memoryProperties{};
    // Never enter VMA or run diagnostics while holding this lock. Block callbacks
    // can execute on any allocating thread, inside VMA's own critical sections.
    mutable std::mutex               m_statsMutex;
    RHIGPUMemoryStats                m_stats{};
    bool                             m_logMemoryStats{false};
    bool                             m_memoryBudget{false};
};
} // namespace zen
