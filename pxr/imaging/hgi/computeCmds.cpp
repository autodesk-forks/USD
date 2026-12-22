//
// Copyright 2020 Pixar
//
// Licensed under the terms set forth in the LICENSE.txt file available at
// https://openusd.org/license.
//
#include "pxr/imaging/hgi/computeCmds.h"

#include "pxr/base/tf/diagnostic.h"

PXR_NAMESPACE_OPEN_SCOPE

HgiComputeCmds::HgiComputeCmds() = default;

HgiComputeCmds::~HgiComputeCmds() = default;

void
HgiComputeCmds::TraceRays(
    HgiRayTracingPipelineHandle,
    HgiResourceBindingsHandle,
    uint32_t, uint32_t, uint32_t,
    uint32_t)
{
    TF_CODING_ERROR("TraceRays is not supported by this Hgi backend.");
}

void
HgiComputeCmds::DispatchIndirect(
    HgiBufferHandle const&,
    uint32_t,
    uint32_t,
    uint32_t)
{
    TF_CODING_ERROR("DispatchIndirect is not supported by this Hgi backend.");
}

PXR_NAMESPACE_CLOSE_SCOPE
