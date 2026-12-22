//
// Copyright 2020 Pixar
//
// Licensed under the terms set forth in the LICENSE.txt file available at
// https://openusd.org/license.
//
#include "pxr/imaging/hgiMetal/buffer.h"
#include "pxr/imaging/hgiMetal/computeCmds.h"
#include "pxr/imaging/hgiMetal/computePipeline.h"
#include "pxr/imaging/hgiMetal/conversions.h"
#include "pxr/imaging/hgiMetal/diagnostic.h"
#include "pxr/imaging/hgiMetal/hgi.h"
#include "pxr/imaging/hgiMetal/rayTracingPipeline.h"
#include "pxr/imaging/hgiMetal/resourceBindings.h"
#include "pxr/imaging/hgiMetal/texture.h"

#include "pxr/base/arch/defines.h"
#include "pxr/base/tf/diagnostic.h"

#include <algorithm>

PXR_NAMESPACE_OPEN_SCOPE

namespace {

// Byte offset into the argument buffer of the 32-bit sample array index
// written by TraceRays. Ray tracing shaders reading the index must match.
constexpr NSUInteger kSampleArrayIndexByteOffset = 12 * sizeof(uint64_t);

}

HgiMetalComputeCmds::HgiMetalComputeCmds(
    HgiMetal* hgi,
    HgiComputeCmdsDesc const& desc)
    : HgiComputeCmds()
    , _hgi(hgi)
    , _pipelineState(nullptr)
    , _commandBuffer(nil)
    , _argumentBuffer(nil)
    , _encoder(nil)
    , _secondaryCommandBuffer(false)
    , _dispatchMethod(desc.dispatchMethod)
{
    _CreateEncoder();
}

HgiMetalComputeCmds::~HgiMetalComputeCmds()
{
    TF_VERIFY(_encoder == nil, "Encoder created, but never commited.");
}

void
HgiMetalComputeCmds::_CreateEncoder()
{
    if (!_encoder) {
        _commandBuffer = _hgi->GetPrimaryCommandBuffer(this, false);
        if (_commandBuffer == nil) {
            _commandBuffer = _hgi->GetSecondaryCommandBuffer();
            _secondaryCommandBuffer = true;
        }
        MTLDispatchType dispatchType =
            (_dispatchMethod == HgiComputeDispatchConcurrent)
                ? MTLDispatchTypeConcurrent
                : MTLDispatchTypeSerial;
        _encoder = [_commandBuffer
                        computeCommandEncoderWithDispatchType:dispatchType];
    }
}

void
HgiMetalComputeCmds::_CreateArgumentBuffer()
{
    if (!_argumentBuffer) {
        _argumentBuffer = _hgi->GetArgBuffer();
    }
}

void
HgiMetalComputeCmds::BindPipeline(HgiComputePipelineHandle pipeline)
{
    _CreateEncoder();
    _pipelineState = static_cast<HgiMetalComputePipeline*>(pipeline.Get());
    _pipelineState->BindPipeline(_encoder);
}

void
HgiMetalComputeCmds::BindResources(HgiResourceBindingsHandle r)
{
    if (HgiMetalResourceBindings* rb=
        static_cast<HgiMetalResourceBindings*>(r.Get()))
    {
        _CreateEncoder();
        _CreateArgumentBuffer();

        rb->BindResources(_hgi, _encoder, _argumentBuffer);
    }
}

void
HgiMetalComputeCmds::SetConstantValues(
    HgiComputePipelineHandle pipeline,
    uint32_t bindIndex,
    uint32_t byteSize,
    const void* data)
{
    _CreateEncoder();
    _CreateArgumentBuffer();

    HgiMetalResourceBindings::SetConstantValues(
        _argumentBuffer, HgiShaderStageCompute, bindIndex, byteSize, data);
}

void
HgiMetalComputeCmds::Dispatch(int dimX, int dimY)
{
    if (dimX == 0 || dimY == 0) {
        return;
    }

    uint32_t maxTotalThreads =
        [_pipelineState->GetMetalPipelineState() maxTotalThreadsPerThreadgroup];
    uint32_t exeWidth =
        [_pipelineState->GetMetalPipelineState() threadExecutionWidth];

    uint32_t thread_width, thread_height;
    thread_width = MIN(maxTotalThreads, exeWidth);
    if (dimY == 1) {
        thread_height = 1;
    }
    else {
        thread_width = exeWidth;
        thread_height = maxTotalThreads / thread_width;
    }

#if defined(ARCH_OS_OSX)
    if (_argumentBuffer.storageMode != MTLStorageModeShared &&
        [_argumentBuffer respondsToSelector:@selector(didModifyRange:)]) {
        NSRange range = NSMakeRange(0, _argumentBuffer.length);

        ARCH_PRAGMA_PUSH
        ARCH_PRAGMA_INSTANCE_METHOD_NOT_FOUND
        [_argumentBuffer didModifyRange:range];
        ARCH_PRAGMA_POP
    }
#endif

    [_encoder dispatchThreads:MTLSizeMake(dimX, dimY, 1)
        threadsPerThreadgroup:MTLSizeMake(MIN(thread_width, dimX),
                                          MIN(thread_height, dimY), 1)];

    if (!_secondaryCommandBuffer) {
        _hgi->SetHasWork();
    }

    _argumentBuffer = nil;
}

