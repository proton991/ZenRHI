#pragma once
#include <vk_mem_alloc.h>
#include <atomic>
#include "ZenRHI/RHICommon.h"
#include "ZenRHI/RHIError.h"
#include "ZenRHI/RHIGPUMemoryStats.h"

namespace zen
{
VmaAllocationCreateInfo MakeVmaBufferAllocation(RHIBufferAllocateType allocType, bool budget);

struct VulkanMemoryAllocation
{
    VmaAllocation     handle{VK_NULL_HANDLE};
    VmaAllocationInfo info{};
    bool              hostUpload{false};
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

    RHIError AllocImage(const VkImageCreateInfo* pImageCI,
                        bool                     cpuReadable,
                        VkImage*                 pImage,
                        VulkanMemoryAllocation*  pAllocation);

    void FreeImage(VkImage image, const VulkanMemoryAllocation& memAlloc);

    RHIError AllocBuffer(const VkBufferCreateInfo* pBufferCI,
                         RHIBufferAllocateType     allocType,
                         VkBuffer*                 pBuffer,
                         VulkanMemoryAllocation*   pAllocation);

    void FreeBuffer(VkBuffer buffer, const VulkanMemoryAllocation& memAlloc);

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

    void TrackMemory(uint32_t memoryType, VkDeviceSize size, bool allocated);

    VmaAllocator m_vmaAllocator{VK_NULL_HANDLE};
    // VMA block commitments, including retained pools and resources awaiting retirement.
    // Driver-private and swapchain allocations are outside this allocator's scope.
    VkPhysicalDeviceMemoryProperties m_memoryProperties{};
    std::atomic<uint64_t>            m_liveBytes{0};
    std::atomic<uint64_t>            m_peakBytes{0};
    std::atomic<uint64_t>            m_liveDeviceBytes{0};
    std::atomic<uint64_t>            m_peakDeviceBytes{0};
    std::atomic<uint64_t>            m_liveHostUploadAllocationBytes{0};
    std::atomic<uint64_t>            m_peakHostUploadAllocationBytes{0};
    bool                             m_logMemoryStats{false};
    bool                             m_memoryBudget{false};
};
} // namespace zen
