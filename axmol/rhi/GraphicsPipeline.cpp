/****************************************************************************
 Copyright (c) 2018-2019 Xiamen Yaji Software Co., Ltd.

 https://axmol.dev/

 SPDX-License-Identifier: MIT
 ****************************************************************************/

#include "axmol/rhi/GraphicsPipeline.h"
#include "axmol/rhi/GpuResourceMonitor.h"

namespace ax::rhi
{

GraphicsPipeline::GraphicsPipeline()
{
    GpuResourceMonitor::instance().track(this, GpuResourceKind::GraphicsPipeline);
}

GraphicsPipeline::~GraphicsPipeline()
{
    GpuResourceMonitor::instance().untrack(this);
}

}  // namespace ax::rhi
