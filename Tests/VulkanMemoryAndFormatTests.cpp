#include "VulkanIntegrationFixture.h"
#include "Vulkan/VulkanBuffer.h"
#include "Vulkan/VulkanCommandList.h"
#include "Vulkan/VulkanDevice.h"
#include "Vulkan/VulkanMemory.h"
#include "Vulkan/VulkanQueue.h"
#include "Vulkan/VulkanTexture.h"
#include <gtest/gtest.h>
#include <algorithm>
#include <array>
#include <cstring>

namespace
{
using namespace zen;

uint32_t FormatBytesOrBlockSize(DataFormat format, bool& isCompressed)
{
    uint32_t size = 0;
    isCompressed  = false;

    switch (format)
    {
        case DataFormat::eBC4UNORMBlock:
            size         = 8;
            isCompressed = true;
            break;
        case DataFormat::eBC5UNORMBlock:
        case DataFormat::eBC7UNORMBlock:
        case DataFormat::eBC7SRGBBlock:
            size         = 16;
            isCompressed = true;
            break;
        default: size = GetTextureFormatPixelSize(format); break;
    }

    return size;
}

uint64_t MipByteSize(uint32_t width, uint32_t height, DataFormat format)
{
    bool           compressed = false;
    const uint32_t unitBytes  = FormatBytesOrBlockSize(format, compressed);
    uint64_t       result     = 0;

    if (compressed)
    {
        const uint64_t blocksX = (uint64_t(width) + 3u) / 4u;
        const uint64_t blocksY = (uint64_t(height) + 3u) / 4u;
        result                 = blocksX * blocksY * unitBytes;
    }
    else
    {
        result = uint64_t(width) * uint64_t(height) * unitBytes;
    }

    return result;
}

void SubmitAndWaitGraphics(VulkanRHI& rhi, VulkanCommandListContext& context)
{
    VkMemoryBarrier hostBarrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    hostBarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    hostBarrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(context.GetCommandBuffer()->GetVkHandle(), VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 1, &hostBarrier, 0, nullptr, 0, nullptr);

    HeapVector<VulkanWorkload*> workloads;
    context.CollectWorkloads(workloads);
    VulkanQueue* queue = rhi.GetDevice()->GetGfxQueue();
    for (VulkanWorkload* workload : workloads)
    {
        queue->EnqueueWorkload(workload);
    }

    uint64_t serial = 0;
    ASSERT_EQ(queue->SubmitPendingWorkloads(serial), RHISubmissionResult::eSuccess);
    ASSERT_TRUE(queue->WaitForCompletion(serial, UINT64_MAX));
}

void TransitionImage(VkCommandBuffer                commands,
                     VkImage                        image,
                     VkImageLayout                  oldLayout,
                     VkImageLayout                  newLayout,
                     VkAccessFlags                  srcAccess,
                     VkAccessFlags                  dstAccess,
                     VkPipelineStageFlags           srcStage,
                     VkPipelineStageFlags           dstStage,
                     const VkImageSubresourceRange& range)
{
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.srcAccessMask       = srcAccess;
    barrier.dstAccessMask       = dstAccess;
    barrier.oldLayout           = oldLayout;
    barrier.newLayout           = newLayout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image               = image;
    barrier.subresourceRange    = range;
    vkCmdPipelineBarrier(commands, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
}

class VulkanMemoryAndFormatTest : public testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        s_session = MakeUnique<test::VulkanSession>();
    }

    static void TearDownTestSuite()
    {
        if (s_session)
        {
            s_session->rhi.WaitDeviceIdle();
            s_session.Reset();
        }
    }

    void TearDown() override
    {
        if (s_session)
        {
            s_session->rhi.WaitDeviceIdle();
        }
    }

    static UniquePtr<test::VulkanSession> s_session;
};

UniquePtr<test::VulkanSession> VulkanMemoryAndFormatTest::s_session{};

