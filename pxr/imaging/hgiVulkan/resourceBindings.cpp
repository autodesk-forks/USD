//
// Copyright 2020 Pixar
//
// Licensed under the terms set forth in the LICENSE.txt file available at
// https://openusd.org/license.
//
#include "pxr/base/tf/diagnostic.h"

#include "pxr/imaging/hgiVulkan/buffer.h"
#include "pxr/imaging/hgiVulkan/capabilities.h"
#include "pxr/imaging/hgiVulkan/conversions.h"
#include "pxr/imaging/hgiVulkan/device.h"
#include "pxr/imaging/hgiVulkan/diagnostic.h"
#include "pxr/imaging/hgiVulkan/resourceBindings.h"
#include "pxr/imaging/hgiVulkan/sampler.h"
#include "pxr/imaging/hgiVulkan/texture.h"
#include "pxr/imaging/hgiVulkan/accelerationStructure.h"

#include <array>

PXR_NAMESPACE_OPEN_SCOPE

namespace {
    // Descriptors are all merged into one set.
    constexpr uint8_t _descriptorSetCnt = 1;
}

static VkDescriptorSetLayout
_CreateDescriptorSetLayout(
    HgiVulkanDevice* device,
    std::vector<VkDescriptorSetLayoutBinding> const& bindings,
    std::string const& debugName)
{
    // Create descriptor
    VkDescriptorSetLayoutCreateInfo setCreateInfo =
        {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    setCreateInfo.bindingCount = static_cast<uint32_t>(bindings.size());
    setCreateInfo.pBindings = bindings.data();
    setCreateInfo.pNext = nullptr;

    VkDescriptorSetLayout layout = nullptr;
    HGIVULKAN_VERIFY_VK_RESULT(
        vkCreateDescriptorSetLayout(
            device->GetVulkanDevice(),
            &setCreateInfo,
            HgiVulkanAllocator(),
            &layout)
    );

    // Debug label
    if (!debugName.empty()) {
        std::string debugLabel = "DescriptorSetLayout " + debugName;
        HgiVulkanSetDebugName(
            device,
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(layout)),
            VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT,
            debugLabel.c_str());
    }

    return layout;
}

