//
// Copyright 2020 Pixar
//
// Licensed under the terms set forth in the LICENSE.txt file available at
// https://openusd.org/license.
//
#ifndef PXR_IMAGING_HGI_METAL_HGIMETAL_H
#define PXR_IMAGING_HGI_METAL_HGIMETAL_H

#include "pxr/pxr.h"
#include "pxr/imaging/hgiMetal/api.h"
#include "pxr/imaging/hgiMetal/capabilities.h"
#include "pxr/imaging/hgiMetal/accelerationStructureCmds.h"
#include "pxr/imaging/hgiMetal/rayTracingPipeline.h"
#include "pxr/imaging/hgiMetal/rayTracingCmds.h"
#include "pxr/imaging/hgiMetal/indirectCommandEncoder.h"
#include "pxr/imaging/hgi/hgi.h"
#include "pxr/imaging/hgi/tokens.h"

#import <Metal/Metal.h>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <stack>
#include <vector>

PXR_NAMESPACE_OPEN_SCOPE


enum {
    APIVersion_Metal1_0 = 0,
    APIVersion_Metal2_0,
    APIVersion_Metal3_0
};

/// \class HgiMetal
///
/// Metal implementation of the Hydra Graphics Interface.
///
class HgiMetal final : public Hgi
{
public:
    enum CommitCommandBufferWaitType {
        CommitCommandBuffer_NoWait = 0,
        CommitCommandBuffer_WaitUntilScheduled,
        CommitCommandBuffer_WaitUntilCompleted
    };
    
    HGIMETAL_API
    HgiMetal(id<MTLDevice> device = nil);

    HGIMETAL_API
    ~HgiMetal() override;

    HGIMETAL_API
    bool IsBackendSupported() const override;

    HGIMETAL_API
    HgiGraphicsCmdsUniquePtr CreateGraphicsCmds(
        HgiGraphicsCmdsDesc const& desc) override;
    
    HGIMETAL_API
    HgiComputeCmdsUniquePtr CreateComputeCmds(
        HgiComputeCmdsDesc const& desc) override;

    HGIMETAL_API
    HgiBlitCmdsUniquePtr CreateBlitCmds() override;

    HGIMETAL_API
    HgiAccelerationStructureCmdsUniquePtr CreateAccelerationStructureCmds() override;

    HGIMETAL_API
    HgiRayTracingCmdsUniquePtr CreateRayTracingCmds() override;

    HGIMETAL_API
    void DestroyTexture(HgiTextureHandle* texHandle) override;

    HGIMETAL_API
    void DestroyTextureView(HgiTextureViewHandle* viewHandle) override;

    HGIMETAL_API
    HgiSamplerHandle CreateSampler(HgiSamplerDesc const & desc) override;

    HGIMETAL_API
    void DestroySampler(HgiSamplerHandle* smpHandle) override;

    HGIMETAL_API
    void DestroyBuffer(HgiBufferHandle* texHandle) override;

    HGIMETAL_API
    HgiShaderFunctionHandle CreateShaderFunction(
        HgiShaderFunctionDesc const& desc) override;

    HGIMETAL_API
    void DestroyShaderFunction(
        HgiShaderFunctionHandle* shaderFunctionHandle) override;

    HGIMETAL_API
    HgiShaderProgramHandle CreateShaderProgram(
        HgiShaderProgramDesc const& desc) override;

    HGIMETAL_API
    void DestroyShaderProgram(
        HgiShaderProgramHandle* shaderProgramHandle) override;

    HGIMETAL_API
    void DestroyResourceBindings(HgiResourceBindingsHandle* resHandle) override;

    HGIMETAL_API
    HgiGraphicsPipelineHandle CreateGraphicsPipeline(
        HgiGraphicsPipelineDesc const& pipeDesc) override;

    HGIMETAL_API
    void DestroyGraphicsPipeline(
        HgiGraphicsPipelineHandle* pipeHandle) override;

    HGIMETAL_API
    HgiComputePipelineHandle CreateComputePipeline(
        HgiComputePipelineDesc const& pipeDesc) override;