TEST_F(VulkanMemoryAndFormatTest, BlockCompressedAndHDRFormatMipsRoundTripExactBytes)
{
    VulkanRHI&                      rhi     = s_session->rhi;
    const std::array<DataFormat, 7> formats = {
        DataFormat::eBC4UNORMBlock,      DataFormat::eBC5UNORMBlock,    DataFormat::eBC7UNORMBlock, DataFormat::eBC7SRGBBlock,
        DataFormat::eR16G16B16A16SFloat, DataFormat::eR32G32B32A32UInt, DataFormat::eR32SFloat,
    };

    VulkanCommandListContext* context =
        static_cast<VulkanCommandListContext*>(rhi.GetCommandContext(RHICommandContextType::eGraphics));
    ASSERT_NE(context, nullptr);

    for (const DataFormat format : formats)
    {
        SCOPED_TRACE(static_cast<uint32_t>(format));
        constexpr uint32_t baseSize  = 16u;
        constexpr uint32_t mipLevels = 5u;

        RHITextureCreateInfo texInfo{};
        texInfo.type    = RHITextureType::e2D;
        texInfo.format  = format;
        texInfo.width   = baseSize;
        texInfo.height  = baseSize;
        texInfo.mipmaps = mipLevels;
        texInfo.usageFlags.SetFlags(RHITextureUsageFlagBits::eSampled, RHITextureUsageFlagBits::eTransferDst,
                                    RHITextureUsageFlagBits::eTransferSrc);

        VulkanTexture* texture = static_cast<VulkanTexture*>(rhi.CreateTexture(texInfo));
        ASSERT_NE(texture, nullptr);

        uint64_t                totalBytes = 0;
        std::array<uint64_t, 5> mipOffsets{};
        std::array<uint64_t, 5> mipSizes{};
        for (uint32_t mip = 0; mip < mipLevels; ++mip)
        {
            const uint32_t dim  = std::max(1u, baseSize >> mip);
            totalBytes          = (totalBytes + 15u) & ~uint64_t(15u);
            mipOffsets[mip]     = totalBytes;
            mipSizes[mip]       = MipByteSize(dim, dim, format);
            totalBytes         += mipSizes[mip];
        }

        RHIBufferCreateInfo stageInfo{};
        stageInfo.size         = totalBytes;
        stageInfo.allocateType = RHIBufferAllocateType::eCPUWrite;
        stageInfo.usageFlags.SetFlag(RHIBufferUsageFlagBits::eTransferSrcBuffer);
        VulkanBuffer* uploadBuf = static_cast<VulkanBuffer*>(rhi.CreateBuffer(stageInfo));
        ASSERT_NE(uploadBuf, nullptr);

        RHIBufferCreateInfo readInfo{};
        readInfo.size         = totalBytes;
        readInfo.allocateType = RHIBufferAllocateType::eCPURead;
        readInfo.usageFlags.SetFlag(RHIBufferUsageFlagBits::eTransferDstBuffer);
        VulkanBuffer* readBuf = static_cast<VulkanBuffer*>(rhi.CreateBuffer(readInfo));
        ASSERT_NE(readBuf, nullptr);

        HeapVector<uint8_t> expected(static_cast<size_t>(totalBytes), 0u);
        for (uint32_t mip = 0; mip < mipLevels; ++mip)
        {
            for (uint64_t b = 0; b < mipSizes[mip]; ++b)
            {
                expected[static_cast<size_t>(mipOffsets[mip] + b)] =
                    static_cast<uint8_t>(((mip + 1u) * 37u + (b * 13u) + static_cast<uint32_t>(format)) & 0xFFu);
            }
        }
        uint8_t* mappedUpload = uploadBuf->Map();
        ASSERT_NE(mappedUpload, nullptr);
        std::memcpy(mappedUpload, expected.data(), expected.size());
        uploadBuf->Unmap();

        ASSERT_TRUE(context->EnsureRecording());
        const VkCommandBuffer         commands = context->GetCommandBuffer()->GetVkHandle();
        const VkImageSubresourceRange allMips  = {VK_IMAGE_ASPECT_COLOR_BIT, 0, mipLevels, 0, 1};
        TransitionImage(commands, texture->GetVkImage(), VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                        VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                        allMips);

        HeapVector<RHIBufferTextureCopyRegion> regions(mipLevels);
        for (uint32_t mip = 0; mip < mipLevels; ++mip)
        {
            const uint32_t dim                      = std::max(1u, baseSize >> mip);
            regions[mip].bufferOffset               = mipOffsets[mip];
            regions[mip].textureSubresources.aspect = RHIFlags<RHITextureAspectFlagBits>(RHITextureAspectFlagBits::eColor);
            regions[mip].textureSubresources.mipmap = mip;
            regions[mip].textureSubresources.baseArrayLayer = 0;
            regions[mip].textureSubresources.layerCount     = 1;
            regions[mip].textureSize                        = {dim, dim, 1};
        }
        context->RHICopyBufferToTexture(uploadBuf, texture, regions);

        TransitionImage(commands, texture->GetVkImage(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, allMips);

        context->RHICopyTextureToBuffer(texture, readBuf, regions);
        SubmitAndWaitGraphics(rhi, *context);

        const uint8_t* mappedRead = readBuf->Map();
        ASSERT_NE(mappedRead, nullptr);
        for (uint32_t mip = 0; mip < mipLevels; ++mip)
        {
            const int cmp = std::memcmp(mappedRead + mipOffsets[mip], expected.data() + mipOffsets[mip],
                                        static_cast<size_t>(mipSizes[mip]));
            EXPECT_EQ(cmp, 0) << "Mip " << mip << " mismatch";
        }
        readBuf->Unmap();

        rhi.DestroyBuffer(readBuf);
        rhi.DestroyBuffer(uploadBuf);
        rhi.DestroyTexture(texture);
    }

    ZEN_DELETE(context);
}

TEST_F(VulkanMemoryAndFormatTest, VmaAliasingSharesPhysicalBlockAcrossBufferAndImageCleanly)
{
    VulkanRHI&             rhi       = s_session->rhi;
    VulkanMemoryAllocator* allocator = VulkanRHITestAccess::GetMemoryAllocator(rhi);
    ASSERT_NE(allocator, nullptr);
    const VmaAllocator vma = allocator->GetVmaAllocator();
    ASSERT_NE(vma, VK_NULL_HANDLE);

    VmaTotalStatistics statsBefore{};
    vmaCalculateStatistics(vma, &statsBefore);

    const VkDevice           vkDevice    = rhi.GetVkDevice();
    const VkDeviceSize       granularity = rhi.GetDevice()->GetPhysicalDeviceProperties().limits.bufferImageGranularity;
    constexpr VkDeviceSize   kBufBytes   = 65536;
    constexpr uint32_t       kTexDim     = 64;
    const VkBufferCreateInfo bufCI{
        VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        nullptr,
        0,
        kBufBytes,
        VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        VK_SHARING_MODE_EXCLUSIVE,
        0,
        nullptr,
    };
    const VkImageCreateInfo imgCI{
        VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        nullptr,
        0,
        VK_IMAGE_TYPE_2D,
        VK_FORMAT_R32_UINT,
        {kTexDim, kTexDim, 1},
        1,
        1,
        VK_SAMPLE_COUNT_1_BIT,
        VK_IMAGE_TILING_OPTIMAL,
        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_STORAGE_BIT,
        VK_SHARING_MODE_EXCLUSIVE,
        0,
        nullptr,
        VK_IMAGE_LAYOUT_UNDEFINED,
    };

    VkBuffer tempBuf = VK_NULL_HANDLE;
    VkImage  tempImg = VK_NULL_HANDLE;
    ASSERT_EQ(vkCreateBuffer(vkDevice, &bufCI, nullptr, &tempBuf), VK_SUCCESS);
    ASSERT_EQ(vkCreateImage(vkDevice, &imgCI, nullptr, &tempImg), VK_SUCCESS);

    VkMemoryRequirements bufReq{};
    VkMemoryRequirements imgReq{};
    vkGetBufferMemoryRequirements(vkDevice, tempBuf, &bufReq);
    vkGetImageMemoryRequirements(vkDevice, tempImg, &imgReq);
    vkDestroyBuffer(vkDevice, tempBuf, nullptr);
    vkDestroyImage(vkDevice, tempImg, nullptr);

    const uint32_t commonTypeBits = bufReq.memoryTypeBits & imgReq.memoryTypeBits;
    ASSERT_NE(commonTypeBits, 0u);

    VkMemoryRequirements heapReq{};
    heapReq.size           = std::max(bufReq.size, imgReq.size);
    heapReq.alignment      = std::max({bufReq.alignment, imgReq.alignment, granularity});
    heapReq.memoryTypeBits = commonTypeBits;

    VmaAllocationCreateInfo allocCI{};
    allocCI.usage                 = VMA_MEMORY_USAGE_UNKNOWN;
    allocCI.requiredFlags         = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;

    VmaAllocation     sharedBlock = VK_NULL_HANDLE;
    VmaAllocationInfo blockInfo{};
    ASSERT_EQ(vmaAllocateMemory(vma, &heapReq, &allocCI, &sharedBlock, &blockInfo), VK_SUCCESS);

    VkBuffer aliasedBuf = VK_NULL_HANDLE;
    VkImage  aliasedImg = VK_NULL_HANDLE;
    ASSERT_EQ(vmaCreateAliasingBuffer2(vma, sharedBlock, 0, &bufCI, &aliasedBuf), VK_SUCCESS);
    ASSERT_EQ(vmaCreateAliasingImage2(vma, sharedBlock, 0, &imgCI, &aliasedImg), VK_SUCCESS);

    RHIBufferCreateInfo readInfo{};
    readInfo.size         = kTexDim * kTexDim * sizeof(uint32_t);
    readInfo.allocateType = RHIBufferAllocateType::eCPURead;
    readInfo.usageFlags.SetFlag(RHIBufferUsageFlagBits::eTransferDstBuffer);
    VulkanBuffer* readBuf = static_cast<VulkanBuffer*>(rhi.CreateBuffer(readInfo));
    ASSERT_NE(readBuf, nullptr);

    VulkanCommandListContext* context =
        static_cast<VulkanCommandListContext*>(rhi.GetCommandContext(RHICommandContextType::eGraphics));
    ASSERT_NE(context, nullptr);
    ASSERT_TRUE(context->EnsureRecording());
    const VkCommandBuffer commands = context->GetCommandBuffer()->GetVkHandle();

    // Phase 1: write sentinel into aliased buffer.
    vkCmdFillBuffer(commands, aliasedBuf, 0, kBufBytes, 0x11223344u);

    // Aliasing barrier: flush buffer writes before transitioning aliased image from UNDEFINED.
    const VkImageSubresourceRange imgRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    TransitionImage(commands, aliasedImg, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, imgRange);

    // Phase 2: clear aliased image to a distinct sentinel and copy to CPU readback buffer.
    VkClearColorValue clearColor{};
    clearColor.uint32[0] = 0xAABBCCDDu;
    vkCmdClearColorImage(commands, aliasedImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clearColor, 1, &imgRange);

    TransitionImage(commands, aliasedImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, imgRange);

    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent      = {kTexDim, kTexDim, 1};
    vkCmdCopyImageToBuffer(commands, aliasedImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readBuf->GetVkBuffer(), 1, &copy);

    SubmitAndWaitGraphics(rhi, *context);

    const uint32_t* pixels = reinterpret_cast<const uint32_t*>(readBuf->Map());
    ASSERT_NE(pixels, nullptr);
    for (uint32_t i = 0; i < kTexDim * kTexDim; ++i)
    {
        EXPECT_EQ(pixels[i], 0xAABBCCDDu) << i;
    }
    readBuf->Unmap();

    ZEN_DELETE(context);
    rhi.DestroyBuffer(readBuf);
    vkDestroyImage(vkDevice, aliasedImg, nullptr);
    vkDestroyBuffer(vkDevice, aliasedBuf, nullptr);
    vmaFreeMemory(vma, sharedBlock);

    VmaTotalStatistics statsAfter{};
    vmaCalculateStatistics(vma, &statsAfter);
    EXPECT_EQ(statsAfter.total.statistics.allocationBytes, statsBefore.total.statistics.allocationBytes);
    EXPECT_EQ(statsAfter.total.statistics.allocationCount, statsBefore.total.statistics.allocationCount);
}

TEST_F(VulkanMemoryAndFormatTest, Texture3DAndCubePreserveDistinctSlicesAndFaces)
{
    VulkanRHI&                rhi = s_session->rhi;
    VulkanCommandListContext* context =
        static_cast<VulkanCommandListContext*>(rhi.GetCommandContext(RHICommandContextType::eGraphics));
    ASSERT_NE(context, nullptr);

    // 3D texture (8x8x8 R32UInt)
    constexpr uint32_t   kDim3D   = 8;
    constexpr uint64_t   kBytes3D = uint64_t(kDim3D) * kDim3D * kDim3D * sizeof(uint32_t);
    RHITextureCreateInfo tex3DInfo{};
    tex3DInfo.type   = RHITextureType::e3D;
    tex3DInfo.format = DataFormat::eR32UInt;
    tex3DInfo.width  = kDim3D;
    tex3DInfo.height = kDim3D;
    tex3DInfo.depth  = kDim3D;
    tex3DInfo.usageFlags.SetFlags(RHITextureUsageFlagBits::eSampled, RHITextureUsageFlagBits::eTransferDst,
                                  RHITextureUsageFlagBits::eTransferSrc);
    VulkanTexture* tex3D = static_cast<VulkanTexture*>(rhi.CreateTexture(tex3DInfo));
    ASSERT_NE(tex3D, nullptr);

    // Cube texture (8x8x6 R32UInt)
    constexpr uint32_t   kCubeDim   = 8;
    constexpr uint64_t   kBytesCube = uint64_t(kCubeDim) * kCubeDim * 6u * sizeof(uint32_t);
    RHITextureCreateInfo cubeInfo{};
    cubeInfo.type        = RHITextureType::eCube;
    cubeInfo.format      = DataFormat::eR32UInt;
    cubeInfo.width       = kCubeDim;
    cubeInfo.height      = kCubeDim;
    cubeInfo.arrayLayers = 6;
    cubeInfo.usageFlags.SetFlags(RHITextureUsageFlagBits::eSampled, RHITextureUsageFlagBits::eTransferDst,
                                 RHITextureUsageFlagBits::eTransferSrc);
    VulkanTexture* cube = static_cast<VulkanTexture*>(rhi.CreateTexture(cubeInfo));
    ASSERT_NE(cube, nullptr);

    const uint64_t      totalBytes = kBytes3D + kBytesCube;
    RHIBufferCreateInfo upInfo{};
    upInfo.size         = totalBytes;
    upInfo.allocateType = RHIBufferAllocateType::eCPUWrite;
    upInfo.usageFlags.SetFlag(RHIBufferUsageFlagBits::eTransferSrcBuffer);
    VulkanBuffer* upload = static_cast<VulkanBuffer*>(rhi.CreateBuffer(upInfo));
    ASSERT_NE(upload, nullptr);

    RHIBufferCreateInfo rdInfo{};
    rdInfo.size         = totalBytes;
    rdInfo.allocateType = RHIBufferAllocateType::eCPURead;
    rdInfo.usageFlags.SetFlag(RHIBufferUsageFlagBits::eTransferDstBuffer);
    VulkanBuffer* readback = static_cast<VulkanBuffer*>(rhi.CreateBuffer(rdInfo));
    ASSERT_NE(readback, nullptr);

    uint32_t* upData = reinterpret_cast<uint32_t*>(upload->Map());
    ASSERT_NE(upData, nullptr);
    for (uint32_t i = 0; i < totalBytes / sizeof(uint32_t); ++i)
    {
        upData[i] = 0x5A000000u | i;
    }
    upload->Unmap();

    ASSERT_TRUE(context->EnsureRecording());
    const VkCommandBuffer         commands = context->GetCommandBuffer()->GetVkHandle();
    const VkImageSubresourceRange range3D  = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    const VkImageSubresourceRange rangeCb  = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 6};

    TransitionImage(commands, tex3D->GetVkImage(), VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, range3D);
    TransitionImage(commands, cube->GetVkImage(), VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, rangeCb);

    RHIBufferTextureCopyRegion copy3D{};
    copy3D.bufferOffset                   = 0;
    copy3D.textureSubresources.aspect     = RHIFlags<RHITextureAspectFlagBits>(RHITextureAspectFlagBits::eColor);
    copy3D.textureSubresources.layerCount = 1;
    copy3D.textureSize                    = {kDim3D, kDim3D, kDim3D};
    context->RHICopyBufferToTexture(upload, tex3D, MakeVecView(copy3D));

    RHIBufferTextureCopyRegion copyCube{};
    copyCube.bufferOffset                   = kBytes3D;
    copyCube.textureSubresources.aspect     = RHIFlags<RHITextureAspectFlagBits>(RHITextureAspectFlagBits::eColor);
    copyCube.textureSubresources.layerCount = 6;
    copyCube.textureSize                    = {kCubeDim, kCubeDim, 1};
    context->RHICopyBufferToTexture(upload, cube, MakeVecView(copyCube));

    TransitionImage(commands, tex3D->GetVkImage(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, range3D);
    TransitionImage(commands, cube->GetVkImage(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, rangeCb);

    context->RHICopyTextureToBuffer(tex3D, readback, MakeVecView(copy3D));
    context->RHICopyTextureToBuffer(cube, readback, MakeVecView(copyCube));
    SubmitAndWaitGraphics(rhi, *context);

    const uint32_t* rdData = reinterpret_cast<const uint32_t*>(readback->Map());
    ASSERT_NE(rdData, nullptr);
    for (uint32_t i = 0; i < totalBytes / sizeof(uint32_t); ++i)
    {
        EXPECT_EQ(rdData[i], 0x5A000000u | i) << i;
    }
    readback->Unmap();

    ZEN_DELETE(context);
    rhi.DestroyBuffer(readback);
    rhi.DestroyBuffer(upload);
    rhi.DestroyTexture(cube);
    rhi.DestroyTexture(tex3D);
}

} // namespace
