/****************************************************************************
 Copyright (c) 2019-present Simdsoft Limited.

 https://axmol.dev/

 SPDX-License-Identifier: MIT
 ****************************************************************************/

#include "axmol/rhi/ComputePipeline.h"
#include "axmol/rhi/GpuResourceMonitor.h"

namespace ax::rhi
{

ComputePipeline::ComputePipeline()
{
    GpuResourceMonitor::instance().track(this, GpuResourceKind::ComputePipeline);
}

ComputePipeline::~ComputePipeline()
{
    GpuResourceMonitor::instance().untrack(this);
    AX_SAFE_RELEASE(_program);
}

void ComputePipeline::setProgram(Program* program)
{
    Object::assign(_program, program);
}
}  // namespace ax::rhi
