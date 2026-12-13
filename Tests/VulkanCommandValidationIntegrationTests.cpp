#include "VulkanIntegrationFixture.h"
#include "ZenRHI/TestSupport/ScopedVulkanCall.h"
#include "Vulkan/VulkanAccelerationStructure.h"
#include "Vulkan/VulkanBuffer.h"
#include "Vulkan/VulkanUniformRing.h"
#include "Vulkan/VulkanCommandList.h"
#include "Vulkan/VulkanDevice.h"
#include <gtest/gtest.h>

namespace
{
using namespace zen;

struct CommandValidationObserver
{
    static inline uint32_t               pushes;
    static inline PFN_vkCmdPushConstants push;
    static VKAPI_ATTR void VKAPI_CALL    Push(VkCommandBuffer    buffer,
                                              VkPipelineLayout   layout,
                                              VkShaderStageFlags stages,
                                              uint32_t           offset,
                                              uint32_t           size,
                                              const void*        data)
    {
        ++pushes;
        push(buffer, layout, stages, offset, size, data);
    }
    static inline uint32_t                                    sizeQueries;
    static inline VkGeometryFlagsKHR                          lastGeometryFlags;
    static inline PFN_vkGetAccelerationStructureBuildSizesKHR sizes;
    static VKAPI_ATTR void VKAPI_CALL                         Sizes(VkDevice                                           device,
                                                                    VkAccelerationStructureBuildTypeKHR                type,
                                                                    const VkAccelerationStructureBuildGeometryInfoKHR* info,
                                                                    const uint32_t*                                    counts,
                                                                    VkAccelerationStructureBuildSizesInfoKHR*          result)
    {
        ++sizeQueries;
        lastGeometryFlags =
            (info != nullptr && info->geometryCount > 0 && info->pGeometries != nullptr) ? info->pGeometries[0].flags : 0u;
        sizes(device, type, info, counts, result);
    }
};

struct ScopedDisabledDrawFeatures
{
    explicit ScopedDisabledDrawFeatures(VulkanDevice* device) :
        features(const_cast<VkPhysicalDeviceFeatures&>(device->GetPhysicalDeviceFeatures())), original(features)
    {
        features.multiDrawIndirect = VK_FALSE;
        features.wideLines         = VK_FALSE;
        features.depthBiasClamp    = VK_FALSE;
    }
    ~ScopedDisabledDrawFeatures()
    {
        features = original;
    }
    VkPhysicalDeviceFeatures& features;
    VkPhysicalDeviceFeatures  original;
};
} // namespace

TEST(VulkanCommandValidationIntegrationTest, OversizedPackedUniformAllocationFailsWithoutGrowing)
{
    test::VulkanSession session;
    VulkanUniformRing   allocator(&session.rhi);
    allocator.Init(1, 4 * 1024 * 1024, 1);
    const RHIResult<VulkanUniformBlock> oversized = allocator.Alloc(4 * 1024 * 1024 + 1);
    EXPECT_FALSE(oversized);
    EXPECT_EQ(allocator.GetAllocatedBlockCount(0), 0u);
    EXPECT_EQ(oversized.GetError().code, RHIErrorCode::eUnsupported);
    EXPECT_STREQ(oversized.GetError().operation, "Allocate packed uniform buffer");
    EXPECT_TRUE(static_cast<bool>(allocator.Alloc(16)));
    allocator.Destroy();
}

