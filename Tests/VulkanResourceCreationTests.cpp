#include "ZenRHI/RHIResource.h"
#include "Vulkan/VulkanDescriptorState.h"
#include "Vulkan/VulkanPipeline.h"
#include "Vulkan/VulkanSetLayout.h"
#include "Vulkan/VulkanTypes.h"
#include "Vulkan/VulkanResourceSharing.h"
#include "Vulkan/VulkanCopyCapabilities.h"
#include "Vulkan/VulkanDevice.h"
#include "ZenRHI/TestSupport/ScopedVulkanCall.h"
#include <gtest/gtest.h>
#include <algorithm>
#include <array>

namespace
{
template <typename Info> void CheckAllocationStorage()
{
    struct SharingCase
    {
        uint32_t                computeFamily;
        uint32_t                transferFamily;
        bool                    transferUsage;
        uint32_t                familyCount;
        std::array<uint32_t, 3> families;
    };

    const SharingCase cases[] = {{2, 2, false, 1, {2}},    {2, 2, true, 1, {2}},      {2, 7, false, 1, {2}},
                                 {2, 7, true, 2, {2, 7}},  {2, 11, false, 1, {2}},    {2, 11, true, 2, {2, 11}},
                                 {7, 2, false, 2, {2, 7}}, {7, 2, true, 2, {2, 7}},   {7, 7, false, 2, {2, 7}},
                                 {7, 7, true, 2, {2, 7}},  {7, 11, false, 2, {2, 7}}, {7, 11, true, 3, {2, 7, 11}}};

    for (const SharingCase& testCase : cases)
    {
        SCOPED_TRACE(testing::Message() << "compute=" << testCase.computeFamily << " transfer=" << testCase.transferFamily
                                        << " transferUsage=" << testCase.transferUsage);

        Info info{};

        bool called = false;

        std::array<uint32_t, 3> consumed{};

        const zen::VulkanQueueSharing sharing =
            zen::MakeQueueSharing(2, testCase.computeFamily, testCase.transferFamily, testCase.transferUsage);

        zen::AllocateWithQueueSharing(info, sharing, [&] {
            called = true;

            if (testCase.familyCount > 1)
            {
                EXPECT_EQ(info.sharingMode, VK_SHARING_MODE_CONCURRENT);

                ASSERT_EQ(info.queueFamilyIndexCount, testCase.familyCount);

                ASSERT_NE(info.pQueueFamilyIndices, nullptr);

                // Read at the allocation boundary, after sharing-mode setup has completed.
                std::copy_n(info.pQueueFamilyIndices, info.queueFamilyIndexCount, consumed.begin());
            }
            else
            {
                EXPECT_EQ(info.sharingMode, VK_SHARING_MODE_EXCLUSIVE);

                EXPECT_EQ(info.queueFamilyIndexCount, 0u);

                EXPECT_EQ(info.pQueueFamilyIndices, nullptr);
            }
        });

        EXPECT_TRUE(called);

        if (testCase.familyCount > 1)
        {
            EXPECT_EQ(consumed, testCase.families);
        }

        EXPECT_EQ(info.queueFamilyIndexCount, 0u);

        EXPECT_EQ(info.pQueueFamilyIndices, nullptr);
    }
}
} // namespace

TEST(VulkanResourceCreationTests, BufferAllocationConsumesLiveQueueFamilyStorage)
{
    CheckAllocationStorage<VkBufferCreateInfo>();
}

