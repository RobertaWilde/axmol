/****************************************************************************
Copyright (c) 2026 Axmol Contributors

https://axmol.dev/

SPDX-License-Identifier: MIT
****************************************************************************/

#include <doctest.h>

#include <atomic>
#include <deque>
#include <string>
#include <thread>
#include <vector>

#include "axmol/renderer/TextureStreamingManager.h"

using namespace ax;
using TextureStreaming = TextureStreamingManager;
using Config           = TextureStreaming::Config;
using TileSpec         = TextureStreaming::TileSpec;
using CameraState      = TextureStreaming::CameraState;
using LoadRequest      = TextureStreaming::LoadRequest;
using JobId            = TextureStreaming::JobId;

namespace
{

Config ampleConfig()
{
    Config config;
    config.bandwidthBytesPerSecond = static_cast<double>(1ULL * 1024 * 1024 * 1024);
    config.bandwidthBurstBytes     = 1ULL * 1024 * 1024 * 1024;
    config.vramBudgetBytes         = 1ULL * 1024 * 1024 * 1024;
    config.maxConcurrentLoads      = 64;
    config.maxTrackedTiles         = 20000;
    config.prefetchHorizonSeconds  = 2.0;
    config.unloadDistance          = 1.0e9;
    config.loadTimeoutSeconds      = 0.0;
    return config;
}

TileSpec gridTile(std::uint64_t id, double centerX, double radius = 8.0)
{
    TileSpec tile;
    tile.id        = id;
    tile.centerX   = centerX;
    tile.centerZ   = 0.0;
    tile.radius    = radius;
    tile.key       = "tile-" + std::to_string(id);
    tile.tierBytes = {1024ULL, 4096ULL, 16384ULL, 65536ULL};
    return tile;
}

struct DirectLoader
{
    TextureStreaming* manager = nullptr;
    std::vector<LoadRequest> requests;
    std::uint32_t immediateFailures = 0;
    bool rejectStart                = false;

    bool start(const LoadRequest& request)
    {
        requests.push_back(request);
        if (rejectStart)
            return false;
        if (immediateFailures > 0)
        {
            --immediateFailures;
            manager->completeLoad(request.jobId, false);
            return true;
        }
        manager->completeLoad(request.jobId, true);
        return true;
    }
};

void installDirectLoader(TextureStreaming& manager, DirectLoader& loader)
{
    loader.manager = &manager;
    manager.setLoadCallbacks([&loader](const LoadRequest& request) { return loader.start(request); }, [](JobId) {});
}

struct ManualLoader
{
    TextureStreaming* manager = nullptr;
    std::deque<LoadRequest> pending;
    std::vector<LoadRequest> started;
    std::vector<JobId> canceled;
    bool rejectStart                = false;
    bool completeImmediately        = false;
    std::uint32_t immediateFailures = 0;

    bool start(const LoadRequest& request)
    {
        started.push_back(request);
        if (rejectStart)
            return false;
        if (immediateFailures > 0)
        {
            --immediateFailures;
            manager->completeLoad(request.jobId, false);
            return true;
        }
        if (completeImmediately)
        {
            manager->completeLoad(request.jobId, true);
            return true;
        }
        pending.push_back(request);
        return true;
    }

    void cancel(JobId jobId)
    {
        canceled.push_back(jobId);
        pending.erase(std::remove_if(pending.begin(), pending.end(),
                                     [jobId](const LoadRequest& request) { return request.jobId == jobId; }),
                      pending.end());
    }

    void completePendingSuccess()
    {
        std::deque<LoadRequest> requests = std::move(pending);
        for (const LoadRequest& request : requests)
            manager->completeLoad(request.jobId, true);
    }
};

void installManualLoader(TextureStreaming& manager, ManualLoader& loader)
{
    loader.manager = &manager;
    manager.setLoadCallbacks([&loader](const LoadRequest& request) { return loader.start(request); },
                             [&loader](JobId jobId) { loader.cancel(jobId); });
}

CameraState cameraAt(double x, double velocityX = 0.0)
{
    return CameraState{x, 0.0, velocityX, 0.0};
}

}  // namespace

