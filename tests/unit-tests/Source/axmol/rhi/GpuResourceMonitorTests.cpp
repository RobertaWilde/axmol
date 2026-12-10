/****************************************************************************
Copyright (c) 2026 Axmol Contributors

https://axmol.dev/

SPDX-License-Identifier: MIT
****************************************************************************/

#include <doctest.h>

#include <atomic>
#include <string>
#include <thread>
#include <vector>

#include "axmol/rhi/GpuResourceMonitor.h"

using namespace ax::rhi;

namespace
{

GpuResourceSnapshot freshSnapshot()
{
    GpuResourceMonitor::instance().reset();
    return GpuResourceMonitor::instance().snapshot();
}

int kindValue(GpuResourceKind kind)
{
    return static_cast<int>(kind);
}

}  // namespace

TEST_SUITE("rhi/GpuResourceMonitor")
{
    TEST_CASE("classifies texture descriptors and estimates complete resource size")
    {
        TextureDesc sampled{};
        sampled.width       = 4;
        sampled.height      = 4;
        sampled.mipLevels   = 1;
        sampled.pixelFormat = PixelFormat::RGBA8;
        CHECK_EQ(kindValue(classifyTexture(sampled)), kindValue(GpuResourceKind::SampledTexture));
        CHECK_EQ(estimateTextureBytes(sampled), 64ULL);

        TextureDesc mipChain = sampled;
        mipChain.mipLevels   = 0;
        CHECK_EQ(estimateTextureBytes(mipChain), 84ULL);

        TextureDesc colorTarget  = sampled;
        colorTarget.textureUsage = TextureUsage::RENDER_TARGET;
        CHECK_EQ(kindValue(classifyTexture(colorTarget)), kindValue(GpuResourceKind::ColorRenderTargetTexture));
        CHECK_EQ(estimateTextureBytes(colorTarget), 64ULL);

        TextureDesc depthTarget  = sampled;
        depthTarget.pixelFormat  = PixelFormat::D24S8;
        depthTarget.textureUsage = TextureUsage::RENDER_TARGET;
        CHECK_EQ(kindValue(classifyTexture(depthTarget)), kindValue(GpuResourceKind::DepthStencilTexture));
        CHECK_EQ(estimateTextureBytes(depthTarget), 64ULL);

        TextureDesc cube = sampled;
        cube.textureType = TextureType::TEXTURE_CUBE;
        cube.width       = 2;
        cube.height      = 2;
        CHECK_EQ(estimateTextureBytes(cube), 96ULL);

        TextureDesc volume = sampled;
        volume.textureType = TextureType::TEXTURE_3D;
        volume.width       = 2;
        volume.height      = 2;
        volume.depth       = 2;
        CHECK_EQ(estimateTextureBytes(volume), 32ULL);

        CHECK_EQ(kindValue(classifyBuffer(BufferType::ARRAY_BUFFER)), kindValue(GpuResourceKind::VertexBuffer));
        CHECK_EQ(kindValue(classifyBuffer(BufferType::ELEMENT_ARRAY_BUFFER)), kindValue(GpuResourceKind::IndexBuffer));
        CHECK_EQ(kindValue(classifyBuffer(BufferType::UNIFORM_BUFFER)), kindValue(GpuResourceKind::UniformBuffer));
        CHECK_EQ(kindValue(classifyBuffer(BufferType::STORAGE_BUFFER)), kindValue(GpuResourceKind::StorageBuffer));
        CHECK_EQ(kindValue(classifyBuffer(BufferType::PIXEL_PACK_BUFFER)), kindValue(GpuResourceKind::PixelPackBuffer));
    }

    TEST_CASE("tracks category totals and returns to baseline after release")
    {
        freshSnapshot();
        auto& monitor = GpuResourceMonitor::instance();

        char textureSlot = 0;
        char bufferSlot  = 0;
        char targetSlot  = 0;

        monitor.track(&textureSlot, GpuResourceKind::SampledTexture, 100);
        monitor.track(&bufferSlot, GpuResourceKind::VertexBuffer, 200);

        auto initial = monitor.snapshot();
        CHECK_EQ(initial.totalCount, 2U);
        CHECK_EQ(initial.totalBytes, 300ULL);
        CHECK_EQ(initial.categories[static_cast<size_t>(GpuResourceKind::SampledTexture)].activeBytes, 100ULL);
        CHECK_EQ(initial.categories[static_cast<size_t>(GpuResourceKind::VertexBuffer)].activeCount, 1U);

        monitor.markBaseline();

        monitor.track(&targetSlot, GpuResourceKind::ColorRenderTargetTexture, 500);
        auto grown = monitor.snapshot();
        CHECK_EQ(grown.totalBytes, 800ULL);
        CHECK_FALSE(grown.atBaseline());

        uint64_t growthBytes = 0;
        uint64_t growthCount = 0;
        CHECK_EQ(kindValue(grown.dominantGrowth(growthBytes, growthCount)),
                 kindValue(GpuResourceKind::ColorRenderTargetTexture));
        CHECK_EQ(growthBytes, 500ULL);
        CHECK_EQ(growthCount, 1U);

        monitor.untrack(&targetSlot);
        auto recovered = monitor.snapshot();
        CHECK(recovered.atBaseline());
        CHECK_EQ(recovered.totalCount, 2U);
        CHECK_EQ(recovered.totalBytes, 300ULL);

        monitor.updateBytes(&textureSlot, 120);
        auto updated = monitor.snapshot();
        CHECK_EQ(updated.totalBytes, 320ULL);
        CHECK_EQ(updated.categories[static_cast<size_t>(GpuResourceKind::SampledTexture)].activeBytes, 120ULL);

        monitor.untrack(&textureSlot);
        monitor.untrack(&bufferSlot);
        auto empty = monitor.snapshot();
        CHECK_EQ(empty.totalCount, 0U);
        CHECK_EQ(empty.totalBytes, 0ULL);
        CHECK(monitor.validate());
    }

    TEST_CASE("pairs creation and destruction counters and reports resource types")
    {
        freshSnapshot();
        auto& monitor = GpuResourceMonitor::instance();

        char resource = 0;
        monitor.track(&resource, GpuResourceKind::DepthStencilTexture, 4096, "depth");
        monitor.untrack(&resource);
        monitor.untrack(&resource);
        monitor.untrack(nullptr);

        const auto snapshot  = monitor.snapshot();
        const auto& category = snapshot.categories[static_cast<size_t>(GpuResourceKind::DepthStencilTexture)];
        CHECK_EQ(category.createdCount, 1U);
        CHECK_EQ(category.destroyedCount, 1U);
        CHECK_EQ(category.activeCount, 0U);
        CHECK_EQ(category.activeBytes, 0ULL);
        CHECK(monitor.validate());

        const std::string report = snapshot.formatReport();
        CHECK(report.find("DepthStencilTexture") != std::string::npos);
        CHECK(report.find("created=1") != std::string::npos);
        CHECK(report.find("destroyed=1") != std::string::npos);

        const std::string hud = snapshot.formatHud();
        CHECK(hud.find("GPU RHI") != std::string::npos);
        CHECK(hud.find("Resource state: baseline") != std::string::npos);
    }

    TEST_CASE("soak cycles keep ledger at baseline")
    {
        freshSnapshot();
        auto& monitor = GpuResourceMonitor::instance();
        monitor.markBaseline();

        char textureSlot         = 0;
        char bufferSlot          = 0;
        constexpr int cycleCount = 2000;

        for (int cycle = 0; cycle < cycleCount; ++cycle)
        {
            monitor.track(&textureSlot, GpuResourceKind::SampledTexture, 4096);
            monitor.track(&bufferSlot, GpuResourceKind::IndexBuffer, 128);
            monitor.untrack(&textureSlot);
            monitor.untrack(&bufferSlot);
        }

        const auto snapshot = monitor.snapshot();
        CHECK(snapshot.atBaseline());
        CHECK_EQ(snapshot.totalCount, 0U);
        CHECK_EQ(snapshot.totalBytes, 0ULL);

        const auto& textures = snapshot.categories[static_cast<size_t>(GpuResourceKind::SampledTexture)];
        const auto& indices  = snapshot.categories[static_cast<size_t>(GpuResourceKind::IndexBuffer)];
        CHECK_EQ(textures.createdCount, static_cast<uint64_t>(cycleCount));
        CHECK_EQ(textures.destroyedCount, static_cast<uint64_t>(cycleCount));
        CHECK_EQ(indices.createdCount, static_cast<uint64_t>(cycleCount));
        CHECK_EQ(indices.destroyedCount, static_cast<uint64_t>(cycleCount));
        CHECK(monitor.validate());
    }

    TEST_CASE("exposes largest active records with labels")
    {
        freshSnapshot();
        auto& monitor = GpuResourceMonitor::instance();

        char small = 0;
        char large = 0;
        monitor.track(&small, GpuResourceKind::SampledTexture, 16, "small-texture");
        monitor.track(&large, GpuResourceKind::ColorRenderTargetTexture, 4096, "large-render-target");

        const auto records = monitor.activeRecords(10);
        REQUIRE_EQ(records.size(), 2U);
        CHECK_EQ(records[0].resource, static_cast<const void*>(&large));
        CHECK_EQ(records[0].bytes, 4096ULL);
        CHECK_EQ(kindValue(records[0].kind), kindValue(GpuResourceKind::ColorRenderTargetTexture));
        CHECK_EQ(records[1].resource, static_cast<const void*>(&small));

        const std::string details = monitor.formatActiveRecords(10);
        CHECK(details.find("ColorRenderTargetTexture") != std::string::npos);
        CHECK(details.find("large-render-target") != std::string::npos);
        CHECK(details.find("small-texture") != std::string::npos);

        monitor.untrack(&small);
        monitor.untrack(&large);
    }

    TEST_CASE("concurrent lifetime updates remain consistent")
    {
        freshSnapshot();
        auto& monitor                  = GpuResourceMonitor::instance();
        constexpr int threadCount      = 8;
        constexpr int recordsPerThread = 250;

        std::vector<std::thread> threads;
        threads.reserve(threadCount);
        std::atomic<int> completed{0};

        for (int threadIndex = 0; threadIndex < threadCount; ++threadIndex)
        {
            threads.emplace_back([&monitor, &completed, threadIndex]() {
                std::vector<char> slots(recordsPerThread);
                for (int index = 0; index < recordsPerThread; ++index)
                {
                    const void* key = slots.data() + index;
                    monitor.track(key,
                                  static_cast<GpuResourceKind>(threadIndex % static_cast<int>(GpuResourceKind::Count)),
                                  static_cast<uint64_t>(index + 1));
                    monitor.updateBytes(key, static_cast<uint64_t>(index + 2));
                    monitor.untrack(key);
                }
                completed.fetch_add(1, std::memory_order_release);
            });
        }

        for (auto& thread : threads)
            thread.join();

        CHECK_EQ(completed.load(), threadCount);
        const auto snapshot = monitor.snapshot();
        CHECK_EQ(snapshot.totalCount, 0U);
        CHECK_EQ(snapshot.totalBytes, 0ULL);
        CHECK(monitor.validate());
    }
}