    HGIMETAL_API
    void DestroyComputePipeline(HgiComputePipelineHandle* pipeHandle) override;

    HGIMETAL_API
    HgiRayTracingPipelineHandle CreateRayTracingPipeline(
            HgiRayTracingPipelineDesc const& pipeDesc) override;

    HGIMETAL_API
    void DestroyRayTracingPipeline(HgiRayTracingPipelineHandle* pipeHandle) override;

    HGIMETAL_API
    TfToken const& GetAPIName() const override;

    HGIMETAL_API
    HgiMetalCapabilities const* GetCapabilities() const override;

    HGIMETAL_API
    HgiMetalIndirectCommandEncoder* GetIndirectCommandEncoder() const override;

    HGIMETAL_API
    void StartFrame() override;

    HGIMETAL_API
    void EndFrame() override;

    HGIMETAL_API
    void SetSerializeCommandBuffers(bool serialize) override;

    HGIMETAL_API
    void WaitForIdle() override;

    HGIMETAL_API
    void CommitTracked(id<MTLCommandBuffer> commandBuffer);

    HGIMETAL_API
    double GetAccumulatedGpuTimeMs() override;

    HGIMETAL_API
    void GarbageCollect() override;

    HGIMETAL_API
        HgiAccelerationStructureHandle CreateAccelerationStructure(HgiAccelerationStructureDesc const& desc) override;

    HGIMETAL_API
        void DestroyAccelerationStructure(HgiAccelerationStructureHandle* accelStructHandle)  override;

    HGIMETAL_API
        virtual HgiAccelerationStructureGeometryHandle CreateAccelerationStructureGeometry(HgiAccelerationStructureTriangleGeometryDesc const& desc)  override;

    HGIMETAL_API
        virtual HgiAccelerationStructureGeometryHandle CreateAccelerationStructureGeometry(HgiAccelerationStructureInstanceGeometryDesc const& desc)  override;

    HGIMETAL_API
        virtual void DestroyAccelerationStructureGeometry(HgiAccelerationStructureGeometryHandle* accelStructHandle) override;

    //
    // HgiMetal specific
    //

    /// Returns the primary Metal device.
    HGIMETAL_API
    id<MTLDevice> GetPrimaryDevice() const;

    HGIMETAL_API
    id<MTLCommandQueue> GetQueue() const;

    // Metal Command buffers are heavy weight, while encoders are lightweight.
    // But we cannot have more than one active encoder at a time per cmd buf.
    // (Ideally we would have created on encoder for each HgiCmds)
    // So for the sake of efficiency, we try to create only one cmd buf and
    // only use the secondary command buffer when the client code requires it.
    // For example, the client code may record in a HgiBlitCmds and a
    // HgiComputeCmds at the same time. It is the responsibility of the
    // command buffer implementation to call SetHasWork() if there is
    // work to be submitted from the primary command buffer.
    HGIMETAL_API
    id<MTLCommandBuffer> GetPrimaryCommandBuffer(HgiCmds *requester = nullptr,
                                                 bool flush = true);

    HGIMETAL_API
    id<MTLCommandBuffer> GetSecondaryCommandBuffer();

    HGIMETAL_API
    void SetHasWork();

    HGIMETAL_API
    int GetAPIVersion() const;
    
    HGIMETAL_API
    void CommitPrimaryCommandBuffer(
        CommitCommandBufferWaitType waitType = CommitCommandBuffer_NoWait,
        bool forceNewBuffer = false);

    HGIMETAL_API
    void CommitSecondaryCommandBuffer(
        id<MTLCommandBuffer> commandBuffer,
        CommitCommandBufferWaitType waitType);

    HGIMETAL_API
    void ReleaseSecondaryCommandBuffer(id<MTLCommandBuffer> commandBuffer);
    