TEST(VulkanCommandValidationIntegrationTest, PushConstantsValidatePayloadAlignmentAndDeclaredRange)
{
    test::VulkanSession session;
    RHIShaderCreateInfo info;
    test::SetShaderStage(info, RHIShaderStage::eCompute, "binding_push_constants.comp.spv");
    RHIResourcePtr<RHIShader> shader = RHIResourcePtr<RHIShader>::Adopt(session.rhi.CreateShader(info));
    ASSERT_TRUE(shader);
    RHIResourcePtr<RHIPipeline> pipeline =
        RHIResourcePtr<RHIPipeline>::Adopt(session.rhi.CreatePipeline(RHIComputePipelineCreateInfo{shader.Get()}));
    ASSERT_TRUE(pipeline);
    VulkanCommandListContext context(RHICommandContextType::eGraphics, session.rhi.GetDevice());
    const uint32_t           values[3]{1, 2, 3};
    const uint8_t*           bytes = reinterpret_cast<const uint8_t*>(values);
    struct InvalidRange
    {
        const uint8_t* data;
        uint32_t       size;
        uint32_t       offset;
    };
    const InvalidRange invalid[]{{bytes, 4, 1},   {bytes, 3, 0}, {bytes, 12, 0},        {bytes, 4, 8},
                                 {nullptr, 4, 0}, {bytes, 0, 0}, {bytes, 4, UINT32_MAX}};
    CommandValidationObserver::push   = vkCmdPushConstants;
    CommandValidationObserver::pushes = 0;
    test::ScopedVulkanCall hook(vkCmdPushConstants, CommandValidationObserver::Push);
    for (const InvalidRange& range : invalid)
    {
        context.RHIDiscardRecording();
        context.RHISetPushConstants(pipeline.Get(), MakeVecView(range.data, size_t(range.size)), range.offset);
        EXPECT_EQ(context.GetRecordingError().code, RHIErrorCode::eInvalidArgument);
    }
    EXPECT_EQ(CommandValidationObserver::pushes, 0u);
    context.RHIDiscardRecording();
    context.RHISetPushConstants(pipeline.Get(), MakeVecView(bytes, size_t(4)), 4);
    context.RHISetPushConstants(pipeline.Get(), MakeVecView(bytes, size_t(8)));
    EXPECT_FALSE(context.GetRecordingError().IsFailure());
    EXPECT_EQ(CommandValidationObserver::pushes, 2u);
    context.RHIDiscardRecording();

    test::SetShaderStage(info, RHIShaderStage::eCompute, "descriptor_storage.comp.spv");
    RHIResourcePtr<RHIShader> noPushShader = RHIResourcePtr<RHIShader>::Adopt(session.rhi.CreateShader(info));
    ASSERT_TRUE(noPushShader);
    RHIResourcePtr<RHIPipeline> noPush =
        RHIResourcePtr<RHIPipeline>::Adopt(session.rhi.CreatePipeline(RHIComputePipelineCreateInfo{noPushShader.Get()}));
    ASSERT_TRUE(noPush);
    context.RHISetPushConstants(noPush.Get(), MakeVecView(bytes, size_t(4)));
    EXPECT_EQ(context.GetRecordingError().code, RHIErrorCode::eInvalidArgument);
    EXPECT_EQ(CommandValidationObserver::pushes, 2u);

    RHICommandList* commands = RHICommandList::Create(session.rhi.GetCommandContext(RHICommandContextType::eGraphics));
    commands->SetPushConstants(pipeline.Get(), nullptr, 4, 0);
    commands->Execute();
    EXPECT_EQ(commands->GetContext()->RHIGetRecordingError().code, RHIErrorCode::eInvalidArgument);
    EXPECT_EQ(CommandValidationObserver::pushes, 2u);
    ZEN_DELETE(commands);
}

TEST(VulkanCommandValidationIntegrationTest, UnsupportedIndirectCountAndDynamicFeaturesRejectBeforeDrawing)
{
    test::VulkanSession        session;
    ScopedDisabledDrawFeatures features(session.rhi.GetDevice());
    VulkanCommandListContext   context(RHICommandContextType::eGraphics, session.rhi.GetDevice());
    context.RHIDrawIndexedIndirect(nullptr, nullptr, DataFormat::eR32UInt, 0, 0, 2, 20);
    EXPECT_EQ(context.GetRecordingError().code, RHIErrorCode::eUnsupported);
    context.RHIDiscardRecording();
    context.RHISetLineWidth(2);
    EXPECT_EQ(context.GetRecordingError().code, RHIErrorCode::eUnsupported);
    context.RHIDiscardRecording();
    context.RHISetDepthBias(0, 1, 0);
    EXPECT_EQ(context.GetRecordingError().code, RHIErrorCode::eUnsupported);
    context.RHIDiscardRecording();
    context.RHISetLineWidth(1);
    context.RHISetDepthBias(0, 0, 0);
    EXPECT_FALSE(context.GetRecordingError().IsFailure());
}

