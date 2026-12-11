/****************************************************************************
Copyright (c) 2026 Axmol Contributors

https://axmol.dev/

SPDX-License-Identifier: MIT
****************************************************************************/

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ax
{

/**
 * @brief Deterministic, backend-independent texture tile streaming scheduler.
 *
 * The manager separates scheduling policy from image decoding and GPU upload.
 * The engine supplies tile descriptions and camera samples, while a loader
 * callback starts network/file work and later reports terminal results through
 * completeLoad(). Every scheduling decision uses the virtual time advanced by
 * update(), which makes movement, jitter and one-hour soak scenarios testable
 * without real network or graphics hardware.
 *
 * Guarantees enforced by the state machine:
 * - A registered tile always owns its tier-zero placeholder bytes, so a tile
 *   is renderable before the high-resolution request completes.
 * - Camera velocity and a time-based prediction horizon move requests ahead of
 *   the distance boundary at which a quality tier becomes required.
 * - A token bucket limits admitted transfer bytes to the configured average
 *   bandwidth plus a bounded burst.
 * - VRAM accounting reserves the complete target tier while a load is in
 *   flight and evicts least-recently-used ready tiers before a hard budget is
 *   exceeded.
 * - Failed or timed-out loads use bounded exponential backoff;
 *   notifyNetworkRecovered() re-arms terminal failures after jitter.
 * - Tile, job and diagnostic containers are bounded or erased on completion.
 */
class TextureStreamingManager
{
public:
    using TileId = std::uint64_t;
    using JobId  = std::uint64_t;

    static constexpr TileId kInvalidTileId           = std::numeric_limits<TileId>::max();
    static constexpr JobId kInvalidJobId             = 0;
    static constexpr std::uint32_t kMaxQualityTiers  = 8;
    static constexpr std::size_t kDiagnosticCapacity = 64;
    static constexpr std::size_t kMessageCapacity    = 128;

    enum class TileState : std::uint8_t
    {
        Placeholder = 0,
        Queued,
        Loading,
        Ready,
        Failed
    };

    enum class RegistrationStatus : std::uint8_t
    {
        Created = 0,
        Updated,
        InvalidSpec,
        CapacityLimit
    };

    enum class CompletionStatus : std::uint8_t
    {
        Accepted = 0,
        UnknownJob,
        InvalidResult
    };

    enum class Reason : std::uint16_t
    {
        None = 0,
        InvalidConfig,
        InvalidTileSpec,
        CapacityLimit,
        BandwidthDeferred,
        VramPressure,
        LoaderRejected,
        LoadFailed,
        LoadTimeout,
        RetryExhausted,
        NetworkRestored,
        TileEvicted,
        TileRemoved,
        LateCompletion,
        Cancelled
    };

    struct QualityBand
    {
        std::uint32_t tier = 0;
        double maxDistance = 0.0;
    };

    struct Config
    {
        /// Sustained transfer budget in bytes per simulated second.
        double bandwidthBytesPerSecond = 8.0 * 1024.0 * 1024.0;

        /// Token-bucket capacity in bytes. Zero uses one second of budget.
        std::uint64_t bandwidthBurstBytes = 8ULL * 1024 * 1024;

        /// Hard logical VRAM ceiling for resident and conservatively reserved tiers.
        std::uint64_t vramBudgetBytes = 256ULL * 1024 * 1024;

        std::uint32_t maxConcurrentLoads = 8;
        std::uint32_t maxTrackedTiles    = 4096;
        std::uint32_t maxRetries         = 6;

        double retryBaseSeconds       = 0.05;
        double retryMaxSeconds        = 2.0;
        double loadTimeoutSeconds     = 5.0;
        double prefetchHorizonSeconds = 1.5;
        double visibilityDistance     = 240.0;
        double unloadDistance         = 360.0;
        double evictionProtectSeconds = 1.0;

        bool enableVramEviction = true;

        /// Used only through qualityBandCount; entries beyond it are ignored.
        std::array<QualityBand, kMaxQualityTiers> qualityBands = {
            {QualityBand{0, 220.0}, QualityBand{1, 150.0}, QualityBand{2, 85.0}, QualityBand{3, 40.0},
             QualityBand{4, 24.0}, QualityBand{5, 12.0}, QualityBand{6, 6.0}, QualityBand{7, 3.0}}};
        std::uint32_t qualityBandCount = 4;
    };

    struct TileSpec
    {
        TileId id          = kInvalidTileId;
        std::int32_t gridX = 0;
        std::int32_t gridZ = 0;
        double centerX     = 0.0;
        double centerZ     = 0.0;
        double radius      = 16.0;
        std::string key;

        /// Resident/transfer size for each quality tier, index zero is the placeholder.
        std::vector<std::uint64_t> tierBytes = {4096ULL, 16384ULL, 65536ULL, 262144ULL};
    };

    struct CameraState
    {
        double x         = 0.0;
        double z         = 0.0;
        double velocityX = 0.0;
        double velocityZ = 0.0;
    };

    struct LoadRequest
    {
        JobId jobId            = kInvalidJobId;
        TileId tileId          = kInvalidTileId;
        std::uint32_t tier     = 0;
        std::uint64_t bytes    = 0;
        std::uint32_t attempt  = 1;
        double issuedAtSeconds = 0.0;
        std::string key;
    };

    struct Diagnostic
    {
        std::uint64_t sequence = 0;
        double timeSeconds     = 0.0;
        TileId tileId          = kInvalidTileId;
        JobId jobId            = kInvalidJobId;
        Reason reason          = Reason::None;
        char message[kMessageCapacity]{};
    };

    struct TileStatus
    {
        TileId id                    = kInvalidTileId;
        TileState state              = TileState::Placeholder;
        std::uint32_t residentTier   = 0;
        std::uint32_t requiredTier   = 0;
        std::uint32_t wantedTier     = 0;
        std::uint64_t residentBytes  = 0;
        std::uint64_t requestedBytes = 0;
        double distance              = 0.0;
        double closingSpeed          = 0.0;
        double deadlineSeconds       = 0.0;
        bool visible                 = false;
        std::uint32_t retryCount     = 0;
    };

    struct Stats
    {
        double timeSeconds = 0.0;

        std::uint64_t tileCount        = 0;
        std::uint64_t placeholderTiles = 0;
        std::uint64_t queuedTiles      = 0;
        std::uint64_t loadingTiles     = 0;
        std::uint64_t readyTiles       = 0;
        std::uint64_t failedTiles      = 0;
        std::uint64_t activeJobs       = 0;

        std::uint64_t registrationCalls = 0;
        std::uint64_t removedTiles      = 0;
        std::uint64_t evictedTiles      = 0;
        std::uint64_t completedLoads    = 0;
        std::uint64_t failedLoads       = 0;
        std::uint64_t loaderRejections  = 0;
        std::uint64_t retriesScheduled  = 0;
        std::uint64_t timedOutJobs      = 0;
        std::uint64_t cancelledJobs     = 0;

        std::uint64_t bandwidthBytesUsed    = 0;
        double bandwidthTokens              = 0.0;
        std::uint64_t residentBytes         = 0;
        std::uint64_t reservedBytes         = 0;
        std::uint64_t vramBudgetBytes       = 0;
        std::uint64_t peakResidentBytes     = 0;
        std::uint64_t peakConservativeBytes = 0;

        std::uint64_t deadlineMissSamples = 0;
        double deadlineMissSeconds        = 0.0;
        std::uint64_t lateCompletions     = 0;
        std::uint64_t rejectedCallbacks   = 0;
        std::uint64_t bandwidthDeferred   = 0;
        std::uint64_t vramRejections      = 0;
        std::size_t diagnosticCount       = 0;
    };

    using LoadStartCallback  = std::function<bool(const LoadRequest&)>;
    using LoadCancelCallback = std::function<void(JobId)>;
    using TileEvictionCallback =
        std::function<void(TileId tileId, std::uint32_t retainedTier, std::uint64_t retainedBytes, bool removed)>;

    TextureStreamingManager();
    explicit TextureStreamingManager(Config config);

    TextureStreamingManager(const TextureStreamingManager&)            = delete;
    TextureStreamingManager& operator=(const TextureStreamingManager&) = delete;

    void setLoadCallbacks(LoadStartCallback startCallback, LoadCancelCallback cancelCallback = {})
    {
        std::lock_guard<std::mutex> lock(_mutex);
        _startLoad  = std::move(startCallback);
        _cancelLoad = std::move(cancelCallback);
    }

    void setEvictionCallback(TileEvictionCallback evictionCallback)
    {
        std::lock_guard<std::mutex> lock(_mutex);
        _onEvict = std::move(evictionCallback);
    }

    const Config& config() const noexcept { return _config; }

    /**
     * @brief Registers a tile or refreshes its descriptor.
     *
     * New tiles start at tier zero and immediately count their placeholder
     * bytes against the VRAM ledger. When the tracked-map cap is reached, the
     * oldest inactive, non-loading tile is removed.
     */
    RegistrationStatus registerTile(TileSpec spec)
    {
        std::vector<EvictionEvent> evictions;
        TileEvictionCallback evictionCallback;
        RegistrationStatus status = RegistrationStatus::InvalidSpec;

        {
            std::lock_guard<std::mutex> lock(_mutex);
            if (!validSpec(spec))
            {
                recordDiagnosticLocked(Reason::InvalidTileSpec, spec.id, kInvalidJobId, "invalid tile specification");
                return RegistrationStatus::InvalidSpec;
            }

            auto existing = _tiles.find(spec.id);
            if (existing != _tiles.end())
            {
                existing->second.spec = std::move(spec);
                Tile& tile            = existing->second;
                if (tile.residentTier >= tile.spec.tierBytes.size())
                {
                    tile.residentTier  = static_cast<std::uint32_t>(tile.spec.tierBytes.size() - 1);
                    tile.residentBytes = tile.spec.tierBytes[tile.residentTier];
                    tile.state         = TileState::Ready;
                }
                tile.lastUsedAt = _now;
                status          = RegistrationStatus::Updated;
            }
            else
            {
                if (_tiles.size() >= _config.maxTrackedTiles)
                {
                    const TileId victim = findRegistrationVictimLocked();
                    if (victim == kInvalidTileId)
                    {
                        recordDiagnosticLocked(Reason::CapacityLimit, spec.id, kInvalidJobId,
                                               "tracked tile capacity is full and no tile can be reclaimed");
                        return RegistrationStatus::CapacityLimit;
                    }

                    std::vector<CancelEvent> cancels;
                    removeTileLocked(victim, evictions, cancels);
                }

                Tile tile;
                tile.spec          = std::move(spec);
                tile.id            = tile.spec.id;
                tile.residentTier  = 0;
                tile.residentBytes = tile.spec.tierBytes.front();
                tile.lastUsedAt    = _now;

                const TileId tileId = tile.spec.id;
                _residentBytes += tile.residentBytes;
                _tiles.emplace(tileId, std::move(tile));
                ++_registrationCalls;
                status = RegistrationStatus::Created;
            }

            evictionCallback = _onEvict;
        }

        dispatchEvictions(evictionCallback, evictions);
        return status;
    }

    bool unregisterTile(TileId tileId)
    {
        std::vector<EvictionEvent> evictions;
        std::vector<CancelEvent> cancels;
        LoadCancelCallback cancelCallback;
        TileEvictionCallback evictionCallback;
        bool removed = false;

        {
            std::lock_guard<std::mutex> lock(_mutex);
            removed          = removeTileLocked(tileId, evictions, cancels);
            cancelCallback   = _cancelLoad;
            evictionCallback = _onEvict;
        }

        dispatchCancels(cancelCallback, cancels);
        dispatchEvictions(evictionCallback, evictions);
        return removed;
    }

    /**
     * @brief Stores the latest camera pose and velocity for the next update.
     */
    void updateCamera(const CameraState& camera)
    {
        std::lock_guard<std::mutex> lock(_mutex);
        _camera      = camera;
        _cameraValid = true;
    }

    /**
     * @brief Advances virtual time, replenishes bandwidth and schedules work.
     *
     * User loader/eviction callbacks are invoked outside the internal lock.
     * A loader may therefore call completeLoad() synchronously from start.
     */
    void update(double deltaSeconds)
    {
        std::vector<StartEvent> starts;
        std::vector<CancelEvent> cancels;
        std::vector<EvictionEvent> evictions;
        LoadStartCallback startCallback;
        LoadCancelCallback cancelCallback;
        TileEvictionCallback evictionCallback;

        {
            std::lock_guard<std::mutex> lock(_mutex);
            const double dt = std::max(0.0, deltaSeconds);
            _now += dt;

            refillBandwidthLocked(dt);
            evaluateCameraLocked();
            reconcileFarTilesLocked(cancels, evictions);
            expireJobsLocked(cancels);
            selectJobsLocked(starts, evictions);

            startCallback    = _startLoad;
            cancelCallback   = _cancelLoad;
            evictionCallback = _onEvict;
        }

        dispatchCancels(cancelCallback, cancels);
        dispatchEvictions(evictionCallback, evictions);

        for (const StartEvent& start : starts)
        {
            bool accepted = true;
            if (startCallback)
                accepted = startCallback(start.request);
            if (!accepted)
                handleStartRejection(start.request.jobId);
        }

        std::lock_guard<std::mutex> lock(_mutex);
        accumulateMissesLocked(std::max(0.0, deltaSeconds));
    }

    /**
     * @brief Reports a terminal loader result.
     *
     * Job IDs are one-shot and validated. Late or duplicated callbacks are
     * counted and rejected instead of mutating current tile state.
     */
    CompletionStatus completeLoad(JobId jobId, bool success, std::uint64_t deliveredBytes = 0)
    {
        (void)deliveredBytes;
        std::lock_guard<std::mutex> lock(_mutex);

        auto jobIt = _jobs.find(jobId);
        if (jobIt == _jobs.end())
        {
            ++_rejectedCallbacks;
            ++_lateCompletions;
            recordDiagnosticLocked(Reason::LateCompletion, kInvalidTileId, jobId,
                                   "completion references an unknown, canceled or expired job");
            return CompletionStatus::UnknownJob;
        }

        const Job job = jobIt->second;
        auto tileIt   = _tiles.find(job.tileId);
        if (tileIt == _tiles.end() || tileIt->second.activeJobId != jobId)
        {
            _jobs.erase(jobIt);
            _reservedBytes -= job.bytes;
            ++_rejectedCallbacks;
            ++_lateCompletions;
            recordDiagnosticLocked(Reason::LateCompletion, job.tileId, jobId, "completion generation does not match");
            return CompletionStatus::UnknownJob;
        }

        _jobs.erase(jobIt);
        _reservedBytes -= job.bytes;

        Tile& tile       = tileIt->second;
        tile.activeJobId = kInvalidJobId;

        if (!success)
        {
            ++_failedLoads;
            scheduleRetryLocked(tile, Reason::LoadFailed, "texture loader reported failure");
            return CompletionStatus::Accepted;
        }

        if (job.tier >= tile.spec.tierBytes.size())
        {
            ++_failedLoads;
            scheduleRetryLocked(tile, Reason::InvalidTileSpec, "loaded tier is outside tile quality table");
            return CompletionStatus::InvalidResult;
        }

        ++_completedLoads;
        tile.retryCount  = 0;
        tile.nextRetryAt = 0.0;

        const std::uint64_t oldBytes = tile.residentBytes;
        const std::uint64_t newBytes = tile.spec.tierBytes[job.tier];
        _residentBytes               = _residentBytes - oldBytes + newBytes;

        tile.residentTier  = job.tier;
        tile.residentBytes = newBytes;
        tile.state         = TileState::Ready;
        _peakResidentBytes = std::max(_peakResidentBytes, _residentBytes);
        return CompletionStatus::Accepted;
    }

    /**
     * @brief Re-arms failed and backoff-waiting tiles after connectivity returns.
     */
    void notifyNetworkRecovered()
    {
        std::lock_guard<std::mutex> lock(_mutex);
        recordDiagnosticLocked(Reason::NetworkRestored, kInvalidTileId, kInvalidJobId, "network recovery signaled");
        for (auto& entry : _tiles)
        {
            Tile& tile = entry.second;
            if (tile.state == TileState::Failed || (tile.state == TileState::Queued && tile.retryCount > 0))
            {
                tile.retryCount  = 0;
                tile.nextRetryAt = _now;
                if (tile.state == TileState::Failed)
                    tile.state = TileState::Queued;
            }
        }
    }

    void reset()
    {
        std::vector<EvictionEvent> evictions;
        std::vector<CancelEvent> cancels;
        LoadCancelCallback cancelCallback;
        TileEvictionCallback evictionCallback;

        {
            std::lock_guard<std::mutex> lock(_mutex);
            for (auto& entry : _tiles)
            {
                Tile& tile = entry.second;
                if (tile.activeJobId != kInvalidJobId)
                {
                    auto jobIt = _jobs.find(tile.activeJobId);
                    if (jobIt != _jobs.end())
                    {
                        cancels.push_back(
                            CancelEvent{jobIt->second.id, makeRequestLocked(jobIt->second, tile.spec.key)});
                        _reservedBytes -= jobIt->second.bytes;
                        _jobs.erase(jobIt);
                    }
                }
                evictions.push_back(EvictionEvent{tile.id, 0, 0, true});
            }

            _tiles.clear();
            _jobs.clear();
            _diagnostics.fill(Diagnostic{});
            _diagnosticNext     = 0;
            _diagnosticOldest   = 0;
            _diagnosticCount    = 0;
            _diagnosticSequence = 0;

            _now             = 0.0;
            _camera          = CameraState{};
            _cameraValid     = false;
            _bandwidthTokens = static_cast<double>(bandwidthCapacity(_config));

            _residentBytes         = 0;
            _reservedBytes         = 0;
            _peakResidentBytes     = 0;
            _peakConservativeBytes = 0;
            _nextJobId             = 0;

            _registrationCalls   = 0;
            _removedTiles        = 0;
            _evictedTiles        = 0;
            _completedLoads      = 0;
            _failedLoads         = 0;
            _loaderRejections    = 0;
            _retriesScheduled    = 0;
            _timedOutJobs        = 0;
            _cancelledJobs       = 0;
            _bandwidthBytesUsed  = 0;
            _deadlineMissSamples = 0;
            _deadlineMissSeconds = 0.0;
            _lateCompletions     = 0;
            _rejectedCallbacks   = 0;
            _bandwidthDeferred   = 0;
            _vramRejections      = 0;

            cancelCallback   = _cancelLoad;
            evictionCallback = _onEvict;
        }

        dispatchCancels(cancelCallback, cancels);
        dispatchEvictions(evictionCallback, evictions);
    }

    Stats stats() const
    {
        std::lock_guard<std::mutex> lock(_mutex);
        Stats result;
        result.timeSeconds           = _now;
        result.tileCount             = _tiles.size();
        result.activeJobs            = _jobs.size();
        result.registrationCalls     = _registrationCalls;
        result.removedTiles          = _removedTiles;
        result.evictedTiles          = _evictedTiles;
        result.completedLoads        = _completedLoads;
        result.failedLoads           = _failedLoads;
        result.loaderRejections      = _loaderRejections;
        result.retriesScheduled      = _retriesScheduled;
        result.timedOutJobs          = _timedOutJobs;
        result.cancelledJobs         = _cancelledJobs;
        result.bandwidthBytesUsed    = _bandwidthBytesUsed;
        result.bandwidthTokens       = _bandwidthTokens;
        result.residentBytes         = _residentBytes;
        result.reservedBytes         = _reservedBytes;
        result.vramBudgetBytes       = _config.vramBudgetBytes;
        result.peakResidentBytes     = _peakResidentBytes;
        result.peakConservativeBytes = _peakConservativeBytes;
        result.deadlineMissSamples   = _deadlineMissSamples;
        result.deadlineMissSeconds   = _deadlineMissSeconds;
        result.lateCompletions       = _lateCompletions;
        result.rejectedCallbacks     = _rejectedCallbacks;
        result.bandwidthDeferred     = _bandwidthDeferred;
        result.vramRejections        = _vramRejections;
        result.diagnosticCount       = _diagnosticCount;

        for (const auto& entry : _tiles)
        {
            switch (entry.second.state)
            {
            case TileState::Placeholder:
                ++result.placeholderTiles;
                break;
            case TileState::Queued:
                ++result.queuedTiles;
                break;
            case TileState::Loading:
                ++result.loadingTiles;
                break;
            case TileState::Ready:
                ++result.readyTiles;
                break;
            case TileState::Failed:
                ++result.failedTiles;
                break;
            }
        }
        return result;
    }

    std::optional<TileStatus> tileStatus(TileId tileId) const
    {
        std::lock_guard<std::mutex> lock(_mutex);
        auto it = _tiles.find(tileId);
        if (it == _tiles.end())
            return std::nullopt;

        const Tile& tile = it->second;
        TileStatus status;
        status.id             = tile.id;
        status.state          = tile.state;
        status.residentTier   = tile.residentTier;
        status.requiredTier   = tile.requiredTier;
        status.wantedTier     = tile.wantedTier;
        status.residentBytes  = tile.residentBytes;
        status.requestedBytes = tile.wantedTier < tile.spec.tierBytes.size() ? tile.spec.tierBytes[tile.wantedTier] : 0;
        status.distance       = tile.distance;
        status.closingSpeed   = tile.closingSpeed;
        status.deadlineSeconds = tile.deadlineSeconds;
        status.visible         = tile.visible;
        status.retryCount      = tile.retryCount;
        return status;
    }

    std::vector<Diagnostic> diagnostics() const
    {
        std::lock_guard<std::mutex> lock(_mutex);
        std::vector<Diagnostic> result;
        result.reserve(_diagnosticCount);
        for (std::size_t index = 0; index < _diagnosticCount; ++index)
            result.push_back(_diagnostics[(_diagnosticOldest + index) % kDiagnosticCapacity]);
        return result;
    }

    /**
     * @brief Checks accounting and state-machine invariants.
     */
    bool validate(std::vector<std::string>* issues = nullptr) const
    {
        std::lock_guard<std::mutex> lock(_mutex);
        bool valid    = true;
        auto addIssue = [&](std::string message) {
            if (issues)
                issues->push_back(std::move(message));
            valid = false;
        };

        std::uint64_t sumResident = 0;
        std::uint64_t sumReserved = 0;
        for (const auto& entry : _tiles)
        {
            const Tile& tile = entry.second;
            sumResident += tile.residentBytes;
            if (tile.residentTier >= tile.spec.tierBytes.size())
                addIssue("tile resident tier is outside its quality table");
            if (tile.activeJobId != kInvalidJobId)
            {
                auto jobIt = _jobs.find(tile.activeJobId);
                if (jobIt == _jobs.end())
                    addIssue("tile references a missing active job");
                else if (jobIt->second.tileId != tile.id)
                    addIssue("tile active job points to another tile");
            }
        }

        for (const auto& entry : _jobs)
        {
            const Job& job = entry.second;
            sumReserved += job.bytes;
            if (_tiles.find(job.tileId) == _tiles.end())
                addIssue("active job references a missing tile");
        }

        if (sumResident != _residentBytes)
            addIssue("resident byte ledger does not match tiles");
        if (sumReserved != _reservedBytes)
            addIssue("reserved byte ledger does not match active jobs");
        if (_residentBytes > _config.vramBudgetBytes)
            addIssue("resident VRAM exceeds the configured hard budget");
        if (_residentBytes + _reservedBytes > _config.vramBudgetBytes)
            addIssue("resident plus conservative reservation exceeds VRAM budget");
        if (_tiles.size() > _config.maxTrackedTiles)
            addIssue("tracked tile map exceeds its hard cap");
        if (_jobs.size() > _config.maxConcurrentLoads)
            addIssue("active job count exceeds concurrency limit");
        if (_bandwidthTokens < -1e-6 || _bandwidthTokens > static_cast<double>(bandwidthCapacity(_config)) + 1e-6)
            addIssue("bandwidth token bucket is outside its bounds");
        if (_diagnosticCount > kDiagnosticCapacity)
            addIssue("diagnostic ring exceeds capacity");
        return valid;
    }

private:
    struct Tile
    {
        TileId id = kInvalidTileId;
        TileSpec spec;
        TileState state             = TileState::Placeholder;
        std::uint32_t residentTier  = 0;
        std::uint32_t requiredTier  = 0;
        std::uint32_t wantedTier    = 0;
        std::uint64_t residentBytes = 0;
        double lastUsedAt           = 0.0;
        double distance             = std::numeric_limits<double>::infinity();
        double closingSpeed         = 0.0;
        double deadlineSeconds      = std::numeric_limits<double>::infinity();
        double deadlineAt           = std::numeric_limits<double>::infinity();
        bool visible                = false;
        std::uint64_t activeJobId   = kInvalidJobId;
        std::uint32_t retryCount    = 0;
        double nextRetryAt          = 0.0;
    };

    struct Job
    {
        JobId id              = kInvalidJobId;
        TileId tileId         = kInvalidTileId;
        std::uint32_t tier    = 0;
        std::uint64_t bytes   = 0;
        std::uint32_t attempt = 1;
        double startedAt      = 0.0;
        double timeoutAt      = std::numeric_limits<double>::infinity();
    };

    struct StartEvent
    {
        LoadRequest request;
    };

    struct CancelEvent
    {
        JobId jobId;
        LoadRequest request;
    };

    struct EvictionEvent
    {
        TileId tileId;
        std::uint32_t retainedTier;
        std::uint64_t retainedBytes;
        bool removed;
    };

    static Config normalizeConfig(Config config)
    {
        if (!std::isfinite(config.bandwidthBytesPerSecond) || config.bandwidthBytesPerSecond <= 0.0)
            config.bandwidthBytesPerSecond = 8.0 * 1024.0 * 1024.0;
        if (config.bandwidthBurstBytes == 0)
            config.bandwidthBurstBytes = static_cast<std::uint64_t>(config.bandwidthBytesPerSecond);
        if (config.vramBudgetBytes == 0)
            config.vramBudgetBytes = 256ULL * 1024 * 1024;
        if (config.maxConcurrentLoads == 0)
            config.maxConcurrentLoads = 8;
        if (config.maxTrackedTiles == 0)
            config.maxTrackedTiles = 4096;
        if (!std::isfinite(config.retryBaseSeconds) || config.retryBaseSeconds < 0.0)
            config.retryBaseSeconds = 0.05;
        if (!std::isfinite(config.retryMaxSeconds) || config.retryMaxSeconds < config.retryBaseSeconds)
            config.retryMaxSeconds = 2.0;
        if (!std::isfinite(config.loadTimeoutSeconds) || config.loadTimeoutSeconds < 0.0)
            config.loadTimeoutSeconds = 5.0;
        if (!std::isfinite(config.prefetchHorizonSeconds) || config.prefetchHorizonSeconds < 0.0)
            config.prefetchHorizonSeconds = 1.5;
        if (!std::isfinite(config.visibilityDistance) || config.visibilityDistance <= 0.0)
            config.visibilityDistance = 240.0;
        if (!std::isfinite(config.unloadDistance) || config.unloadDistance < config.visibilityDistance)
            config.unloadDistance = config.visibilityDistance * 1.5;
        if (!std::isfinite(config.evictionProtectSeconds) || config.evictionProtectSeconds < 0.0)
            config.evictionProtectSeconds = 1.0;

        if (config.qualityBandCount == 0 || config.qualityBandCount > kMaxQualityTiers)
            config.qualityBandCount = 4;
        for (std::uint32_t index = 0; index < config.qualityBandCount; ++index)
        {
            if (config.qualityBands[index].tier >= kMaxQualityTiers ||
                !std::isfinite(config.qualityBands[index].maxDistance) || config.qualityBands[index].maxDistance <= 0.0)
            {
                config.qualityBandCount = 4;
                config.qualityBands     = {{QualityBand{0, 220.0}, QualityBand{1, 150.0}, QualityBand{2, 85.0},
                                            QualityBand{3, 40.0}, QualityBand{4, 24.0}, QualityBand{5, 12.0},
                                            QualityBand{6, 6.0}, QualityBand{7, 3.0}}};
                break;
            }
        }
        return config;
    }

    static std::uint64_t bandwidthCapacity(const Config& config) noexcept
    {
        return config.bandwidthBurstBytes == 0 ? static_cast<std::uint64_t>(config.bandwidthBytesPerSecond)
                                               : config.bandwidthBurstBytes;
    }

    static bool validSpec(const TileSpec& spec)
    {
        return spec.id != kInvalidTileId && !spec.tierBytes.empty() && spec.tierBytes.size() <= kMaxQualityTiers &&
               spec.tierBytes.front() > 0 && spec.radius >= 0.0 && std::isfinite(spec.centerX) &&
               std::isfinite(spec.centerZ) && std::isfinite(spec.radius);
    }

    double backoffSeconds(std::uint32_t attempt) const
    {
        double delay = _config.retryBaseSeconds;
        for (std::uint32_t index = 1; index < attempt; ++index)
            delay *= 2.0;
        return std::min(delay, _config.retryMaxSeconds);
    }

    std::uint32_t tierAtDistanceLocked(double distance) const
    {
        std::uint32_t tier = 0;
        for (std::uint32_t index = 0; index < _config.qualityBandCount; ++index)
        {
            const QualityBand& band = _config.qualityBands[index];
            if (distance <= band.maxDistance)
                tier = std::max(tier, band.tier);
        }
        return std::min(tier, static_cast<std::uint32_t>(kMaxQualityTiers - 1));
    }

    double boundaryForTierLocked(std::uint32_t tier) const
    {
        double boundary = _config.visibilityDistance;
        for (std::uint32_t index = 0; index < _config.qualityBandCount; ++index)
        {
            const QualityBand& band = _config.qualityBands[index];
            if (band.tier == tier)
                boundary = std::max(boundary, band.maxDistance);
        }
        return boundary;
    }

    LoadRequest makeRequestLocked(const Job& job, const std::string& key) const
    {
        LoadRequest request;
        request.jobId           = job.id;
        request.tileId          = job.tileId;
        request.tier            = job.tier;
        request.bytes           = job.bytes;
        request.attempt         = job.attempt;
        request.issuedAtSeconds = job.startedAt;
        request.key             = key;
        return request;
    }

    void recordDiagnosticLocked(Reason reason, TileId tileId, JobId jobId, std::string_view message)
    {
        Diagnostic diagnostic{};
        diagnostic.sequence    = ++_diagnosticSequence;
        diagnostic.timeSeconds = _now;
        diagnostic.tileId      = tileId;
        diagnostic.jobId       = jobId;
        diagnostic.reason      = reason;
        if (!message.empty())
        {
            std::snprintf(diagnostic.message, kMessageCapacity, "%.*s", static_cast<int>(kMessageCapacity - 1),
                          message.data());
        }
        _diagnostics[_diagnosticNext] = diagnostic;
        _diagnosticNext               = (_diagnosticNext + 1) % kDiagnosticCapacity;
        if (_diagnosticCount < kDiagnosticCapacity)
            ++_diagnosticCount;
        else
            _diagnosticOldest = (_diagnosticOldest + 1) % kDiagnosticCapacity;
    }

    void refillBandwidthLocked(double dt)
    {
        const double capacity = static_cast<double>(bandwidthCapacity(_config));
        _bandwidthTokens      = std::min(capacity, _bandwidthTokens + _config.bandwidthBytesPerSecond * dt);
    }

    void evaluateCameraLocked()
    {
        if (!_cameraValid)
            return;

        const double predictX = _camera.x + _camera.velocityX * _config.prefetchHorizonSeconds;
        const double predictZ = _camera.z + _camera.velocityZ * _config.prefetchHorizonSeconds;

        for (auto& entry : _tiles)
        {
            Tile& tile            = entry.second;
            const double dx       = tile.spec.centerX - _camera.x;
            const double dz       = tile.spec.centerZ - _camera.z;
            const double distance = std::hypot(dx, dz);
            tile.distance         = distance;

            if (distance > 1e-9)
                tile.closingSpeed = std::max(0.0, (dx * _camera.velocityX + dz * _camera.velocityZ) / distance);
            else
                tile.closingSpeed = std::hypot(_camera.velocityX, _camera.velocityZ);

            const double predictedDistance = std::hypot(tile.spec.centerX - predictX, tile.spec.centerZ - predictZ);
            tile.visible                   = distance <= _config.visibilityDistance + tile.spec.radius;

            const std::uint32_t maxTileTier = static_cast<std::uint32_t>(tile.spec.tierBytes.size() - 1);
            tile.requiredTier               = std::min(tierAtDistanceLocked(distance), maxTileTier);
            tile.wantedTier =
                std::min(std::max(tile.requiredTier, tierAtDistanceLocked(predictedDistance)), maxTileTier);

            if (tile.visible || predictedDistance <= _config.visibilityDistance + tile.spec.radius)
                tile.lastUsedAt = _now;

            const double boundary = boundaryForTierLocked(tile.requiredTier);
            double deadlineIn     = 0.0;
            if (distance > boundary && tile.closingSpeed > 1e-9)
                deadlineIn = (distance - boundary) / tile.closingSpeed;
            tile.deadlineSeconds = deadlineIn;
            tile.deadlineAt      = _now + deadlineIn;
        }
    }

    TileId findRegistrationVictimLocked() const
    {
        TileId victim = kInvalidTileId;
        double oldest = std::numeric_limits<double>::infinity();
        for (const auto& entry : _tiles)
        {
            const Tile& tile = entry.second;
            if (tile.activeJobId != kInvalidJobId || tile.visible)
                continue;
            if (tile.lastUsedAt < oldest)
            {
                oldest = tile.lastUsedAt;
                victim = entry.first;
            }
        }
        return victim;
    }

    bool removeTileLocked(TileId tileId, std::vector<EvictionEvent>& evictions, std::vector<CancelEvent>& cancels)
    {
        auto tileIt = _tiles.find(tileId);
        if (tileIt == _tiles.end())
            return false;

        Tile& tile = tileIt->second;
        if (tile.activeJobId != kInvalidJobId)
        {
            auto jobIt = _jobs.find(tile.activeJobId);
            if (jobIt != _jobs.end())
            {
                cancels.push_back(CancelEvent{jobIt->second.id, makeRequestLocked(jobIt->second, tile.spec.key)});
                _reservedBytes -= jobIt->second.bytes;
                _jobs.erase(jobIt);
                ++_cancelledJobs;
            }
            tile.activeJobId = kInvalidJobId;
        }

        _residentBytes -= tile.residentBytes;
        evictions.push_back(EvictionEvent{tile.id, 0, 0, true});
        ++_removedTiles;
        _tiles.erase(tileIt);
        return true;
    }

    void reconcileFarTilesLocked(std::vector<CancelEvent>& cancels, std::vector<EvictionEvent>& evictions)
    {
        for (auto it = _tiles.begin(); it != _tiles.end();)
        {
            const Tile& tile = it->second;
            if (tile.distance > _config.unloadDistance + tile.spec.radius)
            {
                const TileId tileId = tile.id;
                removeTileLocked(tileId, evictions, cancels);
                it = _tiles.find(tileId);
                if (it == _tiles.end())
                    it = _tiles.begin();
                else
                    ++it;
            }
            else
            {
                ++it;
            }
        }
    }

    void expireJobsLocked(std::vector<CancelEvent>& cancels)
    {
        if (_config.loadTimeoutSeconds <= 0.0)
            return;

        std::vector<JobId> timedOut;
        for (const auto& entry : _jobs)
        {
            if (_now >= entry.second.timeoutAt)
                timedOut.push_back(entry.first);
        }

        for (JobId jobId : timedOut)
        {
            auto jobIt = _jobs.find(jobId);
            if (jobIt == _jobs.end())
                continue;

            const Job job   = jobIt->second;
            auto tileIt     = _tiles.find(job.tileId);
            std::string key = tileIt == _tiles.end() ? std::string{} : tileIt->second.spec.key;
            cancels.push_back(CancelEvent{job.id, makeRequestLocked(job, key)});

            _jobs.erase(jobIt);
            _reservedBytes -= job.bytes;
            ++_timedOutJobs;
            ++_cancelledJobs;

            if (tileIt != _tiles.end())
            {
                Tile& tile       = tileIt->second;
                tile.activeJobId = kInvalidJobId;
                scheduleRetryLocked(tile, Reason::LoadTimeout, "load exceeded its timeout");
            }
            recordDiagnosticLocked(Reason::LoadTimeout, job.tileId, job.id, "load timed out");
        }
    }

    bool ensureVramCapacityLocked(TileId currentTileId,
                                  std::uint64_t requiredBytes,
                                  std::vector<EvictionEvent>& evictions)
    {
        if (_residentBytes + _reservedBytes + requiredBytes <= _config.vramBudgetBytes)
            return true;
        if (!_config.enableVramEviction)
            return false;

        std::uint64_t deficit = _residentBytes + _reservedBytes + requiredBytes - _config.vramBudgetBytes;
        std::vector<TileId> victims;
        victims.reserve(_tiles.size());
        for (const auto& entry : _tiles)
        {
            const Tile& tile = entry.second;
            if (entry.first == currentTileId || tile.activeJobId != kInvalidJobId)
                continue;
            if (tile.residentTier == 0 || tile.residentBytes <= tile.spec.tierBytes.front())
                continue;
            victims.push_back(entry.first);
        }

        std::sort(victims.begin(), victims.end(), [&](TileId leftId, TileId rightId) {
            const Tile& left          = _tiles.find(leftId)->second;
            const Tile& right         = _tiles.find(rightId)->second;
            const bool leftProtected  = left.visible || (_now - left.lastUsedAt < _config.evictionProtectSeconds);
            const bool rightProtected = right.visible || (_now - right.lastUsedAt < _config.evictionProtectSeconds);
            if (leftProtected != rightProtected)
                return !leftProtected;
            if (left.lastUsedAt != right.lastUsedAt)
                return left.lastUsedAt < right.lastUsedAt;
            if (left.distance != right.distance)
                return left.distance > right.distance;
            return leftId < rightId;
        });

        for (TileId victimId : victims)
        {
            if (deficit == 0)
                break;
            auto tileIt = _tiles.find(victimId);
            if (tileIt == _tiles.end())
                continue;

            Tile& victim                      = tileIt->second;
            const std::uint64_t oldBytes      = victim.residentBytes;
            const std::uint64_t retainedBytes = victim.spec.tierBytes.front();
            const std::uint64_t freedBytes    = oldBytes > retainedBytes ? oldBytes - retainedBytes : 0;

            victim.residentTier  = 0;
            victim.residentBytes = retainedBytes;
            if (victim.state == TileState::Ready)
                victim.state = TileState::Placeholder;

            _residentBytes -= freedBytes;
            ++_evictedTiles;
            evictions.push_back(EvictionEvent{victimId, 0, retainedBytes, false});
            recordDiagnosticLocked(Reason::TileEvicted, victimId, kInvalidJobId, "LRU texture tier evicted");

            deficit = deficit > freedBytes ? deficit - freedBytes : 0;
        }

        return _residentBytes + _reservedBytes + requiredBytes <= _config.vramBudgetBytes;
    }

    void selectJobsLocked(std::vector<StartEvent>& starts, std::vector<EvictionEvent>& evictions)
    {
        std::vector<TileId> candidates;
        candidates.reserve(_tiles.size());
        for (const auto& entry : _tiles)
        {
            const Tile& tile = entry.second;
            if (tile.activeJobId != kInvalidJobId)
                continue;
            if (tile.state == TileState::Failed && _now < tile.nextRetryAt)
                continue;
            if (tile.state == TileState::Queued && tile.retryCount > 0 && _now < tile.nextRetryAt)
                continue;
            if (tile.residentTier >= tile.wantedTier)
                continue;
            candidates.push_back(entry.first);
        }

        std::sort(candidates.begin(), candidates.end(), [&](TileId leftId, TileId rightId) {
            const Tile& left  = _tiles.find(leftId)->second;
            const Tile& right = _tiles.find(rightId)->second;
            if (left.deadlineAt != right.deadlineAt)
                return left.deadlineAt < right.deadlineAt;
            if (left.distance != right.distance)
                return left.distance < right.distance;
            return leftId < rightId;
        });

        for (TileId tileId : candidates)
        {
            if (_jobs.size() >= _config.maxConcurrentLoads)
                break;

            Tile& tile = _tiles.find(tileId)->second;
            const std::uint32_t targetTier =
                std::min(tile.wantedTier, static_cast<std::uint32_t>(tile.spec.tierBytes.size() - 1));
            const std::uint32_t firstTier = tile.residentTier + 1;

            std::uint32_t chosenTier  = 0;
            std::uint64_t chosenBytes = 0;
            bool found                = false;
            bool bandwidthAvailable   = false;

            for (std::int32_t tier = static_cast<std::int32_t>(targetTier);
                 tier >= static_cast<std::int32_t>(firstTier); --tier)
            {
                const auto qualityTier           = static_cast<std::uint32_t>(tier);
                const std::uint64_t requestBytes = tile.spec.tierBytes[qualityTier];
                if (_bandwidthTokens + 1e-12 < static_cast<double>(requestBytes))
                    continue;

                bandwidthAvailable = true;
                if (!ensureVramCapacityLocked(tileId, requestBytes, evictions))
                {
                    ++_vramRejections;
                    continue;
                }

                chosenTier  = qualityTier;
                chosenBytes = requestBytes;
                found       = true;
                break;
            }

            if (!found)
            {
                if (!bandwidthAvailable)
                    ++_bandwidthDeferred;
                continue;
            }

            _bandwidthTokens -= static_cast<double>(chosenBytes);
            _bandwidthBytesUsed += chosenBytes;
            _reservedBytes += chosenBytes;
            _peakConservativeBytes = std::max(_peakConservativeBytes, _residentBytes + _reservedBytes);

            Job job;
            job.id        = ++_nextJobId;
            job.tileId    = tileId;
            job.tier      = chosenTier;
            job.bytes     = chosenBytes;
            job.attempt   = tile.retryCount + 1;
            job.startedAt = _now;
            job.timeoutAt = _config.loadTimeoutSeconds > 0.0 ? _now + _config.loadTimeoutSeconds
                                                             : std::numeric_limits<double>::infinity();
            _jobs.emplace(job.id, job);

            tile.activeJobId = job.id;
            tile.state       = TileState::Loading;
            tile.nextRetryAt = 0.0;

            starts.push_back(StartEvent{makeRequestLocked(job, tile.spec.key)});
        }
    }

    void scheduleRetryLocked(Tile& tile, Reason reason, std::string_view message)
    {
        ++tile.retryCount;
        ++_retriesScheduled;

        if (_config.maxRetries > 0 && tile.retryCount > _config.maxRetries)
        {
            tile.state       = TileState::Failed;
            tile.nextRetryAt = std::numeric_limits<double>::infinity();
            recordDiagnosticLocked(Reason::RetryExhausted, tile.id, tile.activeJobId,
                                   "retry budget exhausted; waiting for network recovery");
            return;
        }

        tile.state       = TileState::Queued;
        tile.nextRetryAt = _now + backoffSeconds(tile.retryCount);
        recordDiagnosticLocked(reason, tile.id, tile.activeJobId, message);
    }

    void handleStartRejection(JobId jobId)
    {
        std::lock_guard<std::mutex> lock(_mutex);
        auto jobIt = _jobs.find(jobId);
        if (jobIt == _jobs.end())
            return;

        const Job job = jobIt->second;
        _jobs.erase(jobIt);
        _reservedBytes -= job.bytes;
        _bandwidthTokens = std::min(static_cast<double>(bandwidthCapacity(_config)),
                                    _bandwidthTokens + static_cast<double>(job.bytes));
        _bandwidthBytesUsed -= job.bytes;
        ++_loaderRejections;

        auto tileIt = _tiles.find(job.tileId);
        if (tileIt != _tiles.end())
        {
            Tile& tile       = tileIt->second;
            tile.activeJobId = kInvalidJobId;
            scheduleRetryLocked(tile, Reason::LoaderRejected, "loader could not start request");
        }
        recordDiagnosticLocked(Reason::LoaderRejected, job.tileId, jobId, "load start callback rejected request");
    }

    void accumulateMissesLocked(double dt)
    {
        for (const auto& entry : _tiles)
        {
            const Tile& tile = entry.second;
            if (tile.residentTier < tile.requiredTier && _now >= tile.deadlineAt)
            {
                ++_deadlineMissSamples;
                _deadlineMissSeconds += dt;
            }
        }
    }

    static void dispatchCancels(const LoadCancelCallback& callback, const std::vector<CancelEvent>& events)
    {
        if (!callback)
            return;
        for (const CancelEvent& event : events)
            callback(event.jobId);
    }

    static void dispatchEvictions(const TileEvictionCallback& callback, const std::vector<EvictionEvent>& events)
    {
        if (!callback)
            return;
        for (const EvictionEvent& event : events)
            callback(event.tileId, event.retainedTier, event.retainedBytes, event.removed);
    }

    mutable std::mutex _mutex;
    Config _config;

    std::unordered_map<TileId, Tile> _tiles;
    std::unordered_map<JobId, Job> _jobs;

    std::array<Diagnostic, kDiagnosticCapacity> _diagnostics{};
    std::size_t _diagnosticNext       = 0;
    std::size_t _diagnosticOldest     = 0;
    std::size_t _diagnosticCount      = 0;
    std::uint64_t _diagnosticSequence = 0;

    LoadStartCallback _startLoad;
    LoadCancelCallback _cancelLoad;
    TileEvictionCallback _onEvict;

    CameraState _camera;
    bool _cameraValid       = false;
    double _now             = 0.0;
    double _bandwidthTokens = 0.0;

    std::uint64_t _residentBytes         = 0;
    std::uint64_t _reservedBytes         = 0;
    std::uint64_t _peakResidentBytes     = 0;
    std::uint64_t _peakConservativeBytes = 0;
    JobId _nextJobId                     = 0;

    std::uint64_t _registrationCalls   = 0;
    std::uint64_t _removedTiles        = 0;
    std::uint64_t _evictedTiles        = 0;
    std::uint64_t _completedLoads      = 0;
    std::uint64_t _failedLoads         = 0;
    std::uint64_t _loaderRejections    = 0;
    std::uint64_t _retriesScheduled    = 0;
    std::uint64_t _timedOutJobs        = 0;
    std::uint64_t _cancelledJobs       = 0;
    std::uint64_t _bandwidthBytesUsed  = 0;
    std::uint64_t _deadlineMissSamples = 0;
    double _deadlineMissSeconds        = 0.0;
    std::uint64_t _lateCompletions     = 0;
    std::uint64_t _rejectedCallbacks   = 0;
    std::uint64_t _bandwidthDeferred   = 0;
    std::uint64_t _vramRejections      = 0;
};

inline TextureStreamingManager::TextureStreamingManager() : TextureStreamingManager(Config{}) {}

inline TextureStreamingManager::TextureStreamingManager(Config config)
    : _config(normalizeConfig(std::move(config))), _bandwidthTokens(static_cast<double>(bandwidthCapacity(_config)))
{}

}  // namespace ax