void
HgiMetalComputeCmds::DispatchIndirect(
    HgiBufferHandle const& dispatchArgs,
    uint32_t byteOffset,
    uint32_t threadsPerGroupX,
    uint32_t threadsPerGroupY)
{
    HgiMetalBuffer* argsBuffer =
        dynamic_cast<HgiMetalBuffer*>(dispatchArgs.Get());
    if (!argsBuffer || threadsPerGroupX == 0 || threadsPerGroupY == 0) {
        return;
    }
    if (!TF_VERIFY(_pipelineState)) {
        return;
    }

    _CreateEncoder();

    uint32_t maxTotalThreads =
        [_pipelineState->GetMetalPipelineState() maxTotalThreadsPerThreadgroup];
    while (threadsPerGroupX * threadsPerGroupY > maxTotalThreads &&
           threadsPerGroupY > 1) {
        threadsPerGroupY /= 2;
    }
    if (threadsPerGroupX * threadsPerGroupY > maxTotalThreads) {
        threadsPerGroupX = maxTotalThreads;
        threadsPerGroupY = 1;
    }

    HgiMetalResourceBindings::FlushArgumentBuffer(_argumentBuffer);

    [_encoder dispatchThreadgroupsWithIndirectBuffer:argsBuffer->GetBufferId()
                               indirectBufferOffset:byteOffset
                              threadsPerThreadgroup:MTLSizeMake(
                                                        threadsPerGroupX,
                                                        threadsPerGroupY, 1)];

    if (!_secondaryCommandBuffer) {
        _hgi->SetHasWork();
    }

    _argumentBuffer = nil;
}

void
HgiMetalComputeCmds::PushDebugGroup(
        const char* label,
        const GfVec4f& color)
{
    _CreateEncoder();
    HGIMETAL_DEBUG_PUSH_GROUP(_encoder, label)
}

void
HgiMetalComputeCmds::PopDebugGroup()
{
    if (_encoder) {
        HGIMETAL_DEBUG_POP_GROUP(_encoder)
    }
}

void
HgiMetalComputeCmds::InsertDebugMarker(
        const char* label,
        const GfVec4f& color)
{
    if (!HgiMetalDebugEnabled()) {
        return;
    }

    if (_encoder) {
        HGIMETAL_DEBUG_INSERT_DEBUG_MARKER(_encoder, label)
    }
}

void
HgiMetalComputeCmds::InsertMemoryBarrier(HgiMemoryBarrier barrier)
{
    if (TF_VERIFY(barrier == HgiMemoryBarrierAll)) {
        _CreateEncoder();
        MTLBarrierScope scope = MTLBarrierScopeBuffers|
                                MTLBarrierScopeTextures;
        [_encoder memoryBarrierWithScope:scope];
    }
}

HgiComputeDispatch
HgiMetalComputeCmds::GetDispatchMethod() const
{
    return _dispatchMethod;
}

bool
HgiMetalComputeCmds::_Submit(Hgi* hgi, HgiSubmitWaitType wait)
{
    if (_encoder) {
        [_encoder endEncoding];
        _encoder = nil;

        HgiMetal::CommitCommandBufferWaitType waitType;
        switch(wait) {
            case HgiSubmitWaitTypeNoWait:
                waitType = HgiMetal::CommitCommandBuffer_NoWait;
                break;
            case HgiSubmitWaitTypeWaitUntilCompleted:
                waitType = HgiMetal::CommitCommandBuffer_WaitUntilCompleted;
                break;
        }

        if (_secondaryCommandBuffer) {
            _hgi->CommitSecondaryCommandBuffer(_commandBuffer, waitType);
        }
        else {
            _hgi->CommitPrimaryCommandBuffer(waitType);
        }
    }
    
    if (_secondaryCommandBuffer) {
        _hgi->ReleaseSecondaryCommandBuffer(_commandBuffer);
    }
    _commandBuffer = nil;
    _argumentBuffer = nil;

    return true;
}

HGIMETAL_API
id<MTLComputeCommandEncoder> HgiMetalComputeCmds::GetEncoder()
{
    _CreateEncoder();
    return _encoder;
}

void
HgiMetalComputeCmds::TraceRays(
    HgiRayTracingPipelineHandle rtPipeline,
    HgiResourceBindingsHandle   resources,
    uint32_t dimX, uint32_t dimY, uint32_t dimZ,
    uint32_t sampleArrayIndex)
{
    if (dimX == 0 || dimY == 0 || dimZ == 0) {
        return;
    }

    _CreateEncoder();

    HgiMetalRayTracingPipeline* pso =
        dynamic_cast<HgiMetalRayTracingPipeline*>(rtPipeline.Get());
    if (!TF_VERIFY(pso)) {
        return;
    }
    pso->BindPipeline(_encoder);

    if (HgiMetalResourceBindings* rb =
            dynamic_cast<HgiMetalResourceBindings*>(resources.Get()))
    {
        _CreateArgumentBuffer();
        rb->BindResources(_hgi, _encoder, _argumentBuffer);
    }

    if (_argumentBuffer &&
        _argumentBuffer.length >= kSampleArrayIndexByteOffset + sizeof(uint32_t)) {
        uint8_t* dst = static_cast<uint8_t*>(_argumentBuffer.contents) +
            kSampleArrayIndexByteOffset;
        const uint8_t* src =
            reinterpret_cast<const uint8_t*>(&sampleArrayIndex);
        std::copy_n(src, sizeof(uint32_t), dst);
    }
    else {
        TF_CODING_ERROR("TraceRays needs resource bindings with an argument "
                        "buffer to receive the sample array index.");
    }

    HgiMetalResourceBindings::FlushArgumentBuffer(_argumentBuffer);

    pso->DispatchRays(_encoder, dimX, dimY, dimZ);

    if (!_secondaryCommandBuffer) {
        _hgi->SetHasWork();
    }

    _argumentBuffer = nil;
}

PXR_NAMESPACE_CLOSE_SCOPE