TEST_SUITE("renderer/TextureStreamingManager")
{
    TEST_CASE("predicts nearby tiles across zero to extreme movement speeds")
    {
        const double speeds[]   = {0.0, 1.0, 60.0, 300.0, 1200.0, 5000.0};
        constexpr int tileCount = 1200;
        constexpr int frames    = 120;
        constexpr double dt     = 1.0 / 60.0;

        for (double speed : speeds)
        {
            TextureStreaming manager(ampleConfig());
            DirectLoader loader;
            installDirectLoader(manager, loader);

            for (int index = 0; index < tileCount; ++index)
                REQUIRE_EQ(manager.registerTile(gridTile(static_cast<std::uint64_t>(index + 1), index * 16.0)),
                           TextureStreaming::RegistrationStatus::Created);

            for (int frame = 1; frame <= frames; ++frame)
            {
                manager.updateCamera(cameraAt(speed * frame * dt, speed));
                manager.update(dt);
            }

            const TextureStreaming::Stats stats = manager.stats();
            std::vector<std::string> issues;
            CHECK(manager.validate(&issues));
            for (const std::string& issue : issues)
                MESSAGE("invariant issue: ", issue);

            CHECK_EQ(stats.deadlineMissSamples, 0ULL);
            CHECK_EQ(stats.deadlineMissSeconds, doctest::Approx(0.0));
            CHECK_LE(stats.residentBytes, stats.vramBudgetBytes);

            int visibleTiles           = 0;
            int incompleteVisibleTiles = 0;
            for (std::uint64_t id = 1; id <= static_cast<std::uint64_t>(tileCount); ++id)
            {
                const auto status = manager.tileStatus(id);
                REQUIRE(status.has_value());
                if (!status->visible)
                    continue;

                ++visibleTiles;
                if (status->residentTier < status->requiredTier)
                    ++incompleteVisibleTiles;
            }

            CHECK_GT(visibleTiles, 0);
            CHECK_EQ(incompleteVisibleTiles, 0);
            CHECK_GT(stats.completedLoads, 0ULL);
        }
    }

    TEST_CASE("token bucket keeps admitted bandwidth within sustained budget plus burst")
    {
        Config config                  = ampleConfig();
        config.bandwidthBytesPerSecond = 64.0 * 1024.0;
        config.bandwidthBurstBytes     = 16ULL * 1024;
        config.vramBudgetBytes         = 256ULL * 1024 * 1024;
        config.maxConcurrentLoads      = 16;
        config.maxTrackedTiles         = 512;
        config.prefetchHorizonSeconds  = 0.5;

        TextureStreaming manager(config);
        DirectLoader loader;
        installDirectLoader(manager, loader);

        constexpr int tileCount = 160;
        for (int index = 0; index < tileCount; ++index)
            REQUIRE_EQ(manager.registerTile(gridTile(static_cast<std::uint64_t>(index + 1), index * 24.0)),
                       TextureStreaming::RegistrationStatus::Created);

        constexpr double dt = 1.0 / 60.0;
        for (int frame = 1; frame <= 3600; ++frame)
        {
            manager.updateCamera(cameraAt(16.0 * frame * dt, 16.0));
            manager.update(dt);
        }

        const auto stats = manager.stats();
        const double allowedBytes =
            static_cast<double>(config.bandwidthBurstBytes) + config.bandwidthBytesPerSecond * 60.0 + 4.0;
        CHECK_LE(static_cast<double>(stats.bandwidthBytesUsed), allowedBytes);
        CHECK(manager.validate());
        CHECK_GT(stats.completedLoads, 0ULL);
    }

    TEST_CASE("VRAM hard cap triggers LRU downgrade and never exceeds budget")
    {
        Config config;
        config.bandwidthBytesPerSecond = static_cast<double>(1ULL * 1024 * 1024 * 1024);
        config.bandwidthBurstBytes     = 1ULL * 1024 * 1024;
        config.vramBudgetBytes         = 48ULL * 1024;
        config.maxConcurrentLoads      = 8;
        config.maxTrackedTiles         = 64;
        config.loadTimeoutSeconds      = 0.0;
        config.visibilityDistance      = 40.0;
        config.unloadDistance          = 10000.0;
        config.evictionProtectSeconds  = 0.0;
        config.qualityBandCount        = 2;
        config.qualityBands            = {{
                       TextureStreaming::QualityBand{0, 20.0},
                       TextureStreaming::QualityBand{1, 30.0},
                       TextureStreaming::QualityBand{2, 0.0},
                       TextureStreaming::QualityBand{3, 0.0},
                       TextureStreaming::QualityBand{4, 0.0},
                       TextureStreaming::QualityBand{5, 0.0},
                       TextureStreaming::QualityBand{6, 0.0},
                       TextureStreaming::QualityBand{7, 0.0},
        }};

        TextureStreaming manager(config);
        DirectLoader loader;
        installDirectLoader(manager, loader);

        constexpr int tileCount = 20;
        for (int index = 0; index < tileCount; ++index)
        {
            TileSpec tile;
            tile.id        = static_cast<std::uint64_t>(index + 1);
            tile.centerX   = index * 100.0;
            tile.centerZ   = 0.0;
            tile.radius    = 10.0;
            tile.tierBytes = {1024ULL, 16384ULL};
            REQUIRE_EQ(manager.registerTile(tile), TextureStreaming::RegistrationStatus::Created);
        }

        for (int index = 0; index < tileCount; ++index)
        {
            for (int frame = 0; frame < 10; ++frame)
            {
                manager.updateCamera(cameraAt(index * 100.0));
                manager.update(0.1);
                const auto current = manager.stats();
                CHECK_LE(current.residentBytes, config.vramBudgetBytes);
                CHECK(manager.validate());
            }
        }

        const auto stats = manager.stats();
        CHECK_LE(stats.peakResidentBytes, config.vramBudgetBytes);
        CHECK_GT(stats.evictedTiles, 0ULL);

        const auto current = manager.tileStatus(tileCount);
        REQUIRE(current.has_value());
        CHECK_EQ(current->state, TextureStreaming::TileState::Ready);
        CHECK_EQ(current->residentTier, 1U);

        const auto oldest = manager.tileStatus(1);
        REQUIRE(oldest.has_value());
        CHECK_EQ(oldest->residentTier, 0U);
    }

    TEST_CASE("transient loader failures use backoff and eventually recover")
    {
        Config config             = ampleConfig();
        config.maxRetries         = 4;
        config.retryBaseSeconds   = 0.01;
        config.retryMaxSeconds    = 0.1;
        config.loadTimeoutSeconds = 0.0;

        TextureStreaming manager(config);
        ManualLoader loader;
        installManualLoader(manager, loader);

        TileSpec tile  = gridTile(1, 0.0);
        tile.tierBytes = {1024ULL, 65536ULL};
        REQUIRE_EQ(manager.registerTile(tile), TextureStreaming::RegistrationStatus::Created);

        loader.immediateFailures = 3;
        bool recovered           = false;
        for (int frame = 0; frame < 40; ++frame)
        {
            manager.updateCamera(cameraAt(0.0));
            manager.update(0.02);
            loader.completePendingSuccess();

            const auto status = manager.tileStatus(1);
            if (status && status->state == TextureStreaming::TileState::Ready)
            {
                recovered = true;
                break;
            }
        }

        CHECK(recovered);
        const auto stats = manager.stats();
        CHECK_EQ(stats.failedLoads, 3ULL);
        CHECK_GE(stats.retriesScheduled, 3ULL);
        CHECK_EQ(stats.completedLoads, 1ULL);
        CHECK(manager.validate());
    }

    TEST_CASE("timeout and prolonged jitter enter failed state then network recovery resumes")
    {
        Config config             = ampleConfig();
        config.maxRetries         = 2;
        config.retryBaseSeconds   = 0.01;
        config.retryMaxSeconds    = 0.05;
        config.loadTimeoutSeconds = 0.05;

        TextureStreaming manager(config);
        ManualLoader loader;
        installManualLoader(manager, loader);

        TileSpec tile  = gridTile(1, 0.0);
        tile.tierBytes = {1024ULL, 65536ULL};
        REQUIRE_EQ(manager.registerTile(tile), TextureStreaming::RegistrationStatus::Created);

        for (int frame = 0; frame < 80; ++frame)
        {
            manager.updateCamera(cameraAt(0.0));
            manager.update(0.02);
        }

        auto status = manager.tileStatus(1);
        REQUIRE(status.has_value());
        CHECK_EQ(status->state, TextureStreaming::TileState::Failed);
        CHECK_GE(manager.stats().timedOutJobs, 3ULL);
        CHECK_FALSE(loader.canceled.empty());
        CHECK(manager.validate());

        manager.notifyNetworkRecovered();
        manager.updateCamera(cameraAt(0.0));
        manager.update(0.02);
        loader.completePendingSuccess();

        status = manager.tileStatus(1);
        REQUIRE(status.has_value());
        CHECK_EQ(status->state, TextureStreaming::TileState::Ready);
        CHECK_EQ(manager.stats().completedLoads, 1ULL);
        CHECK(manager.validate());
    }

    TEST_CASE("duplicate and late completions are rejected without corrupting state")
    {
        TextureStreaming manager(ampleConfig());
        ManualLoader loader;
        installManualLoader(manager, loader);

        REQUIRE_EQ(manager.registerTile(gridTile(1, 0.0)), TextureStreaming::RegistrationStatus::Created);
        manager.updateCamera(cameraAt(0.0));
        manager.update(0.016);

        REQUIRE_FALSE(loader.pending.empty());
        const JobId jobId = loader.pending.front().jobId;

        CHECK_EQ(manager.completeLoad(jobId, true), TextureStreaming::CompletionStatus::Accepted);
        CHECK_EQ(manager.completeLoad(jobId, true), TextureStreaming::CompletionStatus::UnknownJob);
        CHECK_EQ(manager.completeLoad(999999, false), TextureStreaming::CompletionStatus::UnknownJob);

        const auto stats = manager.stats();
        CHECK_EQ(stats.rejectedCallbacks, 2ULL);
        CHECK_EQ(stats.completedLoads, 1ULL);
        CHECK(manager.validate());
    }

    TEST_CASE("tracked tile map is a hard bounded LRU registry")
    {
        Config config          = ampleConfig();
        config.maxTrackedTiles = 4;
        TextureStreaming manager(config);

        for (std::uint64_t id = 1; id <= 4; ++id)
            REQUIRE_EQ(manager.registerTile(gridTile(id, static_cast<double>(id) * 16.0)),
                       TextureStreaming::RegistrationStatus::Created);

        CHECK_EQ(manager.registerTile(gridTile(5, 80.0)), TextureStreaming::RegistrationStatus::Created);
        CHECK_EQ(manager.registerTile(gridTile(6, 96.0)), TextureStreaming::RegistrationStatus::Created);
        CHECK_LE(manager.stats().tileCount, 4ULL);

        TileSpec invalid;
        invalid.id = TextureStreaming::kInvalidTileId;
        CHECK_EQ(manager.registerTile(invalid), TextureStreaming::RegistrationStatus::InvalidSpec);
        CHECK(manager.validate());
    }

    TEST_CASE("concurrent completions and registrations keep accounting consistent")
    {
        Config completionConfig             = ampleConfig();
        completionConfig.maxTrackedTiles    = 10000;
        completionConfig.maxConcurrentLoads = 64;
        completionConfig.qualityBandCount   = 4;
        completionConfig.visibilityDistance = 1.0e9;
        completionConfig.unloadDistance     = 1.0e9;
        completionConfig.qualityBands       = {{
                  TextureStreaming::QualityBand{0, 1.0e9},
                  TextureStreaming::QualityBand{1, 1.0e9},
                  TextureStreaming::QualityBand{2, 1.0e9},
                  TextureStreaming::QualityBand{3, 1.0e9},
                  TextureStreaming::QualityBand{4, 0.0},
                  TextureStreaming::QualityBand{5, 0.0},
                  TextureStreaming::QualityBand{6, 0.0},
                  TextureStreaming::QualityBand{7, 0.0},
        }};

        {
            TextureStreaming manager(completionConfig);
            ManualLoader loader;
            installManualLoader(manager, loader);

            constexpr int tileCount = 16;
            for (int index = 0; index < tileCount; ++index)
                REQUIRE_EQ(manager.registerTile(gridTile(static_cast<std::uint64_t>(index + 1), index * 100.0)),
                           TextureStreaming::RegistrationStatus::Created);

            manager.updateCamera(cameraAt(0.0));
            manager.update(0.016);
            REQUIRE_EQ(loader.pending.size(), static_cast<std::size_t>(tileCount));

            std::vector<JobId> jobs;
            jobs.reserve(tileCount);
            for (const LoadRequest& request : loader.started)
                jobs.push_back(request.jobId);

            std::vector<std::thread> workers;
            std::atomic<int> completed{0};
            std::vector<TextureStreaming::CompletionStatus> completionResults(
                tileCount, TextureStreaming::CompletionStatus::UnknownJob);
            for (int threadIndex = 0; threadIndex < 8; ++threadIndex)
            {
                workers.emplace_back([&, threadIndex]() {
                    for (int index = threadIndex; index < tileCount; index += 8)
                    {
                        const auto slot         = static_cast<std::size_t>(index);
                        completionResults[slot] = manager.completeLoad(jobs[slot], true);
                        completed.fetch_add(1, std::memory_order_release);
                    }
                });
            }

            for (int query = 0; query < 200; ++query)
            {
                (void)manager.stats();
                (void)manager.tileStatus(static_cast<std::uint64_t>((query % tileCount) + 1));
                std::this_thread::yield();
            }

            for (std::thread& worker : workers)
                worker.join();

            CHECK_EQ(completed.load(), tileCount);
            for (int index = 0; index < tileCount; ++index)
                CHECK_EQ(completionResults[static_cast<std::size_t>(index)],
                         TextureStreaming::CompletionStatus::Accepted);
            const auto stats = manager.stats();
            CHECK_EQ(stats.completedLoads, tileCount);
            CHECK_EQ(stats.activeJobs, 0ULL);
            CHECK(manager.validate());
        }

        {
            TextureStreaming manager(ampleConfig());
            constexpr int threadCount    = 8;
            constexpr int tilesPerThread = 250;
            std::vector<std::thread> workers;
            std::atomic<int> registrationFailures{0};
            for (int threadIndex = 0; threadIndex < threadCount; ++threadIndex)
            {
                workers.emplace_back([&, threadIndex]() {
                    for (int index = 0; index < tilesPerThread; ++index)
                    {
                        TileSpec tile  = gridTile(static_cast<std::uint64_t>(threadIndex * tilesPerThread + index + 1),
                                                  static_cast<double>(threadIndex * tilesPerThread + index) * 16.0);
                        tile.tierBytes = {1024ULL};
                        if (manager.registerTile(tile) != TextureStreaming::RegistrationStatus::Created)
                            registrationFailures.fetch_add(1, std::memory_order_relaxed);
                    }
                });
            }
            for (std::thread& worker : workers)
                worker.join();

            CHECK_EQ(registrationFailures.load(), 0);
            CHECK_EQ(manager.stats().tileCount, static_cast<std::uint64_t>(threadCount * tilesPerThread));
            CHECK(manager.validate());
        }
    }

    TEST_CASE("one hour at 60 Hz on a rolling map stays bounded and miss-free")
    {
        Config config                 = ampleConfig();
        config.maxTrackedTiles        = 256;
        config.maxConcurrentLoads     = 16;
        config.vramBudgetBytes        = 64ULL * 1024 * 1024;
        config.prefetchHorizonSeconds = 1.0;
        config.unloadDistance         = 300.0;

        TextureStreaming manager(config);
        DirectLoader loader;
        installDirectLoader(manager, loader);

        constexpr int simulatedSeconds = 3600;
        constexpr int framesPerSecond  = 60;
        constexpr double dt            = 1.0 / framesPerSecond;

        for (int second = 1; second <= simulatedSeconds; ++second)
        {
            TileSpec tile;
            tile.id        = static_cast<std::uint64_t>(second);
            tile.centerX   = static_cast<double>(second) * 50.0;
            tile.centerZ   = 0.0;
            tile.radius    = 25.0;
            tile.key       = "soak-tile-" + std::to_string(second);
            tile.tierBytes = {1024ULL, 4096ULL, 16384ULL, 65536ULL};
            REQUIRE_EQ(manager.registerTile(tile), TextureStreaming::RegistrationStatus::Created);

            for (int frame = 1; frame <= framesPerSecond; ++frame)
            {
                const double progress = static_cast<double>(second - 1) + frame * dt;
                manager.updateCamera(cameraAt(progress * 50.0, 50.0));
                manager.update(dt);
            }

            if (second % 300 == 0)
            {
                std::vector<std::string> issues;
                CHECK(manager.validate(&issues));
                for (const std::string& issue : issues)
                    MESSAGE("soak invariant issue: ", issue);
            }
        }

        const auto stats = manager.stats();
        CHECK(std::abs(stats.timeSeconds - 3600.0) < 1e-6);
        CHECK_LE(stats.tileCount, static_cast<std::uint64_t>(config.maxTrackedTiles));
        CHECK_EQ(stats.activeJobs, 0ULL);
        CHECK_EQ(stats.failedLoads, 0ULL);
        CHECK_EQ(stats.deadlineMissSamples, 0ULL);
        CHECK_EQ(stats.deadlineMissSeconds, doctest::Approx(0.0));
        CHECK_LE(stats.residentBytes, config.vramBudgetBytes);
        CHECK_EQ(stats.registrationCalls, static_cast<std::uint64_t>(simulatedSeconds));
        CHECK_LE(manager.diagnostics().size(), TextureStreaming::kDiagnosticCapacity);
        CHECK(manager.validate());

        const auto current = manager.tileStatus(simulatedSeconds);
        REQUIRE(current.has_value());
        CHECK_EQ(current->state, TextureStreaming::TileState::Ready);
        CHECK_EQ(current->residentTier, 3U);
    }
}