TEST(VulkanResourceCreationTests, CompressedTextureFootprintsRoundEachMipToWholeBlocks)
{
    uint64_t bytes = 0;
    EXPECT_TRUE(GetTextureFormatLevelSize(DataFormat::eBC7SRGBBlock, 5, 7, 1, bytes));
    EXPECT_EQ(bytes, 64u);
    EXPECT_TRUE(GetTextureFormatLevelSize(DataFormat::eBC7UNORMBlock, 1, 1, 1, bytes));
    EXPECT_EQ(bytes, 16u);
    EXPECT_TRUE(GetTextureFormatLevelSize(DataFormat::eBC4UNORMBlock, 3, 5, 1, bytes));
    EXPECT_EQ(bytes, 16u);
    EXPECT_TRUE(GetTextureFormatLevelSize(DataFormat::eBC4UNORMBlock, 5, 7, 1, bytes));
    EXPECT_EQ(bytes, 32u);
    EXPECT_TRUE(GetTextureFormatLevelSize(DataFormat::eBC4UNORMBlock, 1, 1, 1, bytes));
    EXPECT_EQ(bytes, 8u);
    EXPECT_TRUE(GetTextureFormatLevelSize(DataFormat::eBC5UNORMBlock, 5, 7, 1, bytes));
    EXPECT_EQ(bytes, 64u);
    EXPECT_TRUE(GetTextureFormatLevelSize(DataFormat::eBC5UNORMBlock, 1, 1, 1, bytes));
    EXPECT_EQ(bytes, 16u);
    EXPECT_TRUE(GetTextureFormatLevelSize(DataFormat::eBC6HUFloatBlock, 5, 5, 6, bytes));
    EXPECT_EQ(bytes, 384u);
    EXPECT_TRUE(GetTextureFormatLevelSize(DataFormat::eBC6HUFloatBlock, 1, 1, 6, bytes));
    EXPECT_EQ(bytes, 96u);
    EXPECT_TRUE(GetTextureFormatLevelSize(DataFormat::eR8G8B8A8UNORM, 3, 5, 1, bytes));
    EXPECT_EQ(bytes, 60u);
    EXPECT_FALSE(GetTextureFormatLevelSize(DataFormat::eBC7UNORMBlock, UINT32_MAX, UINT32_MAX, UINT32_MAX, bytes));
    EXPECT_EQ(bytes, 0u);
    EXPECT_FALSE(GetTextureFormatLevelSize(DataFormat::eBC7UNORMBlock, 0, 7, 1, bytes));
    EXPECT_FALSE(GetTextureFormatLevelSize(DataFormat::eUndefined, 1, 1, 1, bytes));
    EXPECT_TRUE(GetTextureLogicalByteSize(DataFormat::eBC7UNORMBlock, 16, 16, 1, 2, 5, SampleCount::e1, bytes));
    EXPECT_EQ(bytes, 736u);
    EXPECT_TRUE(GetTextureLogicalByteSize(DataFormat::eR8G8B8A8UNORM, 4, 4, 4, 1, 3, SampleCount::e1, bytes));
    EXPECT_EQ(bytes, 292u);
    EXPECT_TRUE(GetTextureLogicalByteSize(DataFormat::eR8G8B8A8UNORM, 4, 4, 1, 1, 1, SampleCount::e4, bytes));
    EXPECT_EQ(bytes, 256u);
    EXPECT_FALSE(GetTextureLogicalByteSize(DataFormat::eUndefined, 4, 4, 1, 1, 1, SampleCount::e1, bytes));
    EXPECT_EQ(bytes, 0u);
    EXPECT_FALSE(
        GetTextureLogicalByteSize(DataFormat::eR32G32B32A32SFloat, UINT32_MAX, UINT32_MAX, 1, 4, 1, SampleCount::e1, bytes));
    EXPECT_EQ(bytes, 0u);
    EXPECT_TRUE(AreTextureColorViewFormatsCompatible(DataFormat::eBC7UNORMBlock, DataFormat::eBC7SRGBBlock));
    EXPECT_FALSE(AreTextureColorViewFormatsCompatible(DataFormat::eBC7UNORMBlock, DataFormat::eBC5UNORMBlock));
    EXPECT_FALSE(AreTextureColorViewFormatsCompatible(DataFormat::eBC4UNORMBlock, DataFormat::eBC5UNORMBlock));
    EXPECT_TRUE(AreTextureColorViewFormatsCompatible(DataFormat::eBC4UNORMBlock, DataFormat::eBC4UNORMBlock));
    EXPECT_TRUE(AreTextureColorViewFormatsCompatible(DataFormat::eBC5UNORMBlock, DataFormat::eBC5UNORMBlock));
    EXPECT_TRUE(AreTextureColorViewFormatsCompatible(DataFormat::eBC6HUFloatBlock, DataFormat::eBC6HUFloatBlock));
    EXPECT_FALSE(AreTextureColorViewFormatsCompatible(DataFormat::eBC6HUFloatBlock, DataFormat::eBC7UNORMBlock));
    EXPECT_FALSE(AreTextureColorViewFormatsCompatible(DataFormat::eBC7UNORMBlock, DataFormat::eR32G32B32A32SFloat));
}

TEST(VulkanResourceCreationTests, ImageAllocationConsumesLiveQueueFamilyStorage)
{
    CheckAllocationStorage<VkImageCreateInfo>();
}