HgiVulkanResourceBindings::HgiVulkanResourceBindings(
    HgiVulkanDevice* device,
    HgiResourceBindingsDesc const& desc)
    : HgiResourceBindings(desc)
    , _device(device)
    , _inflightBits(0)
    , _vkDescriptorPool(nullptr)
    , _vkDescriptorSetLayout(nullptr)
    , _vkDescriptorSet(nullptr)
{
    // Initialize the pool sizes for each descriptor type we support
    std::vector<VkDescriptorPoolSize> poolSizes;
    poolSizes.resize(HgiBindResourceTypeCount);
    for (size_t i = 0; i < HgiBindResourceTypeCount; i++) {
        poolSizes[i].type = HgiVulkanConversions::GetDescriptorType(
            static_cast<HgiBindResourceType>(i));
    }

    // OpenGL (and Metal) have separate bindings for each buffer and image type.
    // Ubo, ssbo, sampler2D, image all start at bindingIndex 0. So we expect
    // that Hgi clients may specify OpenGL style bindingIndex for each.
    // In Vulkan, bindingIndices are shared (incremented) across all resources.
    // We could split all four into a separate descriptorSet and set the
    // slot=XX in the shader. Instead we keep all resources in one
    // descriptor set and increment all Hgi binding indices here.
    // This assumes that Hgi codeGen does the same for vulkan glsl.

    // For non-bindless buffers in Storm, uniform and storage buffers share a
    // binding index counter, while textures have their own binding index
    // counter. Thus for Vulkan, we adjust the texture bind indices to start
    // after the last buffer bind index.
    // E.g. If HgiResourceBindingDesc indicates the following binding indices:
    // UBO1: 0, SSBO1: 1, SSB02: 2, TEX1: 0, TEX2: 1, here we change that to:
    // UBO1: 0, SSBO1: 1, SSB02: 2, TEX1: 3, TEX2: 4.

    uint32_t textureBindIndexStart = 0;

    // XXX We need to overspecify the stage usage here so we can match the
    // VkDescriptorSetLayout that is created with spirv-reflect for the
    // graphics and compute pipelines.
    VkShaderStageFlags const bufferShaderStageFlags =
        HgiVulkanConversions::GetShaderStages(
            HgiShaderStageVertex | HgiShaderStageTessellationControl |
            HgiShaderStageTessellationEval | HgiShaderStageGeometry |
            HgiShaderStageFragment);
    VkShaderStageFlags const textureShaderStageFlags =
        HgiVulkanConversions::GetShaderStages(
            HgiShaderStageGeometry | HgiShaderStageFragment);

    // Ray tracing pipelines do not go through spirv-reflect: HgiVulkanRayTracingPipeline builds
    // its descriptor set layout straight from the caller's
    // HgiRayTracingPipelineDescriptorSetLayoutDesc, using the caller's stage usage verbatim.
    // Overspecifying the stages below would make that layout and this one differ, and two
    // descriptor set layouts must be identically defined to be compatible.
    constexpr HgiShaderStage rayTracingStages = HgiShaderStageRayGen | HgiShaderStageAnyHit |
        HgiShaderStageClosestHit | HgiShaderStageMiss | HgiShaderStageIntersection |
        HgiShaderStageCallable;

    // Create DescriptorSetLayout to describe resource bindings.
    //
    std::vector<VkDescriptorSetLayoutBinding> bindings;

    uint32_t bufferBindIndexStart = 0;
    for (HgiAccelerationStructureBindDesc const& a : desc.accelerationStructures) {
        VkDescriptorSetLayoutBinding d = {};
        d.binding = a.bindingIndex;
        d.descriptorType =
            HgiVulkanConversions::GetDescriptorType(a.resourceType);
        poolSizes[a.resourceType].descriptorCount++;
        d.descriptorCount = (uint32_t)a.accelerationStructures.size();
        d.stageFlags = HgiVulkanConversions::GetShaderStages(a.stageUsage);
        d.pImmutableSamplers = nullptr;
        bindings.push_back(std::move(d));

        bufferBindIndexStart =
            std::max(bufferBindIndexStart, a.bindingIndex + 1);
    }

    // Buffers
    for (HgiBufferBindDesc const& b : desc.buffers) {
        VkDescriptorSetLayoutBinding d = {};
        d.binding = bufferBindIndexStart + b.bindingIndex;
        d.descriptorType =
            HgiVulkanConversions::GetDescriptorType(b.resourceType);
        poolSizes[b.resourceType].descriptorCount++;
        d.descriptorCount = static_cast<uint32_t>(b.buffers.size());
        d.stageFlags = (b.stageUsage == HgiShaderStageCompute ||
                        (b.stageUsage & rayTracingStages)) ?
            HgiVulkanConversions::GetShaderStages(b.stageUsage) :
            bufferShaderStageFlags;
        d.pImmutableSamplers = nullptr;
        bindings.push_back(std::move(d));

        textureBindIndexStart =
            std::max(textureBindIndexStart, bufferBindIndexStart + b.bindingIndex + 1);
    }

    // Textures
    for (HgiTextureBindDesc const& t : desc.textures) {
        // Descriptor count made of textures and samplers.
        size_t descriptorCount = std::max(t.textures.size(), t.samplers.size());
        VkDescriptorSetLayoutBinding d = {};
        d.binding = textureBindIndexStart + t.bindingIndex;
        d.descriptorType =
            HgiVulkanConversions::GetDescriptorType(t.resourceType);
        poolSizes[t.resourceType].descriptorCount++;
        d.descriptorCount = static_cast<uint32_t>(descriptorCount);
        d.stageFlags = (t.stageUsage == HgiShaderStageCompute ||
                        (t.stageUsage & rayTracingStages)) ?
            HgiVulkanConversions::GetShaderStages(t.stageUsage) :
            textureShaderStageFlags;
        d.pImmutableSamplers = nullptr;
        bindings.push_back(std::move(d));
    }

    //
    // Create the descriptor pool.
    //
    // XXX For now each resource bindings gets its own pool to allocate its
    // descriptor sets from to simplify multi-threading support.

    // Vulkan validation will complain if any descriptorCount is 0.
    // Instead of removing them we set a minimum of 1. An empty poolSize
    // will not let us create the pool, which prevents us from creating
    // the descriptorSets.
    for (VkDescriptorPoolSize& pool : poolSizes) {
        pool.descriptorCount = std::max(pool.descriptorCount, 1u);
    }

    // Create descriptor set layout
    _vkDescriptorSetLayout =
        _CreateDescriptorSetLayout(_device, bindings, _descriptor.debugName);

    VkDescriptorPoolCreateInfo poolInfo = {};
    poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    poolInfo.maxSets = _descriptorSetCnt;
    poolInfo.poolSizeCount = static_cast<uint32_t>(poolSizes.size());
    poolInfo.pPoolSizes = poolSizes.data();

    HGIVULKAN_VERIFY_VK_RESULT(
        vkCreateDescriptorPool(
            _device->GetVulkanDevice(),
            &poolInfo,
            HgiVulkanAllocator(),
            &_vkDescriptorPool)
    );

    // Debug label
    if (!_descriptor.debugName.empty()) {
        std::string debugLabel = "Descriptor Pool " + _descriptor.debugName;
        HgiVulkanSetDebugName(
            device,
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(_vkDescriptorPool)),
            VK_OBJECT_TYPE_DESCRIPTOR_POOL,
            debugLabel.c_str());
    }

    //
    // Create Descriptor Set
    //
    VkDescriptorSetAllocateInfo allocateInfo =
        {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};

    allocateInfo.descriptorPool = _vkDescriptorPool;
    allocateInfo.descriptorSetCount = _descriptorSetCnt;
    allocateInfo.pSetLayouts = &_vkDescriptorSetLayout;

    HGIVULKAN_VERIFY_VK_RESULT(
        vkAllocateDescriptorSets(
            _device->GetVulkanDevice(),
            &allocateInfo,
            &_vkDescriptorSet)
    );

    // Debug label
    if (!_descriptor.debugName.empty()) {
        std::string dbgLbl = "Descriptor Set Buffers " + _descriptor.debugName;
        HgiVulkanSetDebugName(
            _device,
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(_vkDescriptorSet)),
            VK_OBJECT_TYPE_DESCRIPTOR_SET,
            dbgLbl.c_str());
    }

    //
    // Setup limits for each resource type
    //
    VkPhysicalDeviceProperties const& devProps =
        _device->GetDeviceCapabilities().vkDeviceProperties2.properties;
    VkPhysicalDeviceLimits const& limits = devProps.limits;

    std::array<uint32_t, HgiBindResourceTypeCount> bindLimits{};
    bindLimits[HgiBindResourceTypeSampler] = limits.maxPerStageDescriptorSamplers;
    bindLimits[HgiBindResourceTypeSampledImage] = limits.maxPerStageDescriptorSampledImages;
    bindLimits[HgiBindResourceTypeCombinedSamplerImage] = limits.maxPerStageDescriptorSampledImages;
    bindLimits[HgiBindResourceTypeStorageImage] = limits.maxPerStageDescriptorStorageImages;
    bindLimits[HgiBindResourceTypeUniformBuffer] = limits.maxPerStageDescriptorUniformBuffers;
    bindLimits[HgiBindResourceTypeStorageBuffer] = limits.maxPerStageDescriptorStorageBuffers;
    bindLimits[HgiBindResourceTypeTessFactors] = 0; // unsupported
    bindLimits[HgiBindResourceTypeAccelerationStructure] = 1024;
    static_assert(HgiBindResourceTypeCount == 8);

    std::vector<VkWriteDescriptorSet> writeSets;

    //
    // Acceleration Structures
    //

    std::vector<VkWriteDescriptorSetAccelerationStructureKHR> accelerationStructureInfos;
    std::vector < std::vector<VkAccelerationStructureKHR> > accelerationStructureIds;
    accelerationStructureInfos.resize(desc.accelerationStructures.size());
    accelerationStructureIds.resize(desc.accelerationStructures.size());

    size_t asIdx = 0;
    for (HgiAccelerationStructureBindDesc const& asDesc : desc.accelerationStructures) {
        uint32_t& limit = bindLimits[asDesc.resourceType];
        if (!TF_VERIFY(limit > 0, "Maximum size array-of-acceleration structures exceeded")) {
            break;
        }
        limit -= 1;

        // Each buffer can be an array of buffers (usually one)
        for (size_t i = 0; i < asDesc.accelerationStructures.size(); i++) {
            HgiAccelerationStructureHandle const& asHandle = asDesc.accelerationStructures[i];
            HgiVulkanAccelerationStructure* as =
                static_cast<HgiVulkanAccelerationStructure*>(asHandle.Get());
            if (!TF_VERIFY(as)) continue;

            accelerationStructureIds[asIdx].push_back((VkAccelerationStructureKHR)as->GetRawResource());
        }

        VkWriteDescriptorSetAccelerationStructureKHR asInfo{};
        asInfo.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR;
        asInfo.accelerationStructureCount = accelerationStructureIds[asIdx].size();
        asInfo.pAccelerationStructures = accelerationStructureIds[asIdx].data();
        accelerationStructureInfos[asIdx] = asInfo;
        asIdx++;

    }

    size_t asInfoOffset = 0;
    asIdx = 0;
    for (HgiAccelerationStructureBindDesc const& asDesc : desc.accelerationStructures) {
        VkWriteDescriptorSet writeSet = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
        writeSet.dstBinding = asDesc.bindingIndex;
        writeSet.pNext = &accelerationStructureInfos[asIdx];
        writeSet.dstArrayElement = 0;
        writeSet.descriptorCount = (uint32_t)asDesc.accelerationStructures.size(); // 0 ok
        writeSet.dstSet = _vkDescriptorSet;
        writeSet.pBufferInfo = nullptr;
        writeSet.pImageInfo = nullptr;
        writeSet.pTexelBufferView = nullptr;
        writeSet.descriptorType =
            HgiVulkanConversions::GetDescriptorType(asDesc.resourceType);
        writeSets.push_back(std::move(writeSet));
        asInfoOffset += asDesc.accelerationStructures.size();
        asIdx++;
    }


    //
    // Buffers
    //

    std::vector<VkDescriptorBufferInfo> bufferInfos;
    bufferInfos.reserve(desc.buffers.size());

    for (HgiBufferBindDesc const& bufDesc : desc.buffers) {
        uint32_t & limit = bindLimits[bufDesc.resourceType];
        if (!TF_VERIFY(limit>0, "Maximum size array-of-buffers exceeded")) {
            break;
        }
        limit -= 1;

        TF_VERIFY(bufDesc.buffers.size() == bufDesc.offsets.size());

        // Each buffer can be an array of buffers (usually one)
        for (size_t i=0; i<bufDesc.buffers.size(); i++) {
            HgiBufferHandle const& bufHandle = bufDesc.buffers[i];
            HgiVulkanBuffer* buf =
                dynamic_cast<HgiVulkanBuffer*>(bufHandle.Get());
            if (!TF_VERIFY(buf)) continue;
            VkDescriptorBufferInfo bufferInfo;
            bufferInfo.buffer = buf->GetVulkanBuffer();
            bufferInfo.offset = bufDesc.offsets[i];
            // A uniform buffer's range is limited (maxUniformBufferRange, often
            // 64 KB), so binding the rest of a larger buffer past the offset is
            // invalid even when the shader reads only the requested size.
            const uint32_t size =
                i < bufDesc.sizes.size() ? bufDesc.sizes[i] : 0;
            bufferInfo.range = size > 0 ? VkDeviceSize(size) : VK_WHOLE_SIZE;
            bufferInfos.push_back(std::move(bufferInfo));
        }
    }

    size_t bufInfoOffset = 0;
    for (HgiBufferBindDesc const& bufDesc : desc.buffers) {
        VkWriteDescriptorSet writeSet= {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        // Must match the layout built above, which offsets buffers past the acceleration
        // structures.
        writeSet.dstBinding = bufferBindIndexStart + bufDesc.bindingIndex;
        writeSet.dstArrayElement = 0;
        writeSet.descriptorCount = static_cast<uint32_t>(bufDesc.buffers.size()); // 0 ok
        writeSet.dstSet = _vkDescriptorSet;
        writeSet.pBufferInfo = bufferInfos.data() + bufInfoOffset;
        writeSet.pImageInfo = nullptr;
        writeSet.pTexelBufferView = nullptr;
        writeSet.descriptorType =
            HgiVulkanConversions::GetDescriptorType(bufDesc.resourceType);
        writeSets.push_back(std::move(writeSet));
        bufInfoOffset += bufDesc.buffers.size();
    }

    //
    // Textures
    //

    std::vector<VkDescriptorImageInfo> imageInfos;
    imageInfos.reserve(desc.textures.size());

    for (HgiTextureBindDesc const& texDesc : desc.textures) {
        uint32_t & limit = bindLimits[texDesc.resourceType];
        if (!TF_VERIFY(limit>0, "Maximum array-of-texture/samplers exceeded")) {
            break;
        }
        limit -= 1;

        // Each texture can be an array of textures and samplers.
        size_t descriptorCount = std::max(texDesc.textures.size(), texDesc.samplers.size());
        for (size_t i=0; i< descriptorCount; i++) {

            HgiVulkanTexture* tex = nullptr;
            if (i < texDesc.textures.size()) {
                const HgiTextureHandle& texHandle = texDesc.textures[i];
                tex = static_cast<HgiVulkanTexture*>(texHandle.Get());
                if (!TF_VERIFY(tex)) continue;
            }

            // Not having a sampler is ok only for StorageImage.
            HgiVulkanSampler* smp = nullptr;
            if (i < texDesc.samplers.size()) {
                HgiSamplerHandle const& smpHandle = texDesc.samplers[i];
                smp = dynamic_cast<HgiVulkanSampler*>(smpHandle.Get());
                if (smpHandle) {
                    TF_VERIFY(smp);
                }
            }

            VkDescriptorImageInfo imageInfo;
            imageInfo.sampler = smp ? smp->GetVulkanSampler() : nullptr;
            imageInfo.imageLayout = tex ? tex->GetImageLayout() : VK_IMAGE_LAYOUT_UNDEFINED;
            imageInfo.imageView = tex ? tex->GetImageView() : VK_NULL_HANDLE;
            imageInfos.push_back(std::move(imageInfo));
        }
    }

    size_t texInfoOffset = 0;
    for (HgiTextureBindDesc const& texDesc : desc.textures) {
        size_t descriptorCount = std::max(texDesc.textures.size(), texDesc.samplers.size());

        // For dstBinding we must provided an index in descriptor set.
        // Must be one of the bindings specified in VkDescriptorSetLayoutBinding
        VkWriteDescriptorSet writeSet= {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        writeSet.dstBinding = textureBindIndexStart + texDesc.bindingIndex;
        writeSet.dstArrayElement = 0;
        writeSet.descriptorCount = static_cast<uint32_t>(descriptorCount);
        writeSet.dstSet = _vkDescriptorSet;
        writeSet.pBufferInfo = nullptr;
        writeSet.pImageInfo = imageInfos.data() + texInfoOffset;
        writeSet.pTexelBufferView = nullptr;
        writeSet.descriptorType =
            HgiVulkanConversions::GetDescriptorType(texDesc.resourceType);
        writeSets.push_back(std::move(writeSet));
        texInfoOffset += descriptorCount;
    }

    // Note: this update is immediate. It is not recorded via a command.
    // This means we should only do this if the descriptorSet is not currently
    // in use on GPU. With 'descriptor indexing' extension this has relaxed a
    // little and we are allowed to use vkUpdateDescriptorSets before
    // vkBeginCommandBuffer and after vkEndCommandBuffer, just not during the
    // command buffer recording.
    vkUpdateDescriptorSets(
        _device->GetVulkanDevice(),
        static_cast<uint32_t>(writeSets.size()),
        writeSets.data(),
        0,        // copy count
        nullptr); // copy_desc
}

HgiVulkanResourceBindings::~HgiVulkanResourceBindings()
{
    vkDestroyDescriptorSetLayout(
        _device->GetVulkanDevice(),
        _vkDescriptorSetLayout,
        HgiVulkanAllocator());

    // Since we have one pool for this resourceBindings we can reset the pool
    // instead of freeing the descriptorSets (vkFreeDescriptorSets).
    vkDestroyDescriptorPool(
        _device->GetVulkanDevice(),
        _vkDescriptorPool,
        HgiVulkanAllocator());
}

void
HgiVulkanResourceBindings::BindResources(
    VkCommandBuffer cb,
    VkPipelineBindPoint bindPoint,
    VkPipelineLayout layout)
{
    // When binding new resources for the currently bound pipeline it may
    // 'disturb' previously bound resources (for a previous pipeline) that
    // are no longer compatible with the layout for the new pipeline.
    // This essentially unbinds the old resources.

    vkCmdBindDescriptorSets(
        cb,
        bindPoint,
        layout,
        0, // firstSet/slot - Hgi does not provide slot index, assume 0.
        _descriptorSetCnt,
        &_vkDescriptorSet,
        0, // dynamicOffset
        nullptr);
}

HgiVulkanDevice*
HgiVulkanResourceBindings::GetDevice() const
{
    return _device;
}

uint64_t &
HgiVulkanResourceBindings::GetInflightBits()
{
    return _inflightBits;
}

PXR_NAMESPACE_CLOSE_SCOPE