TEST(VulkanCommandValidationIntegrationTest, TLASValidationReusesSizesAndRejectsUnretainedInstances)
{
    test::VulkanSession session;
    if (!session.rhi.QueryGPUInfo().rayQuery.IsUsable())
    {
        GTEST_SKIP() << "Ray query unsupported";
    }
    RHIAccelerationStructureCreateInfo bottomInfo;
    bottomInfo.size = 4096;
    RHIResourcePtr<RHIAccelerationStructure> bottom =
        RHIResourcePtr<RHIAccelerationStructure>::Adopt(session.rhi.CreateAccelerationStructure(bottomInfo));
    RHIResourcePtr<RHIAccelerationStructure> other =
        RHIResourcePtr<RHIAccelerationStructure>::Adopt(session.rhi.CreateAccelerationStructure(bottomInfo));
    ASSERT_TRUE(bottom);
    ASSERT_TRUE(other);
    HeapVector<RHIAccelerationStructureInstance> instances(2);
    instances[0].pStructure = bottom.Get();
    instances[1].pStructure = bottom.Get();
    RHIAccelerationStructureBuildInfo build;
    build.description.type                         = RHIAccelerationStructureType::eTopLevel;
    build.description.instances                    = instances;
    const RHIAccelerationStructureBuildSizes sizes = session.rhi.GetAccelerationStructureBuildSizes(build.description);
    RHIAccelerationStructure*                references[]{bottom.Get()};
    RHIAccelerationStructureCreateInfo       topInfo;
    topInfo.type                 = RHIAccelerationStructureType::eTopLevel;
    topInfo.size                 = sizes.storageSize;
    topInfo.referencedStructures = MakeVecView(static_cast<RHIAccelerationStructure* const*>(references), size_t(1));
    RHIResourcePtr<RHIAccelerationStructure> top =
        RHIResourcePtr<RHIAccelerationStructure>::Adopt(session.rhi.CreateAccelerationStructure(topInfo));
    ASSERT_TRUE(top);
    const uint64_t      alignment = session.rhi.QueryGPUInfo().rayQuery.scratchAlignment;
    RHIBufferCreateInfo scratchInfo;
    scratchInfo.size         = sizes.buildScratchSize + alignment;
    scratchInfo.allocateType = RHIBufferAllocateType::eGPU;
    scratchInfo.usageFlags.SetFlags(RHIBufferUsageFlagBits::eStorageBuffer, RHIBufferUsageFlagBits::eDeviceAddress);
    RHIResourcePtr<RHIBuffer> scratch = RHIResourcePtr<RHIBuffer>::Adopt(session.rhi.CreateBuffer(scratchInfo));
    ASSERT_TRUE(scratch);
    build.pDestination                     = top.Get();
    build.pScratchBuffer                   = scratch.Get();
    build.scratchOffset                    = (alignment - scratch->GetDeviceAddress() % alignment) % alignment;
    VulkanAccelerationStructure* native    = static_cast<VulkanAccelerationStructure*>(top.Get());
    CommandValidationObserver::sizes       = vkGetAccelerationStructureBuildSizesKHR;
    CommandValidationObserver::sizeQueries = 0;
    test::ScopedVulkanCall hook(vkGetAccelerationStructureBuildSizesKHR, CommandValidationObserver::Sizes);
    EXPECT_TRUE(native->ValidateBuild(build));
    EXPECT_TRUE(native->ValidateBuild(build));
    EXPECT_EQ(CommandValidationObserver::sizeQueries, 1u);
    instances[1].pStructure = other.Get();
    EXPECT_FALSE(native->ValidateBuild(build));
    EXPECT_EQ(CommandValidationObserver::sizeQueries, 1u);
    build.description.instances =
        MakeVecView(static_cast<const RHIAccelerationStructureInstance*>(instances.data()), size_t(1));
    EXPECT_TRUE(native->ValidateBuild(build));
    EXPECT_EQ(CommandValidationObserver::sizeQueries, 2u);
    instances[0].customIndex = 0x1000000u;
    EXPECT_FALSE(native->ValidateBuild(build));
    instances[0].customIndex = 0;
    ++build.scratchOffset;
    EXPECT_FALSE(native->ValidateBuild(build));
}