TEST(VulkanResourceCreationTests, CopyCapabilitiesUseOptimalTilingFeaturesOnly)
{
    VkFormatProperties properties{};

    properties.linearTilingFeatures      = VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT
                                         | VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT
                                         | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;

    properties.bufferFeatures            = properties.linearTilingFeatures;

    zen::RHITextureCopyCapabilities caps = zen::MakeTextureCopyCapabilities(properties);

    EXPECT_FALSE(caps.transferSrc || caps.transferDst || caps.blitSrc || caps.blitDst || caps.linearFilter);

    properties.optimalTilingFeatures = properties.linearTilingFeatures & ~VK_FORMAT_FEATURE_BLIT_DST_BIT;

    caps                             = zen::MakeTextureCopyCapabilities(properties);

    EXPECT_TRUE(caps.transferSrc && caps.transferDst && caps.blitSrc && caps.linearFilter);

    EXPECT_FALSE(caps.blitDst);
}

TEST(VulkanResourceCreationTests, QueueCopyCapabilitiesPreserveGranularityAndImplicitTransferSupport)
{
    VkQueueFamilyProperties properties{};

    properties.queueFlags                  = VK_QUEUE_TRANSFER_BIT;

    properties.minImageTransferGranularity = {4, 8, 16};

    zen::RHIQueueCopyCapabilities caps     = zen::MakeQueueCopyCapabilities(properties);

    EXPECT_TRUE(caps.transfer);

    EXPECT_FALSE(caps.graphics || caps.compute);

    EXPECT_EQ(caps.minImageTransferGranularity, (std::array<uint32_t, 3>{4, 8, 16}));

    for (VkQueueFlagBits const flags : {VK_QUEUE_GRAPHICS_BIT, VK_QUEUE_COMPUTE_BIT})
    {
        properties.queueFlags = flags;

        caps                  = zen::MakeQueueCopyCapabilities(properties);

        EXPECT_TRUE(caps.transfer);

        EXPECT_EQ(caps.graphics, flags == VK_QUEUE_GRAPHICS_BIT);

        EXPECT_EQ(caps.compute, flags == VK_QUEUE_COMPUTE_BIT);
    }

    properties.queueFlags                  = VK_QUEUE_SPARSE_BINDING_BIT;

    properties.minImageTransferGranularity = {};

    caps                                   = zen::MakeQueueCopyCapabilities(properties);

    EXPECT_FALSE(caps.transfer);

    EXPECT_EQ(caps.minImageTransferGranularity, (std::array<uint32_t, 3>{0, 0, 0}));
}

TEST(VulkanResourceCreationTests, ViewCreateInfoPreservesSelectedMipsAndArrayShape)
{
    using namespace zen;

    const RHITextureSubresourceRange range = RHITextureSubresourceRange::Color(2, 0, 3, 4);

    const VkImageViewCreateInfo info =
        MakeVkImageViewCreateInfo(RHITextureType::e2D, DataFormat::eR8G8B8A8UNORM, VK_NULL_HANDLE, range);

    EXPECT_EQ(info.sType, VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);

    EXPECT_EQ(info.viewType, VK_IMAGE_VIEW_TYPE_2D_ARRAY);

    EXPECT_EQ(info.subresourceRange.baseMipLevel, 2u);

    EXPECT_EQ(info.subresourceRange.levelCount, 3u);

    EXPECT_EQ(info.subresourceRange.layerCount, 4u);

    EXPECT_EQ(info.subresourceRange.aspectMask, VK_IMAGE_ASPECT_COLOR_BIT);

    const VkImageViewCreateInfo depth = MakeVkImageViewCreateInfo(RHITextureType::e2D, DataFormat::eD32SFloat, VK_NULL_HANDLE,
                                                                  RHITextureSubresourceRange::Depth(1));

    EXPECT_EQ(depth.viewType, VK_IMAGE_VIEW_TYPE_2D);

    EXPECT_EQ(depth.subresourceRange.aspectMask, VK_IMAGE_ASPECT_DEPTH_BIT);

    EXPECT_EQ(depth.subresourceRange.baseMipLevel, 1u);
}

