#pragma once

#include <cstdint>
#include <array>

namespace zen
{
enum class RHIGPUMemoryCategory : uint8_t
{
    eOther                 = 0,
    eMaterialTexture       = 1,
    eGeometry              = 2,
    eAccelerationStructure = 3,
    eGIHistory             = 4,
    eReflectionHistory     = 5,
    eRenderTarget          = 6,
    eTransient             = 7,
    eUpload                = 8,
    eShadowLighting        = 9,
    eCount                 = 10
};

// Commitment counters cover this allocator, including pools and pending retirement.
// Live allocation attribution covers owned resource suballocations separately from
// allocator block commitments, host upload stats, and driver heap budgets.
// Optional heap usage/budgets are driver estimates and can include external usage.
struct RHIGPUMemoryStats
{
    static constexpr uint32_t kCategoryCount = static_cast<uint32_t>(RHIGPUMemoryCategory::eCount);

    struct Heap
    {
        uint64_t sizeBytes{0};
        uint64_t usageBytes{0};
        uint64_t budgetBytes{0};
        bool     deviceLocal{false};
    };

    struct CategoryStats
    {
        uint64_t logicalBytes{0};
        uint64_t deviceLocalAllocationBytes{0};
        uint64_t otherAllocationBytes{0};
        uint64_t retiringDeviceLocalBytes{0};
        uint64_t retiringOtherBytes{0};
        uint32_t allocationCount{0};
        uint32_t deviceLocalAllocationCount{0};
        uint32_t otherAllocationCount{0};
        uint32_t retiringCount{0};
        uint32_t logicalUnavailableCount{0};

        uint64_t GetAllocationBytes() const
        {
            return deviceLocalAllocationBytes + otherAllocationBytes;
        }

        uint64_t GetRetiringBytes() const
        {
            return retiringDeviceLocalBytes + retiringOtherBytes;
        }
    };

    bool     available{false};
    uint64_t committedBytes{0};
    uint64_t peakCommittedBytes{0};
    uint64_t deviceLocalBytes{0};
    uint64_t peakDeviceLocalBytes{0};
    // Native allocations for CPU-write transfer-source buffers, through actual
    // backend destruction. Includes resource alignment, excludes allocator pools.
    uint64_t             hostUploadAllocationBytes{0};
    uint64_t             peakHostUploadAllocationBytes{0};
    bool                 budgetAvailable{false};
    uint32_t             heapCount{0};
    std::array<Heap, 16> heaps{};
    // Live VMA suballocations owned by ZenRHI buffers/textures, distinct from
    // allocator block commitments and driver-reported residency or heap usage.
    CategoryStats                             liveAllocations{};
    std::array<CategoryStats, kCategoryCount> categories{};

    const CategoryStats& GetCategory(RHIGPUMemoryCategory category) const
    {
        const uint32_t rawIndex = static_cast<uint32_t>(category);
        const uint32_t index    = rawIndex < kCategoryCount ? rawIndex : static_cast<uint32_t>(RHIGPUMemoryCategory::eOther);
        return categories[index];
    }

    bool IsUnderPressure() const
    {
        bool pressure = false;

        for (uint32_t i = 0; budgetAvailable && i < heapCount && i < heaps.size(); ++i)
        {
            const Heap& heap = heaps[i];

            pressure |=
                heap.deviceLocal && heap.budgetBytes != 0 && heap.usageBytes >= heap.budgetBytes - heap.budgetBytes / 10;
        }

        return pressure;
    }
};
} // namespace zen