TEST(VulkanCommandValidationIntegrationTest, AccelerationStructureNoDuplicateAnyHitFlagAndUpdateCompatibility)
{
    test::VulkanSession session;
    if (!session.rhi.QueryGPUInfo().rayQuery.IsUsable())
    {
        GTEST_SKIP() << "Ray query unsupported";
    }
    RHIBufferCreateInfo vertexInfo;
    vertexInfo.size         = sizeof(float) * 9;
    vertexInfo.allocateType = RHIBufferAllocateType::eGPU;
    vertexInfo.usageFlags.SetFlags(RHIBufferUsageFlagBits::eVertexBuffer, RHIBufferUsageFlagBits::eDeviceAddress,
                                   RHIBufferUsageFlagBits::eAccelerationStructureInput);
    RHIResourcePtr<RHIBuffer> vertices = RHIResourcePtr<RHIBuffer>::Adopt(session.rhi.CreateBuffer(vertexInfo));
    ASSERT_TRUE(vertices);
    RHIBufferCreateInfo indexInfo;
    indexInfo.size         = sizeof(uint32_t) * 3;
    indexInfo.allocateType = RHIBufferAllocateType::eGPU;
    indexInfo.usageFlags.SetFlags(RHIBufferUsageFlagBits::eIndexBuffer, RHIBufferUsageFlagBits::eDeviceAddress,
                                  RHIBufferUsageFlagBits::eAccelerationStructureInput);
    RHIResourcePtr<RHIBuffer> indices = RHIResourcePtr<RHIBuffer>::Adopt(session.rhi.CreateBuffer(indexInfo));
    ASSERT_TRUE(indices);

    RHIAccelerationStructureGeometry geometry;
    geometry.pVertexBuffer               = vertices.Get();
    geometry.vertexCount                 = 3;
    geometry.vertexStride                = sizeof(float) * 3;
    geometry.pIndexBuffer                = indices.Get();
    geometry.indexCount                  = 3;
    geometry.opaque                      = false;
    geometry.noDuplicateAnyHitInvocation = true;

    RHIAccelerationStructureBuildInfo build;
    build.description.type                       = RHIAccelerationStructureType::eBottomLevel;
    build.description.allowUpdate                = true;
    build.description.geometries                 = MakeVecView(&geometry, size_t(1));

    CommandValidationObserver::sizes             = vkGetAccelerationStructureBuildSizesKHR;
    CommandValidationObserver::sizeQueries       = 0;
    CommandValidationObserver::lastGeometryFlags = 0;
    test::ScopedVulkanCall hook(vkGetAccelerationStructureBuildSizesKHR, CommandValidationObserver::Sizes);

    const RHIAccelerationStructureBuildSizes sizes = session.rhi.GetAccelerationStructureBuildSizes(build.description);
    ASSERT_TRUE(sizes.IsValid());
    EXPECT_EQ(CommandValidationObserver::lastGeometryFlags & VK_GEOMETRY_NO_DUPLICATE_ANY_HIT_INVOCATION_BIT_KHR,
              VK_GEOMETRY_NO_DUPLICATE_ANY_HIT_INVOCATION_BIT_KHR);
    EXPECT_EQ(CommandValidationObserver::lastGeometryFlags & VK_GEOMETRY_OPAQUE_BIT_KHR, 0u);

    RHIAccelerationStructureCreateInfo blasInfo;
    blasInfo.type = RHIAccelerationStructureType::eBottomLevel;
    blasInfo.size = sizes.storageSize;
    RHIResourcePtr<RHIAccelerationStructure> blas =
        RHIResourcePtr<RHIAccelerationStructure>::Adopt(session.rhi.CreateAccelerationStructure(blasInfo));
    ASSERT_TRUE(blas);

    const uint64_t      alignment = session.rhi.QueryGPUInfo().rayQuery.scratchAlignment;
    RHIBufferCreateInfo scratchInfo;
    scratchInfo.size         = std::max(sizes.buildScratchSize, sizes.updateScratchSize) + alignment;
    scratchInfo.allocateType = RHIBufferAllocateType::eGPU;
    scratchInfo.usageFlags.SetFlags(RHIBufferUsageFlagBits::eStorageBuffer, RHIBufferUsageFlagBits::eDeviceAddress);
    RHIResourcePtr<RHIBuffer> scratch = RHIResourcePtr<RHIBuffer>::Adopt(session.rhi.CreateBuffer(scratchInfo));
    ASSERT_TRUE(scratch);

    build.pDestination                  = blas.Get();
    build.pScratchBuffer                = scratch.Get();
    build.scratchOffset                 = (alignment - scratch->GetDeviceAddress() % alignment) % alignment;
    VulkanAccelerationStructure* native = static_cast<VulkanAccelerationStructure*>(blas.Get());
    EXPECT_TRUE(native->ValidateBuild(build));

    // Commit a matching build shape through IsUpdateCompatible, then flip noDuplicateAnyHitInvocation.
    VulkanCommandListContext context(RHICommandContextType::eGraphics, session.rhi.GetDevice());
    context.RHIBuildAccelerationStructure(build);
    EXPECT_FALSE(context.GetRecordingError().IsFailure());
    context.RHIDiscardRecording();

    build.pSource = blas.Get();
    EXPECT_TRUE(native->ValidateBuild(build));

    geometry.noDuplicateAnyHitInvocation = false;
    EXPECT_FALSE(native->ValidateBuild(build));

    // Opaque non-deduplicated geometry clears NO_DUPLICATE_ANY_HIT_INVOCATION and sets OPAQUE.
    geometry.opaque                                      = true;
    build.pSource                                        = nullptr;
    const RHIAccelerationStructureBuildSizes opaqueSizes = session.rhi.GetAccelerationStructureBuildSizes(build.description);
    ASSERT_TRUE(opaqueSizes.IsValid());
    EXPECT_EQ(CommandValidationObserver::lastGeometryFlags & VK_GEOMETRY_OPAQUE_BIT_KHR, VK_GEOMETRY_OPAQUE_BIT_KHR);
    EXPECT_EQ(CommandValidationObserver::lastGeometryFlags & VK_GEOMETRY_NO_DUPLICATE_ANY_HIT_INVOCATION_BIT_KHR, 0u);
}
