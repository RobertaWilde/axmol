# Texture Streaming Manager

`ax::TextureStreamingManager` is a backend-independent scheduler for streamed
texture tiles. It addresses fast camera movement where distant tiles stay on a
missing or placeholder frame for half a second and only finish after the player
stops.

The implementation is header-only and deterministic. It does not call the GPU or
network directly; the game supplies tile descriptions and a loader callback.
This keeps scheduling policy testable with a fake transport and a virtual clock.

## Pipeline

1. Register each streamed tile with its world center, quality-tier byte sizes and
   a tier-zero placeholder size.
2. Call `updateCamera()` every frame with the camera position and velocity.
3. Call `update(dt)` on the main loop. The manager advances virtual time,
   predicts the camera position over `prefetchHorizonSeconds`, computes EDF
   deadlines from distance and closing speed, and admits requests.
4. The loader starts file/network work through `LoadStartCallback`. It reports
   terminal results with `completeLoad(jobId, success)`, which may be called from
   a worker thread because the manager is mutex-protected.
5. Successful tiers replace the previous resident tier. Failed or timed-out jobs
   are retried with bounded exponential backoff. `notifyNetworkRecovered()`
   re-arms exhausted failures after a jitter/outage.

A tile always has its tier-zero placeholder accounted as resident. Therefore a
late high-resolution request cannot turn the tile into an unrenderable block:
the placeholder remains visible until the requested tier is committed.

## Budgets and bounded growth

- `Config::bandwidthBytesPerSecond` plus `bandwidthBurstBytes` implement a token
  bucket. A request is admitted only when enough tokens are available; lower
  quality tiers are selected first when a large tier cannot fit the current
  credit.
- `Config::vramBudgetBytes` is a hard logical VRAM ceiling. Each in-flight target
  tier is conservatively reserved while loading. Before admitting a request,
  LRU-ready high tiers are downgraded to their placeholder; non-visible and old
  tiles are evicted first. `Stats::peakResidentBytes` and
  `Stats::peakConservativeBytes` expose the observed and reserved high-water
  marks.
- `Config::maxTrackedTiles` bounds the tile map. New registrations reclaim the
  oldest inactive tile when the cap is reached. Active jobs are stored in a
  one-shot map and erased at completion, cancellation or timeout. Diagnostics use
  a fixed 64-entry ring.

For a shipped profile, set the prediction horizon to cover the expected network
round trip, decoding and upload latency, and size the bandwidth/VRAM budgets from
device measurements. The scheduler scales request lead time with camera velocity
through the time-based prediction horizon; under an impossible bandwidth budget
it preserves the lowest renderable tier instead of overflowing the budget.

## Engine integration sketch

The callback adapter should map the manager job to an existing
`TextureCache`/downloader request and marshal the completion back to the engine
thread if required:

```cpp
ax::TextureStreamingManager::Config config;
config.bandwidthBytesPerSecond = 8 * 1024 * 1024;
config.vramBudgetBytes = 256 * 1024 * 1024;
config.prefetchHorizonSeconds = 2.0f;

auto streaming = std::make_shared<ax::TextureStreamingManager>(config);
streaming->setLoadCallbacks(
    [streaming](const ax::TextureStreamingManager::LoadRequest& request) {
        // Adapt request.key to TextureCache::addImageAsync or the asset manager.
        // In the completion callback, call streaming->completeLoad(request.jobId, ok).
        return true;
    },
    [streaming](ax::TextureStreamingManager::JobId jobId) {
        // Cancel the transport request when the adapter supports job cancellation.
    });

streaming->setEvictionCallback(
    [](ax::TextureStreamingManager::TileId tileId, std::uint32_t retainedTier,
       std::uint64_t retainedBytes, bool removed) {
        // Release the high-resolution Texture2D/RHI texture while retaining or
        // recreating the tier-zero placeholder.
    });

// In the scene update:
streaming->updateCamera({cameraPosition.x, cameraPosition.z, velocity.x, velocity.z});
streaming->update(deltaSeconds);
```

The owner must keep the manager alive for all loader callbacks and call `reset()`
or clear callbacks during scene shutdown before destroying dependent textures.

## Verification

The unit suite is registered in `tests/unit-tests/CMakeLists.txt` as
`Source/axmol/renderer/TextureStreamingManagerTests.cpp`. The standalone script
compiles the same doctest cases without requiring a full graphics build:

```bash
tests/unit-tests/verify_texture_streaming_manager.sh
TEXTURE_STREAMING_SANITIZE=asan tests/unit-tests/verify_texture_streaming_manager.sh
TEXTURE_STREAMING_SANITIZE=thread tests/unit-tests/verify_texture_streaming_manager.sh
```

The suite covers:

- movement speeds from `0` to `5000` world units/s with zero deadline misses and
  all currently visible tiles at their required tier;
- token-bucket bandwidth accounting over 60 simulated seconds;
- VRAM hard cap with LRU downgrade and invariant validation;
- transient failures with exponential backoff and eventual recovery;
- timeout-driven retries, exhausted-failure state and network recovery;
- duplicate/late callback rejection;
- bounded tile registry;
- concurrent completion and registration accounting;
- a 3600-second, 60 Hz rolling-map soak with bounded maps/jobs and no accumulated
  deadline misses.