    HGIMETAL_API
    id<MTLArgumentEncoder> GetBufferArgumentEncoder() const;
    HGIMETAL_API
    id<MTLArgumentEncoder> GetSamplerArgumentEncoder() const;
    HGIMETAL_API
    id<MTLArgumentEncoder> GetTextureArgumentEncoder() const;
    HGIMETAL_API
    id<MTLBuffer> GetArgBuffer();

protected:
    HGIMETAL_API
    HgiTextureHandle _CreateTexture(HgiTextureDesc const & desc) override;

    HGIMETAL_API
    HgiTextureViewHandle _CreateTextureView(
        HgiTextureViewDesc const& desc) override;

    HGIMETAL_API
    HgiBufferHandle _CreateBuffer(HgiBufferDesc const & desc) override;

    HGIMETAL_API
    HgiResourceBindingsHandle _CreateResourceBindings(
        HgiResourceBindingsDesc const& desc) override;

    HGIMETAL_API
    bool _SubmitCmds(HgiCmds* cmds, HgiSubmitWaitType wait) override;

private:
    HgiMetal & operator=(const HgiMetal&) = delete;
    HgiMetal(const HgiMetal&) = delete;

    // Invalidates the resource handle and destroys the object.
    // Metal's internal garbage collection will handle the rest.
    template<class T>
    void _TrashObject(HgiHandle<T>* handle) {
        delete handle->Get();
        *handle = HgiHandle<T>();
    }

    // Like _TrashObject, but commands in the current command buffer, or in any
    // previously committed command buffer that is still executing, may
    // reference the object. Delete it only once all of that work has
    // completed.
    template<class T>
    void _TrashObjectAfterWork(HgiHandle<T>* handle) {
        T* object = handle->Get();
        *handle = HgiHandle<T>();
        if (object) {
            _DeleteWhenIdle([object]() { delete object; });
        }
    }

    // Runs deleter immediately if no command buffer is in flight and none has
    // pending work, otherwise once the relevant command buffers have completed.
    void _DeleteWhenIdle(std::function<void()> deleter);

    id<MTLDevice> _device;
    id<MTLCommandQueue> _commandQueue;
    id<MTLCommandBuffer> _commandBuffer;
    id<MTLCaptureScope> _captureScopeFullFrame;
    id<MTLArgumentEncoder> _argEncoderBuffer;
    id<MTLArgumentEncoder> _argEncoderSampler;
    id<MTLArgumentEncoder> _argEncoderTexture;

    using _FreeArgStack = std::stack<id<MTLBuffer>>;
    using _ActiveArgBuffers = std::vector<id<MTLBuffer>>;
    _FreeArgStack _freeArgBuffers;
    _ActiveArgBuffers _activeArgBuffers;
    std::mutex _freeArgMutex;

    HgiCmds* _currentCmds;

    std::unique_ptr<HgiMetalCapabilities> _capabilities;
    std::unique_ptr<HgiMetalIndirectCommandEncoder> _indirectCommandEncoder;

    int _frameDepth;
    bool _workToFlush;

    bool _serializeCommandBuffers;
    id<MTLEvent> _commandBufferOrderingEvent;
    uint64_t _commandBufferOrderingValue;

    // Accumulated GPU time in nanoseconds. Only a monotonic counter, so
    // relaxed ordering is sufficient for every access.
    std::atomic<uint64_t> _accumulatedGpuTimeNs;

    // Guards _inFlightCommandBuffers and _deferredDeletes. The mutex (rather
    // than a bare atomic) is needed so that WaitForIdle cannot miss the
    // notification that the last command buffer completed.
    struct _DeferredDelete {
        std::function<void()> deleter;
        // True once a command buffer that may reference the object has been
        // committed (and so is counted in _inFlightCommandBuffers).
        bool committed;
    };
    std::mutex _inFlightMutex;
    std::condition_variable _inFlightCv;
    size_t _inFlightCommandBuffers;
    std::vector<_DeferredDelete> _deferredDeletes;

    struct AutoReleasePool;
    std::unique_ptr<AutoReleasePool> _pool;
};

PXR_NAMESPACE_CLOSE_SCOPE

#endif
