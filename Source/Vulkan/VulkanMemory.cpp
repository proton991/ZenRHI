#include "ZenRHI/RHIDiagnostics.h"
#include "Vulkan/VulkanMemory.h"
#include "ZenRHI/RHICommon.h"
#include "ZenRHI/RHIDeviceDesc.h"
#include "Vulkan/VulkanCommon.h"
#include "Vulkan/VulkanRHI.h"

namespace zen
{
static RHIGPUMemoryCategory SanitizeMemoryCategory(RHIGPUMemoryCategory category)
{
    const uint32_t             rawIndex = static_cast<uint32_t>(category);
    const RHIGPUMemoryCategory sanitized =
        rawIndex < RHIGPUMemoryStats::kCategoryCount ? category : RHIGPUMemoryCategory::eOther;
    return sanitized;
}

static void AddMemory(uint64_t& live, uint64_t& peak, uint64_t bytes)
{
    live += bytes;
    peak  = std::max(peak, live);
}

void VKAPI_PTR
VulkanMemoryAllocator::MemoryAllocated(VmaAllocator, uint32_t memoryType, VkDeviceMemory, VkDeviceSize size, void* userData)
{
    static_cast<VulkanMemoryAllocator*>(userData)->TrackMemory(memoryType, size, true);
}

void VKAPI_PTR
VulkanMemoryAllocator::MemoryFreed(VmaAllocator, uint32_t memoryType, VkDeviceMemory, VkDeviceSize size, void* userData)
{
    static_cast<VulkanMemoryAllocator*>(userData)->TrackMemory(memoryType, size, false);
}

bool VulkanMemoryAllocator::IsDeviceLocalMemoryType(uint32_t memoryType) const
{
    return memoryType < m_memoryProperties.memoryTypeCount
        && (m_memoryProperties.memoryTypes[memoryType].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0;
}

void VulkanMemoryAllocator::TrackMemory(uint32_t memoryType, VkDeviceSize size, bool allocated)
{
    const bool                  deviceLocal = IsDeviceLocalMemoryType(memoryType);
    std::lock_guard<std::mutex> lock(m_statsMutex);
    if (allocated)
    {
        AddMemory(m_stats.committedBytes, m_stats.peakCommittedBytes, size);
        if (deviceLocal)
        {
            AddMemory(m_stats.deviceLocalBytes, m_stats.peakDeviceLocalBytes, size);
        }
    }
    else
    {
        m_stats.committedBytes -= size;
        if (deviceLocal)
        {
            m_stats.deviceLocalBytes -= size;
        }
    }
}

void VulkanMemoryAllocator::RecordAllocationStats(const VulkanMemoryAllocation& allocation)
{
    std::lock_guard<std::mutex>       lock(m_statsMutex);
    RHIGPUMemoryStats::CategoryStats& category = m_stats.categories[static_cast<size_t>(allocation.category)];
    uint64_t& bytes  = allocation.deviceLocal ? category.deviceLocalAllocationBytes : category.otherAllocationBytes;
    uint32_t& count  = allocation.deviceLocal ? category.deviceLocalAllocationCount : category.otherAllocationCount;
    bytes           += allocation.info.size;
    ++count;
    ++category.allocationCount;
    category.logicalBytes += allocation.logicalBytes;
    if (!allocation.logicalSizeAvailable)
    {
        ++category.logicalUnavailableCount;
    }
    if (allocation.hostUpload)
    {
        AddMemory(m_stats.hostUploadAllocationBytes, m_stats.peakHostUploadAllocationBytes, allocation.info.size);
    }
}

void VulkanMemoryAllocator::MarkAllocationRetiring(VulkanMemoryAllocation& allocation)
{
    std::lock_guard<std::mutex> lock(m_statsMutex);
    if (allocation.tracked && !allocation.retiring)
    {
        allocation.retiring                        = true;
        RHIGPUMemoryStats::CategoryStats& category = m_stats.categories[static_cast<size_t>(allocation.category)];
        uint64_t& retiringBytes  = allocation.deviceLocal ? category.retiringDeviceLocalBytes : category.retiringOtherBytes;
        retiringBytes           += allocation.info.size;
        ++category.retiringCount;
    }
}

void VulkanMemoryAllocator::ReleaseAllocationStats(const VulkanMemoryAllocation& allocation)
{
    // At native destruction release attribution before returning the block to VMA.
    // The callback reducing commitment must never precede removal of its suballocations.
    bool balanced = true;
    if (allocation.tracked)
    {
        std::lock_guard<std::mutex>       lock(m_statsMutex);
        RHIGPUMemoryStats::CategoryStats& category = m_stats.categories[static_cast<size_t>(allocation.category)];
        uint64_t& bytes         = allocation.deviceLocal ? category.deviceLocalAllocationBytes : category.otherAllocationBytes;
        uint32_t& count         = allocation.deviceLocal ? category.deviceLocalAllocationCount : category.otherAllocationCount;
        uint64_t& retiringBytes = allocation.deviceLocal ? category.retiringDeviceLocalBytes : category.retiringOtherBytes;
        balanced                = count > 0 && bytes >= allocation.info.size && category.allocationCount > 0
                               && category.logicalBytes >= allocation.logicalBytes
                               && (allocation.logicalSizeAvailable || category.logicalUnavailableCount > 0)
                               && (!allocation.hostUpload || m_stats.hostUploadAllocationBytes >= allocation.info.size)
                               && (!allocation.retiring || (category.retiringCount > 0 && retiringBytes >= allocation.info.size));
        if (balanced)
        {
            bytes -= allocation.info.size;
            --count;
            --category.allocationCount;
            category.logicalBytes -= allocation.logicalBytes;
            if (!allocation.logicalSizeAvailable)
            {
                --category.logicalUnavailableCount;
            }
            if (allocation.hostUpload)
            {
                m_stats.hostUploadAllocationBytes -= allocation.info.size;
            }
            if (allocation.retiring)
            {
                retiringBytes -= allocation.info.size;
                --category.retiringCount;
            }
        }
    }
    ZEN_RHI_VERIFY(balanced);
}

VulkanMemoryAllocator::~VulkanMemoryAllocator()
{
    if (m_vmaAllocator != VK_NULL_HANDLE)
    {
        VmaTotalStatistics stats;

        vmaCalculateStatistics(m_vmaAllocator, &stats);

        ZEN_RHI_LOG_INFO("VMA Total device memory leaked: {} bytes.", stats.total.statistics.allocationBytes);

        vmaDestroyAllocator(m_vmaAllocator);

        if (m_logMemoryStats)
        {
            ZEN_RHI_LOG_INFO("GPU memory VMA: peak_committed_bytes={} peak_device_local_bytes={} remaining_bytes={}",
                             m_stats.peakCommittedBytes, m_stats.peakDeviceLocalBytes, m_stats.committedBytes);
            ZEN_RHI_LOG_INFO("GPU host upload allocations: peak_bytes={} remaining_bytes={}",
                             m_stats.peakHostUploadAllocationBytes, m_stats.hostUploadAllocationBytes);
        }
    }
}

VkResult VulkanMemoryAllocator::Init(VkInstance                       instance,
                                     VkPhysicalDevice                 gpu,
                                     VkDevice                         device,
                                     const VulkanMemoryAllocatorDesc& desc)
{
    // pass dynamic function pointers to vma
    VmaVulkanFunctions vmaVkFunc{};

    vmaVkFunc.vkGetInstanceProcAddr               = vkGetInstanceProcAddr;

    vmaVkFunc.vkGetDeviceProcAddr                 = vkGetDeviceProcAddr;

    vmaVkFunc.vkAllocateMemory                    = vkAllocateMemory;

    vmaVkFunc.vkBindBufferMemory                  = vkBindBufferMemory;

    vmaVkFunc.vkBindImageMemory                   = vkBindImageMemory;

    vmaVkFunc.vkCreateBuffer                      = vkCreateBuffer;

    vmaVkFunc.vkCreateImage                       = vkCreateImage;

    vmaVkFunc.vkDestroyBuffer                     = vkDestroyBuffer;

    vmaVkFunc.vkDestroyImage                      = vkDestroyImage;

    vmaVkFunc.vkFlushMappedMemoryRanges           = vkFlushMappedMemoryRanges;

    vmaVkFunc.vkFreeMemory                        = vkFreeMemory;

    vmaVkFunc.vkGetBufferMemoryRequirements       = vkGetBufferMemoryRequirements;

    vmaVkFunc.vkGetImageMemoryRequirements        = vkGetImageMemoryRequirements;

    vmaVkFunc.vkGetPhysicalDeviceMemoryProperties = vkGetPhysicalDeviceMemoryProperties;

    vmaVkFunc.vkGetPhysicalDeviceProperties       = vkGetPhysicalDeviceProperties;

    vmaVkFunc.vkInvalidateMappedMemoryRanges      = vkInvalidateMappedMemoryRanges;

    vmaVkFunc.vkMapMemory                         = vkMapMemory;

    vmaVkFunc.vkUnmapMemory                       = vkUnmapMemory;

    vmaVkFunc.vkCmdCopyBuffer                     = vkCmdCopyBuffer;

    VmaAllocatorCreateInfo allocatorCI{};

    allocatorCI.instance         = instance;

    allocatorCI.device           = device;

    allocatorCI.physicalDevice   = gpu;

    allocatorCI.vulkanApiVersion = kVulkanApiVersion;

    if (desc.bufferDeviceAddress)
    {
        allocatorCI.flags |= VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT;
    }

    m_memoryBudget = desc.memoryBudget;

    if (m_memoryBudget)
    {
        allocatorCI.flags |= VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT;
    }

    allocatorCI.pVulkanFunctions = &vmaVkFunc;

    m_logMemoryStats             = desc.logMemoryStats;

    // Block allocation/free callbacks are inexpensive and keep the live UI available
    // without enabling the optional shutdown log or scanning allocations every frame.
    VmaDeviceMemoryCallbacks memoryCallbacks{MemoryAllocated, MemoryFreed, this};

    vkGetPhysicalDeviceMemoryProperties(gpu, &m_memoryProperties);

    // VMA rejects allocations past a heap limit and reports budgets within it, so every budget-driven
    // choice (field scratch, shadow preflight, frames in flight) sees the limited device.
    VkDeviceSize   heapLimits[VK_MAX_MEMORY_HEAPS];
    const uint64_t limit = desc.deviceMemoryLimit;

    for (uint32_t i = 0; i < m_memoryProperties.memoryHeapCount; ++i)
    {
        VkMemoryHeap& heap = m_memoryProperties.memoryHeaps[i];

        const bool limited = limit != 0 && (heap.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0 && heap.size > limit;

        heapLimits[i]      = limited ? limit : VK_WHOLE_SIZE;

        heap.size          = limited ? limit : heap.size;
    }

    allocatorCI.pHeapSizeLimit         = limit != 0 ? heapLimits : nullptr;

    allocatorCI.pDeviceMemoryCallbacks = &memoryCallbacks;

    return vmaCreateAllocator(&allocatorCI, &m_vmaAllocator);
}

void VulkanMemoryAllocator::BeginFrame(uint32_t frame)
{
    vmaSetCurrentFrameIndex(m_vmaAllocator, frame);
}

RHIGPUMemoryStats VulkanMemoryAllocator::GetGPUMemoryStats() const
{
    RHIGPUMemoryStats stats;

    {
        std::lock_guard<std::mutex> lock(m_statsMutex);
        stats = m_stats;
    }
    stats.available = m_vmaAllocator != VK_NULL_HANDLE;

    for (const RHIGPUMemoryStats::CategoryStats& category : stats.categories)
    {
        stats.liveAllocations.logicalBytes               += category.logicalBytes;
        stats.liveAllocations.deviceLocalAllocationBytes += category.deviceLocalAllocationBytes;
        stats.liveAllocations.otherAllocationBytes       += category.otherAllocationBytes;
        stats.liveAllocations.retiringDeviceLocalBytes   += category.retiringDeviceLocalBytes;
        stats.liveAllocations.retiringOtherBytes         += category.retiringOtherBytes;
        stats.liveAllocations.allocationCount            += category.allocationCount;
        stats.liveAllocations.deviceLocalAllocationCount += category.deviceLocalAllocationCount;
        stats.liveAllocations.otherAllocationCount       += category.otherAllocationCount;
        stats.liveAllocations.retiringCount              += category.retiringCount;
        stats.liveAllocations.logicalUnavailableCount    += category.logicalUnavailableCount;
    }

    if (stats.available && m_memoryBudget)
    {
        VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};

        vmaGetHeapBudgets(m_vmaAllocator, budgets);

        stats.budgetAvailable = true;

        stats.heapCount       = m_memoryProperties.memoryHeapCount;

        for (uint32_t i = 0; i < stats.heapCount; ++i)
        {
            stats.heaps[i] = {m_memoryProperties.memoryHeaps[i].size, budgets[i].usage, budgets[i].budget,
                              (m_memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0};
        }
    }

    return stats;
}

RHIGPUMemoryStats VulkanRHI::GetGPUMemoryStats() const
{
    return m_pMemoryAllocator != nullptr ? m_pMemoryAllocator->GetGPUMemoryStats() : RHIGPUMemoryStats{};
}

RHIError VulkanMemoryAllocator::AllocImage(const VkImageCreateInfo*       pImageCI,
                                           bool                           cpuReadable,
                                           VkImage*                       pImage,
                                           VulkanMemoryAllocation*        pAllocation,
                                           const VulkanMemoryAttribution& attribution)
{
    // VMA's default pools sub-allocate small images and buffers from shared blocks.
    VmaAllocationCreateInfo vmaAllocationCI{};

    vmaAllocationCI.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;

    vmaAllocationCI.flags = cpuReadable ? VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT : 0;

    if (m_memoryBudget)
    {
        vmaAllocationCI.flags |= VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT;
    }

    *pImage      = VK_NULL_HANDLE;

    *pAllocation = {};

    const VkResult result =
        vmaCreateImage(m_vmaAllocator, pImageCI, &vmaAllocationCI, pImage, &pAllocation->handle, &pAllocation->info);

    const bool ready = result == VK_SUCCESS && *pImage != VK_NULL_HANDLE && pAllocation->handle != VK_NULL_HANDLE;

    RHIError error{};

    if (ready)
    {
        pAllocation->category             = SanitizeMemoryCategory(attribution.category);
        pAllocation->logicalBytes         = attribution.logicalSizeAvailable ? attribution.logicalBytes : 0;
        pAllocation->logicalSizeAvailable = attribution.logicalSizeAvailable;
        pAllocation->deviceLocal          = IsDeviceLocalMemoryType(pAllocation->info.memoryType);
        pAllocation->tracked              = true;
        RecordAllocationStats(*pAllocation);
    }
    else
    {
        error = m_pRHI->ReportCreationFailure(result, "vmaCreateImage", __FILE__, __LINE__);

        ZEN_RHI_LOG_ERROR("Image allocation failed: {}", GetResultString(result));

        if (*pImage != VK_NULL_HANDLE || pAllocation->handle != VK_NULL_HANDLE)
        {
            vmaDestroyImage(m_vmaAllocator, *pImage, pAllocation->handle);
        }

        *pImage      = VK_NULL_HANDLE;

        *pAllocation = {};
    }

    return error;
}

void VulkanMemoryAllocator::FreeImage(VkImage image, const VulkanMemoryAllocation& memAlloc)
{
    ReleaseAllocationStats(memAlloc);
    vmaDestroyImage(m_vmaAllocator, image, memAlloc.handle);
}

VmaAllocationCreateInfo MakeVmaBufferAllocation(RHIBufferAllocateType allocType, bool budget)
{
    VmaAllocationCreateInfo vmaAllocationCI{};

    if (allocType == RHIBufferAllocateType::eCPURead || allocType == RHIBufferAllocateType::eCPUWrite
        || allocType == RHIBufferAllocateType::eCPUWriteGPURead)
    {
        vmaAllocationCI.flags  = allocType != RHIBufferAllocateType::eCPURead
                                   ? VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT
                                   : VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT;

        vmaAllocationCI.flags |= VMA_ALLOCATION_CREATE_MAPPED_BIT;

        vmaAllocationCI.usage  = allocType == RHIBufferAllocateType::eCPUWriteGPURead ? VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE
                                                                                      : VMA_MEMORY_USAGE_AUTO_PREFER_HOST;

        vmaAllocationCI.requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    }
    else if (allocType == RHIBufferAllocateType::eGPU)
    {
        vmaAllocationCI.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    }

    if (budget)
    {
        vmaAllocationCI.flags |= VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT;
    }

    return vmaAllocationCI;
}

RHIError VulkanMemoryAllocator::AllocBuffer(const VkBufferCreateInfo* pBufferCI,
                                            RHIBufferAllocateType     allocType,
                                            VkBuffer*                 pBuffer,
                                            VulkanMemoryAllocation*   pAllocation,
                                            RHIGPUMemoryCategory      category)
{
    VmaAllocationCreateInfo vmaAllocationCI = MakeVmaBufferAllocation(allocType, m_memoryBudget);

    *pBuffer                                = VK_NULL_HANDLE;

    *pAllocation                            = {};

    // AS build inputs need 16-byte device addresses (instance data); the memory
    // requirements alone do not guarantee it, e.g. for small buffers on AMD.
    const VkDeviceSize minimumAlignment =
        (pBufferCI->usage & VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR) != 0 ? 16 : 0;

    const VkResult result = vmaCreateBufferWithAlignment(m_vmaAllocator, pBufferCI, &vmaAllocationCI, minimumAlignment, pBuffer,
                                                         &pAllocation->handle, &pAllocation->info);

    const bool mappedRequired = (vmaAllocationCI.flags & VMA_ALLOCATION_CREATE_MAPPED_BIT) != 0;

    const bool ready          = result == VK_SUCCESS && *pBuffer != VK_NULL_HANDLE && pAllocation->handle != VK_NULL_HANDLE
                             && (!mappedRequired || pAllocation->info.pMappedData != nullptr);

    RHIError error{};

    if (ready)
    {
        pAllocation->hostUpload =
            allocType == RHIBufferAllocateType::eCPUWrite && (pBufferCI->usage & VK_BUFFER_USAGE_TRANSFER_SRC_BIT) != 0;
        const RHIGPUMemoryCategory requestedCategory = SanitizeMemoryCategory(category);
        pAllocation->category             = (requestedCategory == RHIGPUMemoryCategory::eOther && pAllocation->hostUpload)
                                              ? RHIGPUMemoryCategory::eUpload
                                              : requestedCategory;
        pAllocation->logicalBytes         = pBufferCI->size;
        pAllocation->logicalSizeAvailable = true;
        pAllocation->deviceLocal          = IsDeviceLocalMemoryType(pAllocation->info.memoryType);
        pAllocation->tracked              = true;
        RecordAllocationStats(*pAllocation);
    }
    else
    {
        error = m_pRHI->ReportCreationFailure(result, "vmaCreateBuffer", __FILE__, __LINE__);

        ZEN_RHI_LOG_ERROR("Buffer allocation or persistent mapping failed: {}", GetResultString(result));

        if (*pBuffer != VK_NULL_HANDLE || pAllocation->handle != VK_NULL_HANDLE)
        {
            vmaDestroyBuffer(m_vmaAllocator, *pBuffer, pAllocation->handle);
        }

        *pBuffer     = VK_NULL_HANDLE;

        *pAllocation = {};
    }

    return error;
}

void VulkanMemoryAllocator::FreeBuffer(VkBuffer buffer, const VulkanMemoryAllocation& memAlloc)
{
    ReleaseAllocationStats(memAlloc);
    vmaDestroyBuffer(m_vmaAllocator, buffer, memAlloc.handle);
}
} // namespace zen
