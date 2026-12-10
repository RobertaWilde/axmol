/****************************************************************************
Copyright (c) 2026 Axmol Contributors

https://axmol.dev/

SPDX-License-Identifier: MIT
****************************************************************************/

#pragma once

#include "axmol/platform/PlatformMacros.h"
#include "axmol/rhi/RHITypes.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ax::rhi
{

/**
 * @brief Resource categories used by the GPU memory ledger.
 *
 * Memory-bearing categories carry an estimated committed size. Object-only
 * categories count live RHI objects and help identify handle or pipeline growth.
 */
enum class GpuResourceKind : uint8_t
{
    SampledTexture = 0,
    ColorRenderTargetTexture,
    DepthStencilTexture,
    VertexBuffer,
    IndexBuffer,
    UniformBuffer,
    StorageBuffer,
    PixelPackBuffer,
    RenderTarget,
    GraphicsPipeline,
    ComputePipeline,
    Program,
    ShaderModule,
    DepthStencilState,
    VertexLayout,
    Other,
    Count
};

/**
 * @brief Cumulative and current counters for one resource category.
 */
struct AX_DLL GpuResourceCategoryStats
{
    uint64_t activeCount    = 0;
    uint64_t activeBytes    = 0;
    uint64_t createdCount   = 0;
    uint64_t destroyedCount = 0;
    uint64_t peakCount      = 0;
    uint64_t peakBytes      = 0;
    uint64_t baselineCount  = 0;
    uint64_t baselineBytes  = 0;
};

/**
 * @brief Immutable point-in-time copy of the GPU resource ledger.
 */
struct AX_DLL GpuResourceSnapshot
{
    std::array<GpuResourceCategoryStats, static_cast<size_t>(GpuResourceKind::Count)> categories{};

    uint64_t totalCount     = 0;
    uint64_t totalBytes     = 0;
    uint64_t baselineCount  = 0;
    uint64_t baselineBytes  = 0;
    uint64_t peakTotalBytes = 0;
    uint64_t peakTotalCount = 0;

    /**
     * @brief Returns true when live counters match the captured baseline.
     * @param toleranceBytes Allowed byte drift for allocator alignment.
     * @param toleranceCount Allowed object count drift.
     */
    bool atBaseline(uint64_t toleranceBytes = 0, uint64_t toleranceCount = 0) const noexcept;

    /**
     * @brief Finds the category with the largest positive byte growth.
     * @param growthBytes Receives the current-baseline byte delta.
     * @param growthCount Receives the current-baseline count delta.
     * @return The category with the largest byte growth, or Count when no growth exists.
     */
    GpuResourceKind dominantGrowth(uint64_t& growthBytes, uint64_t& growthCount) const noexcept;

    /**
     * @brief Formats a compact multi-line overlay string for the debug HUD.
     */
    std::string formatHud() const;

    /**
     * @brief Formats a detailed per-category report for logs and diagnostics.
     */
    std::string formatReport() const;
};

/**
 * @brief Point-in-time description of one active resource record.
 */
struct AX_DLL GpuResourceRecordInfo
{
    const void* resource = nullptr;
    GpuResourceKind kind = GpuResourceKind::Other;
    uint64_t bytes       = 0;
    uint64_t sequence    = 0;
    std::string label;
};

/**
 * @brief Process-local, thread-safe ledger for RHI resource lifetimes.
 *
 * The monitor records logical RHI resource sizes computed from descriptors.
 * Backend allocators may add alignment or driver overhead, but the category
 * trend and object lifetime pairing are deterministic and independent of the
 * selected graphics backend.
 */
class AX_DLL GpuResourceMonitor
{
public:
    /**
     * @brief Returns the process-wide monitor instance.
     */
    static GpuResourceMonitor& instance();

    /**
     * @brief Registers or refreshes a live resource record.
     *
     * Calling this for an existing resource updates its category and size
     * without incrementing the creation counter again.
     *
     * @param resource Stable owner pointer, usually the RHI object address.
     * @param kind Resource category.
     * @param bytes Estimated GPU memory in bytes.
     * @param label Optional diagnostic label; copied when non-empty.
     */
    void track(const void* resource, GpuResourceKind kind, uint64_t bytes = 0, std::string_view label = {});

    /**
     * @brief Updates the estimated size of an already tracked resource.
     * @param resource Stable owner pointer.
     * @param bytes New estimated size in bytes.
     */
    void updateBytes(const void* resource, uint64_t bytes);

    /**
     * @brief Removes a resource record and increments its destruction counter.
     * @param resource Stable owner pointer.
     */
    void untrack(const void* resource);

    /**
     * @brief Captures current live counters as the long-run recovery baseline.
     */
    void markBaseline();

    /**
     * @brief Clears all records, cumulative counters, peaks, and baseline.
     *
     * This is intended for unit tests and explicit engine reset paths.
     */
    void reset();

    /**
     * @brief Returns a consistent snapshot of all categories.
     */
    GpuResourceSnapshot snapshot() const;

    /**
     * @brief Returns active records sorted by estimated size descending.
     * @param maxCount Maximum number of records to return.
     */
    std::vector<GpuResourceRecordInfo> activeRecords(size_t maxCount = 64) const;

    /**
     * @brief Formats the largest active records for logs.
     * @param maxCount Maximum number of records to format.
     */
    std::string formatActiveRecords(size_t maxCount = 32) const;

    /**
     * @brief Validates internal map/category accounting.
     * @param issues Optional receiver for human-readable invariant violations.
     * @return True when the active map and aggregate counters agree.
     */
    bool validate(std::vector<std::string>* issues = nullptr) const;

private:
    struct Record
    {
        GpuResourceKind kind = GpuResourceKind::Other;
        uint64_t bytes       = 0;
        uint64_t sequence    = 0;
        std::string label;
    };

    void adjustActiveLocked(GpuResourceKind kind, int64_t countDelta, int64_t byteDelta);
    void refreshPeaksLocked();

    mutable std::mutex _mutex;
    std::unordered_map<const void*, Record> _records;
    std::array<GpuResourceCategoryStats, static_cast<size_t>(GpuResourceKind::Count)> _categories{};

    uint64_t _totalCount     = 0;
    uint64_t _totalBytes     = 0;
    uint64_t _baselineCount  = 0;
    uint64_t _baselineBytes  = 0;
    uint64_t _peakTotalBytes = 0;
    uint64_t _peakTotalCount = 0;
    uint64_t _nextSequence   = 0;
};

/**
 * @brief Returns the stable English name of a resource category.
 */
const char* toString(GpuResourceKind kind) noexcept;

/**
 * @brief Maps a texture descriptor to its memory category.
 */
GpuResourceKind classifyTexture(const TextureDesc& desc) noexcept;

/**
 * @brief Maps a buffer type to its memory category.
 */
GpuResourceKind classifyBuffer(BufferType type) noexcept;

/**
 * @brief Estimates resident texture bytes including mip levels, layers, and 3D depth.
 *
 * A mip level of zero means the backend derives the complete mip chain.
 */
uint64_t estimateTextureBytes(const TextureDesc& desc) noexcept;

}  // namespace ax::rhi