TEST(RHIFormatTests, AllDeclaredTexelFormatsHaveSizes)
{
    const DataFormat formats[] = {DataFormat::eR8UNORM,          DataFormat::eR8UInt,           DataFormat::eR8G8B8SRGB,
                                  DataFormat::eR8G8B8UNORM,      DataFormat::eR8G8B8A8UInt,     DataFormat::eR8G8B8A8SRGB,
                                  DataFormat::eR8G8B8A8UNORM,    DataFormat::eB8G8R8A8UNORM,    DataFormat::eB8G8R8A8SRGB,
                                  DataFormat::eR16UInt,          DataFormat::eR16SInt,          DataFormat::eR16SFloat,
                                  DataFormat::eR16G16UInt,       DataFormat::eR16G16SInt,       DataFormat::eR16G16SFloat,
                                  DataFormat::eR16G16B16UInt,    DataFormat::eR16G16B16SInt,    DataFormat::eR16G16B16SFloat,
                                  DataFormat::eR16G16B16A16UInt, DataFormat::eR16G16B16A16SInt, DataFormat::eR16G16B16A16SFloat,
                                  DataFormat::eR32UInt,          DataFormat::eR32SInt,          DataFormat::eR32SFloat,
                                  DataFormat::eR32G32UInt,       DataFormat::eR32G32SInt,       DataFormat::eR32G32SFloat,
                                  DataFormat::eR32G32B32UInt,    DataFormat::eR32G32B32SInt,    DataFormat::eR32G32B32SFloat,
                                  DataFormat::eR32G32B32A32UInt, DataFormat::eR32G32B32A32SInt, DataFormat::eR32G32B32A32SFloat,
                                  DataFormat::eR64UInt,          DataFormat::eR64SInt,          DataFormat::eR64SFloat,
                                  DataFormat::eR64G64UInt,       DataFormat::eR64G64SInt,       DataFormat::eR64G64SFloat,
                                  DataFormat::eR64G64B64UInt,    DataFormat::eR64G64B64SInt,    DataFormat::eR64G64B64SFloat,
                                  DataFormat::eR64G64B64A64UInt, DataFormat::eR64G64B64A64SInt, DataFormat::eR64G64B64A64SFloat,
                                  DataFormat::eD16UNORM,         DataFormat::eD32SFloat,        DataFormat::eS8UInt,
                                  DataFormat::eD16UNORMS8UInt,   DataFormat::eD24UNORMS8UInt,   DataFormat::eD32SFloatS8UInt};

    for (DataFormat format : formats)
    {
        EXPECT_GT(GetTextureFormatPixelSize(format), 0u) << uint32_t(format);
    }

    EXPECT_EQ(GetTextureFormatPixelSize(DataFormat::eUndefined), 0u);

    EXPECT_EQ(GetTextureFormatPixelSize(static_cast<DataFormat>(UINT32_MAX)), 0u);

    EXPECT_EQ(GetTextureFormatPixelSize(DataFormat::eB8G8R8A8UNORM), 4u);

    EXPECT_EQ(GetTextureFormatPixelSize(DataFormat::eB8G8R8A8SRGB), 4u);

    EXPECT_EQ(GetTextureFormatPixelSize(DataFormat::eD16UNORM), 2u);

    EXPECT_EQ(GetTextureFormatPixelSize(DataFormat::eD24UNORMS8UInt), 4u);

    EXPECT_EQ(GetTextureFormatPixelSize(DataFormat::eD16UNORMS8UInt), 3u);

    EXPECT_EQ(GetTextureFormatPixelSize(DataFormat::eD32SFloatS8UInt), 5u);

    EXPECT_EQ(GetTextureFormatMemoryPixelSize(DataFormat::eD16UNORMS8UInt), 4u);

    EXPECT_EQ(GetTextureFormatMemoryPixelSize(DataFormat::eD32SFloatS8UInt), 8u);

    EXPECT_EQ(GetTextureFormatMemoryPixelSize(DataFormat::eD24UNORMS8UInt), 4u);

    EXPECT_EQ(GetTextureFormatMemoryPixelSize(DataFormat::eR8G8B8A8UNORM), 4u);

    EXPECT_EQ(uint32_t(DataFormat::eR8G8B8UNORM), uint32_t(VK_FORMAT_R8G8B8_UNORM));
}

TEST(RHIHeaderTests, StageNamesCountsAndDefaults)
{
    using namespace zen;

    EXPECT_EQ(RHIShaderStageToString(RHIShaderStage::eFragment), "Fragment");

    EXPECT_EQ(RHIShaderStageToString(RHIShaderStage::eGeometry), "Geometry");

    EXPECT_TRUE(RHIShaderStageFlagToString({}).empty());

    EXPECT_EQ(RHIShaderStageFlagToString(RHIFlags<RHIShaderStageFlagBits>(RHIShaderStageFlagBits::eGeometry)), "Geometry");

    RHIShaderGroupSPIRV group;

    group.SetStageSPIRV(RHIShaderStage::eVertex, {});

    group.SetStageSPIRV(RHIShaderStage::eVertex, {});

    EXPECT_EQ(group.GetStageCount(), 1u);

    group.SetStageSPIRV(RHIShaderStage::eFragment, {});

    EXPECT_EQ(group.GetStageCount(), 2u);

    group.SetStageFlags(int64_t(RHIShaderStageFlagBits::eVertex) | int64_t(RHIShaderStageFlagBits::eFragment));

    group.SetStageSPIRV(RHIShaderStage::eVertex, {});

    EXPECT_EQ(group.GetStageCount(), 2u);

    RHIGfxPipelineColorBlendState blend;

    blend.AddAttachments(MAX_NUM_COLOR_ATTACHMENTS);

    EXPECT_EQ(RHITextureTransition{}.oldUsage, RHITextureUsage::eNone);

    EXPECT_EQ(RHIBufferTransition{}.newAccessMode, RHIAccessMode::eNone);
}

