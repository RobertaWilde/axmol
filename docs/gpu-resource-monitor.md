# GPU Resource Monitor and Long-Run Reclamation

The GPU resource monitor provides a backend-independent ledger for RHI resource
lifetimes. It is intended for diagnosing slow VRAM growth during long running
sessions, identifying the responsible resource category, and keeping the debug
overlay consistent with the resources used by the renderer.

## What it records

`ax::rhi::GpuResourceMonitor` is a thread-safe process-wide singleton. Every
tracked RHI object contributes one live record and updates aggregate counters
by category.

Memory-bearing categories are:

- `SampledTexture`: ordinary read-only textures.
- `ColorRenderTargetTexture`: color render targets.
- `DepthStencilTexture`: depth/stencil textures.
- `VertexBuffer` and `IndexBuffer`.
- `UniformBuffer`, `StorageBuffer`, and `PixelPackBuffer`.

Object-only categories count resources such as render targets, graphics and
compute pipelines, programs, shader modules, depth/stencil states, and vertex
layouts. These objects usually consume little VRAM themselves, but their
counts are useful for detecting handle or pipeline growth.

Texture byte counts are estimated from the descriptor and include mip levels,
array layers, cubemap faces, and 3D depth. A mip level of zero is expanded with
the engine's complete mip-chain rule. Buffer sizes use the logical buffer
capacity reported by the RHI base class. Driver alignment and backend-private
allocations are not included, so the numbers are deterministic category trends
rather than exact driver or OS VRAM counters.

## Baseline and recovery

After the Director starts rendering, `Director::updateGpuResourceMonitor()`
captures a baseline after a two-second warmup. The baseline stores both total
counters and per-category active counts and byte sizes.

The Director runs a safe cache reconciliation:

- After a scene transition in `Director::setNextScene()`.
- Periodically every 60 seconds by default.
- When `Director::reclaimUnusedGpuResources()` is called directly.

The reconciliation only removes cache entries whose reference count is one,
meaning the cache is the sole owner:

- `FontAtlasCache::removeUnusedAtlases()` removes unreferenced font atlases and
  their texture pages.
- `SpriteFrameCache::removeUnusedSpriteFrames()` and
  `removeUnusedSpriteSheets()` remove unused sprite frames and sheets.
- `TextureCache::removeUnusedTextures()` removes textures not retained by scene
  objects or other owners.

Visible nodes, labels, sprites, render targets, and queued render resources
retain their dependencies, so this pass cannot release a resource still in
use. Vulkan and D3D12 delayed disposal queues continue to reclaim native
objects after completed frame fences; OpenGL, D3D11, and Metal release their
native resources in the corresponding destructors or Objective-C lifetime
management.

Set `axmol.gpu_resource_reclaim_interval` in the engine environment to change
the periodic interval in seconds. A value of zero disables periodic automatic
reclamation while leaving accounting, snapshots, logging, and the HUD active.

## On-screen state

Enable the existing stats overlay with either:

```cpp
Director::getInstance()->setStatsDisplay(true);
```

or set `axmol.display_fps=true` in the application environment.

When stats are enabled, the top-left debug label shows a snapshot from the same
monitor used by the lifecycle instrumentation:

- Current estimated RHI bytes, baseline bytes, and peak bytes.
- Live bytes and object count for each non-empty category.
- The category with the largest growth over baseline and its byte/object delta.

The label is updated twice per second and is visited through the overlay camera
in the same frame as the FPS and draw-call labels.

## Logs and programmatic access

At each periodic reconciliation, the Director logs the pre-reclaim dominant
growth category and the recovered totals. If more than one MiB of estimated
growth remains after cache cleanup, it logs a warning, the full per-category
report, and the 24 largest active records. Each active record includes its
category, owner pointer, estimated size, sequence number, and optional label.

Applications and tests can query the monitor directly:

```cpp
#include "axmol/rhi/GpuResourceMonitor.h"

using namespace ax::rhi;

const GpuResourceSnapshot snapshot = GpuResourceMonitor::instance().snapshot();
AXLOGI("{}", snapshot.formatReport());

uint64_t growthBytes = 0;
uint64_t growthCount = 0;
const GpuResourceKind category =
    snapshot.dominantGrowth(growthBytes, growthCount);

for (const GpuResourceRecordInfo& record : GpuResourceMonitor::instance().activeRecords(32))
{
    AXLOGI("{} {} bytes seq={} label={}",
           toString(record.kind), record.bytes, record.sequence, record.label);
}
```

`GpuResourceMonitor::validate()` compares the active record map with the
aggregate category counters. The Director calls this check once per second and
logs an error if an invariant violation is detected.

## Long-run triage workflow

1. Enable the stats overlay or collect `[gpu-resource]` logs from the soak run.
2. Repeat the gameplay or scene workflow that creates transient textures,
   buffers, labels, or render targets.
3. Watch the category line and the dominant-growth line. A sustained increase
   in `SampledTexture`, `ColorRenderTargetTexture`, `DepthStencilTexture`, or a
   buffer category identifies the resource type.
4. Check the reconciliation result. If the ledger returns to the baseline after
   the safe cache pass, the growth was reusable cache churn rather than an
   unreleased object.
5. If growth remains, inspect the full report's `created` and `destroyed`
   counters and the largest active records. A category with more creations than
   destructions indicates an ownership/lifetime leak; stable live records with
   labels identify the application subsystem still retaining resources.

## Tests and verification

The monitor has a doctest suite covering descriptor classification and size
estimation, baseline recovery, creation/destruction pairing, report contents,
a 2000-cycle soak, largest-record export, and concurrent updates.

Run the standalone verification script from the repository root:

```bash
./tests/unit-tests/verify_gpu_resource_monitor.sh
```

Run the same suite under AddressSanitizer and UndefinedBehaviorSanitizer:

```bash
GPU_MONITOR_SANITIZE=1 ./tests/unit-tests/verify_gpu_resource_monitor.sh
```

The test source is also registered in `tests/unit-tests/CMakeLists.txt` as
`Source/axmol/rhi/GpuResourceMonitorTests.cpp`.