TEST(RHIHeaderDeathTest, ColorBlendStateStopsBeyondTheAttachmentLimit)
{
    using namespace zen;

    const char* message = "A color blend state holds at most MAX_NUM_COLOR_ATTACHMENTS attachments";

    EXPECT_DEATH(
        {
            RHIGfxPipelineColorBlendState blend;

            blend.AddAttachments(MAX_NUM_COLOR_ATTACHMENTS);

            blend.AddAttachment();
        },
        message);

    EXPECT_DEATH(
        {
            RHIGfxPipelineColorBlendState blend;

            blend.AddAttachments(MAX_NUM_COLOR_ATTACHMENTS);

            blend.AddAttachment(RHIGfxPipelineColorBlendState::Attachment{});
        },
        message);

    // A count that would wrap the index sum still stops.
    EXPECT_DEATH(
        {
            RHIGfxPipelineColorBlendState blend;

            blend.AddAttachment();

            blend.AddAttachments(UINT32_MAX);
        },
        message);
}

TEST(VulkanDescriptorLayoutTest, SetsWithEqualBindingsShareOneLayout)
{
    using namespace zen;

    test::ScopedVulkanCall<PFN_vkGetPhysicalDeviceProperties> properties(
        vkGetPhysicalDeviceProperties, [](VkPhysicalDevice, VkPhysicalDeviceProperties* properties) { *properties = {}; });

    test::ScopedVulkanCall<PFN_vkCreateDescriptorSetLayout> create(
        vkCreateDescriptorSetLayout,
        [](VkDevice, const VkDescriptorSetLayoutCreateInfo*, const VkAllocationCallbacks*, VkDescriptorSetLayout* layout) {
            static uintptr_t next = 0;
            *layout               = reinterpret_cast<VkDescriptorSetLayout>(++next);
            return VK_SUCCESS;
        });

    test::ScopedVulkanCall<PFN_vkDestroyDescriptorSetLayout> destroy(
        vkDestroyDescriptorSetLayout, [](VkDevice, VkDescriptorSetLayout, const VkAllocationCallbacks*) {});

    VulkanDevice device(nullptr, VK_NULL_HANDLE);

    VulkanSetLayoutCache cache(&device);

    std::vector<RHIShaderResourceDescriptor> set(2);

    set[0].binding                  = 2;
    set[0].type                     = RHIShaderResourceType::eStorageBuffer;
    set[0].arraySize                = 3;
    set[0].stageFlags               = RHIShaderStageFlagBits::eCompute;
    set[1].binding                  = 7;
    set[1].type                     = RHIShaderResourceType::eSampler;
    set[1].arraySize                = 1;
    set[1].stageFlags               = RHIShaderStageFlagBits::eFragment;

    const VulkanSetLayout* original = cache.GetOrCreate(set);

    ASSERT_NE(original, nullptr);

    // Declaration order and names are not part of a layout.
    std::swap(set[0], set[1]);

    set[0].name = "Renamed";

    EXPECT_EQ(cache.GetOrCreate(set), original);

    set[1].arraySize = 2;

    EXPECT_NE(cache.GetOrCreate(set)->id, original->id);

    set[1].arraySize  = 3;

    set[1].stageFlags = RHIShaderStageFlagBits::eVertex;

    EXPECT_NE(cache.GetOrCreate(set)->id, original->id);

    set[1].stageFlags              = RHIShaderStageFlagBits::eCompute;

    set[1].type                    = RHIShaderResourceType::eUniformBuffer;

    const VulkanSetLayout* uniform = cache.GetOrCreate(set);

    EXPECT_NE(uniform->id, original->id);

    ASSERT_EQ(uniform->dynamicOffsets.size(), 1u);

    EXPECT_EQ(uniform->dynamicOffsets[0].binding, 2u);

    EXPECT_EQ(uniform->dynamicOffsets[0].count, 3u);
}
