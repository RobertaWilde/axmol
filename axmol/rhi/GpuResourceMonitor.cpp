/****************************************************************************
Copyright (c) 2026 Axmol Contributors

https://axmol.dev/

SPDX-License-Identifier: MIT
****************************************************************************/

#include "axmol/rhi/GpuResourceMonitor.h"

#include "axmol/rhi/RHIUtils.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <sstream>

namespace ax::rhi
{

namespace
{

constexpr uint64_t kKiB = 1024ULL;
constexpr uint64_t kMiB = 1024ULL * kKiB;
constexpr uint64_t kGiB = 1024ULL * kMiB;

void appendHumanBytes(std::string& out, uint64_t bytes)
{
    char buffer[32];
    if (bytes >= kGiB)
        std::snprintf(buffer, sizeof(buffer), "%.2fGiB", static_cast<double>(bytes) / static_cast<double>(kGiB));
    else if (bytes >= kMiB)
        std::snprintf(buffer, sizeof(buffer), "%.2fMiB", static_cast<double>(bytes) / static_cast<double>(kMiB));
    else if (bytes >= kKiB)
        std::snprintf(buffer, sizeof(buffer), "%.2fKiB", static_cast<double>(bytes) / static_cast<double>(kKiB));
    else
        std::snprintf(buffer, sizeof(buffer), "%lluB", static_cast<unsigned long long>(bytes));
    out += buffer;
}

const char* shortName(GpuResourceKind kind) noexcept
{
    switch (kind)
    {
    case GpuResourceKind::SampledTexture:
        return "Tex";
    case GpuResourceKind::ColorRenderTargetTexture:
        return "ColorRT";
    case GpuResourceKind::DepthStencilTexture:
        return "DepthRT";
    case GpuResourceKind::VertexBuffer:
        return "VB";
    case GpuResourceKind::IndexBuffer:
        return "IB";
    case GpuResourceKind::UniformBuffer:
        return "UB";
    case GpuResourceKind::StorageBuffer:
        return "SB";
    case GpuResourceKind::PixelPackBuffer:
        return "PB";
    case GpuResourceKind::RenderTarget:
        return "RTObj";
    case GpuResourceKind::GraphicsPipeline:
        return "GfxPSO";
    case GpuResourceKind::ComputePipeline:
        return "CmpPSO";
    case GpuResourceKind::Program:
        return "Program";
    case GpuResourceKind::ShaderModule:
        return "Shader";
    case GpuResourceKind::DepthStencilState:
        return "DSState";
    case GpuResourceKind::VertexLayout:
        return "VLayout";
    case GpuResourceKind::Other:
        return "Other";
    case GpuResourceKind::Count:
        return "Count";
    }
    return "Unknown";
}

void appendSignedHumanBytes(std::string& out, int64_t delta)
{
    out += delta >= 0 ? '+' : '-';
    appendHumanBytes(out, static_cast<uint64_t>(std::llabs(delta)));
}

}  // namespace

const char* toString(GpuResourceKind kind) noexcept
{
    switch (kind)
    {
    case GpuResourceKind::SampledTexture:
        return "SampledTexture";
    case GpuResourceKind::ColorRenderTargetTexture:
        return "ColorRenderTargetTexture";
    case GpuResourceKind::DepthStencilTexture:
        return "DepthStencilTexture";
    case GpuResourceKind::VertexBuffer:
        return "VertexBuffer";
    case GpuResourceKind::IndexBuffer:
        return "IndexBuffer";
    case GpuResourceKind::UniformBuffer:
        return "UniformBuffer";
    case GpuResourceKind::StorageBuffer:
        return "StorageBuffer";
    case GpuResourceKind::PixelPackBuffer:
        return "PixelPackBuffer";
    case GpuResourceKind::RenderTarget:
        return "RenderTarget";
    case GpuResourceKind::GraphicsPipeline:
        return "GraphicsPipeline";
    case GpuResourceKind::ComputePipeline:
        return "ComputePipeline";
    case GpuResourceKind::Program:
        return "Program";
    case GpuResourceKind::ShaderModule:
        return "ShaderModule";
    case GpuResourceKind::DepthStencilState:
        return "DepthStencilState";
    case GpuResourceKind::VertexLayout:
        return "VertexLayout";
    case GpuResourceKind::Other:
        return "Other";
    case GpuResourceKind::Count:
        return "Count";
    }
    return "Unknown";
}

GpuResourceKind classifyTexture(const TextureDesc& desc) noexcept
{
    if (desc.pixelFormat == PixelFormat::D24S8)
        return GpuResourceKind::DepthStencilTexture;
    if (desc.textureUsage == TextureUsage::RENDER_TARGET)
        return GpuResourceKind::ColorRenderTargetTexture;
    return GpuResourceKind::SampledTexture;
}

GpuResourceKind classifyBuffer(BufferType type) noexcept
{
    switch (type)
    {
    case BufferType::ELEMENT_ARRAY_BUFFER:
        return GpuResourceKind::IndexBuffer;
    case BufferType::UNIFORM_BUFFER:
        return GpuResourceKind::UniformBuffer;
    case BufferType::STORAGE_BUFFER:
        return GpuResourceKind::StorageBuffer;
    case BufferType::PIXEL_PACK_BUFFER:
        return GpuResourceKind::PixelPackBuffer;
    case BufferType::ARRAY_BUFFER:
    default:
        return GpuResourceKind::VertexBuffer;
    }
}

uint64_t estimateTextureBytes(const TextureDesc& desc) noexcept
{
    const uint32_t mipLevels = desc.mipLevels == 0 ? RHIUtils::computeMipLevels(desc.width, desc.height)
                                                   : static_cast<uint32_t>(desc.mipLevels);
    const uint32_t arrayLayers =
        desc.textureType == TextureType::TEXTURE_CUBE ? 6u : std::max(1u, static_cast<uint32_t>(desc.arraySize));

    uint64_t totalBytes = 0;
    for (uint32_t level = 0; level < mipLevels; ++level)
    {
        const uint32_t width  = std::max(1u, static_cast<uint32_t>(desc.width) >> level);
        const uint32_t height = std::max(1u, static_cast<uint32_t>(desc.height) >> level);
        const uint32_t depth =
            desc.textureType == TextureType::TEXTURE_3D ? std::max(1u, static_cast<uint32_t>(desc.depth) >> level) : 1u;

        const uint64_t sliceBytes = RHIUtils::computeDataSize(desc.pixelFormat, width, height);
        const uint64_t levelBytes = sliceBytes * static_cast<uint64_t>(depth) * static_cast<uint64_t>(arrayLayers);

        if (levelBytes > std::numeric_limits<uint64_t>::max() - totalBytes)
            return std::numeric_limits<uint64_t>::max();
        totalBytes += levelBytes;
    }
    return totalBytes;
}

bool GpuResourceSnapshot::atBaseline(uint64_t toleranceBytes, uint64_t toleranceCount) const noexcept
{
    if (totalCount + toleranceCount < baselineCount || baselineCount + toleranceCount < totalCount)
        return false;
    if (totalBytes + toleranceBytes < baselineBytes || baselineBytes + toleranceBytes < totalBytes)
        return false;
    return true;
}

GpuResourceKind GpuResourceSnapshot::dominantGrowth(uint64_t& growthBytes, uint64_t& growthCount) const noexcept
{
    growthBytes              = 0;
    growthCount              = 0;
    GpuResourceKind dominant = GpuResourceKind::Count;

    for (size_t index = 0; index < static_cast<size_t>(GpuResourceKind::Count); ++index)
    {
        const auto& category = categories[index];
        const uint64_t bytesGrowth =
            category.activeBytes > category.baselineBytes ? category.activeBytes - category.baselineBytes : 0;
        const uint64_t countGrowth =
            category.activeCount > category.baselineCount ? category.activeCount - category.baselineCount : 0;

        if (bytesGrowth > growthBytes || (bytesGrowth == growthBytes && countGrowth > growthCount))
        {
            growthBytes = bytesGrowth;
            growthCount = countGrowth;
            dominant    = static_cast<GpuResourceKind>(index);
        }
    }
    return dominant;
}

std::string GpuResourceSnapshot::formatHud() const
{
    uint64_t growthBytes = 0;
    uint64_t growthCount = 0;
    const auto dominant  = dominantGrowth(growthBytes, growthCount);

    std::string hud;
    hud.reserve(256);
    hud += "GPU RHI ";
    appendHumanBytes(hud, totalBytes);
    hud += " / base ";
    appendHumanBytes(hud, baselineBytes);
    hud += " / peak ";
    appendHumanBytes(hud, peakTotalBytes);
    hud += '\n';

    bool first = true;
    for (size_t index = 0; index < static_cast<size_t>(GpuResourceKind::Count); ++index)
    {
        const auto& category = categories[index];
        if (category.activeCount == 0 && category.activeBytes == 0)
            continue;
        if (!first)
            hud += "  ";
        first = false;
        hud += shortName(static_cast<GpuResourceKind>(index));
        hud += ' ';
        appendHumanBytes(hud, category.activeBytes);
        hud += '/';
        hud += std::to_string(category.activeCount);
    }

    hud += '\n';
    if (dominant == GpuResourceKind::Count)
    {
        hud += "Resource state: baseline";
    }
    else
    {
        hud += "Growth: ";
        hud += toString(dominant);
        hud += ' ';
        appendSignedHumanBytes(hud, static_cast<int64_t>(growthBytes));
        hud += " / +";
        hud += std::to_string(growthCount);
        hud += " objects";
    }
    return hud;
}

GpuResourceMonitor& GpuResourceMonitor::instance()
{
    static GpuResourceMonitor monitor;
    return monitor;
}

void GpuResourceMonitor::adjustActiveLocked(GpuResourceKind kind, int64_t countDelta, int64_t byteDelta)
{
    auto& category = _categories[static_cast<size_t>(kind)];

    if (countDelta >= 0)
        category.activeCount += static_cast<uint64_t>(countDelta);
    else
        category.activeCount -= static_cast<uint64_t>(-countDelta);

    if (byteDelta >= 0)
        category.activeBytes += static_cast<uint64_t>(byteDelta);
    else
        category.activeBytes -= static_cast<uint64_t>(-byteDelta);

    if (countDelta > 0)
    {
        category.peakCount = std::max(category.peakCount, category.activeCount);
        _peakTotalCount    = std::max(_peakTotalCount, _totalCount + static_cast<uint64_t>(countDelta));
    }
    if (byteDelta > 0)
    {
        category.peakBytes = std::max(category.peakBytes, category.activeBytes);
        _peakTotalBytes    = std::max(_peakTotalBytes, _totalBytes + static_cast<uint64_t>(byteDelta));
    }
}

void GpuResourceMonitor::refreshPeaksLocked()
{
    for (auto& category : _categories)
    {
        category.peakCount = std::max(category.peakCount, category.activeCount);
        category.peakBytes = std::max(category.peakBytes, category.activeBytes);
    }
    _peakTotalCount = std::max(_peakTotalCount, _totalCount);
    _peakTotalBytes = std::max(_peakTotalBytes, _totalBytes);
}

void GpuResourceMonitor::track(const void* resource, GpuResourceKind kind, uint64_t bytes, std::string_view label)
{
    if (resource == nullptr || kind == GpuResourceKind::Count)
        return;

    std::lock_guard<std::mutex> lock(_mutex);
    auto it = _records.find(resource);
    if (it == _records.end())
    {
        Record record;
        record.kind     = kind;
        record.bytes    = bytes;
        record.sequence = ++_nextSequence;
        record.label    = label;
        _records.emplace(resource, record);

        ++_totalCount;
        _totalBytes += bytes;
        auto& category = _categories[static_cast<size_t>(kind)];
        ++category.activeCount;
        category.activeBytes += bytes;
        ++category.createdCount;
        category.peakCount = std::max(category.peakCount, category.activeCount);
        category.peakBytes = std::max(category.peakBytes, category.activeBytes);
        _peakTotalCount    = std::max(_peakTotalCount, _totalCount);
        _peakTotalBytes    = std::max(_peakTotalBytes, _totalBytes);
        return;
    }

    Record& record = it->second;
    if (record.kind != kind)
    {
        const uint64_t oldBytes = record.bytes;
        adjustActiveLocked(record.kind, -1, -static_cast<int64_t>(record.bytes));
        record.kind = kind;
        adjustActiveLocked(kind, 1, static_cast<int64_t>(bytes));
        _totalBytes = _totalBytes - oldBytes + bytes;
        record.bytes = bytes;
        refreshPeaksLocked();
    }
    else if (record.bytes != bytes)
    {
        const int64_t byteDelta = static_cast<int64_t>(bytes) - static_cast<int64_t>(record.bytes);
        _totalBytes             = static_cast<uint64_t>(static_cast<int64_t>(_totalBytes) + byteDelta);
        auto& category          = _categories[static_cast<size_t>(kind)];
        category.activeBytes    = static_cast<uint64_t>(static_cast<int64_t>(category.activeBytes) + byteDelta);
        refreshPeaksLocked();
    }
    if (!label.empty())
        record.label = label;
}

void GpuResourceMonitor::updateBytes(const void* resource, uint64_t bytes)
{
    if (resource == nullptr)
        return;
    std::lock_guard<std::mutex> lock(_mutex);
    auto it = _records.find(resource);
    if (it == _records.end())
        return;

    Record& record          = it->second;
    const int64_t byteDelta = static_cast<int64_t>(bytes) - static_cast<int64_t>(record.bytes);
    if (byteDelta == 0)
        return;

    record.bytes         = bytes;
    _totalBytes          = static_cast<uint64_t>(static_cast<int64_t>(_totalBytes) + byteDelta);
    auto& category       = _categories[static_cast<size_t>(record.kind)];
    category.activeBytes = static_cast<uint64_t>(static_cast<int64_t>(category.activeBytes) + byteDelta);
    refreshPeaksLocked();
}

void GpuResourceMonitor::untrack(const void* resource)
{
    if (resource == nullptr)
        return;

    std::lock_guard<std::mutex> lock(_mutex);
    auto it = _records.find(resource);
    if (it == _records.end())
        return;

    const Record record = std::move(it->second);
    _records.erase(it);

    --_totalCount;
    _totalBytes -= record.bytes;
    auto& category = _categories[static_cast<size_t>(record.kind)];
    --category.activeCount;
    category.activeBytes -= record.bytes;
    ++category.destroyedCount;
}

void GpuResourceMonitor::markBaseline()
{
    std::lock_guard<std::mutex> lock(_mutex);
    _baselineCount = _totalCount;
    _baselineBytes = _totalBytes;
    for (auto& category : _categories)
    {
        category.baselineCount = category.activeCount;
        category.baselineBytes = category.activeBytes;
    }
}

void GpuResourceMonitor::reset()
{
    std::lock_guard<std::mutex> lock(_mutex);
    _records.clear();
    _categories.fill(GpuResourceCategoryStats{});
    _totalCount     = 0;
    _totalBytes     = 0;
    _baselineCount  = 0;
    _baselineBytes  = 0;
    _peakTotalBytes = 0;
    _peakTotalCount = 0;
    _nextSequence   = 0;
}

GpuResourceSnapshot GpuResourceMonitor::snapshot() const
{
    std::lock_guard<std::mutex> lock(_mutex);
    GpuResourceSnapshot result;
    result.categories     = _categories;
    result.totalCount     = _totalCount;
    result.totalBytes     = _totalBytes;
    result.baselineCount  = _baselineCount;
    result.baselineBytes  = _baselineBytes;
    result.peakTotalBytes = _peakTotalBytes;
    result.peakTotalCount = _peakTotalCount;
    return result;
}

std::vector<GpuResourceRecordInfo> GpuResourceMonitor::activeRecords(size_t maxCount) const
{
    std::lock_guard<std::mutex> lock(_mutex);

    std::vector<GpuResourceRecordInfo> records;
    records.reserve(_records.size());
    for (const auto& [resource, record] : _records)
    {
        records.push_back(GpuResourceRecordInfo{resource, record.kind, record.bytes, record.sequence, record.label});
    }

    std::sort(records.begin(), records.end(), [](const GpuResourceRecordInfo& lhs, const GpuResourceRecordInfo& rhs) {
        if (lhs.bytes != rhs.bytes)
            return lhs.bytes > rhs.bytes;
        return lhs.sequence < rhs.sequence;
    });

    if (records.size() > maxCount)
        records.resize(maxCount);
    return records;
}

std::string GpuResourceMonitor::formatActiveRecords(size_t maxCount) const
{
    const auto records = activeRecords(maxCount);
    std::string report;
    report.reserve(records.size() * 96);
    report += "Active GPU resources (largest first):\n";

    char pointer[32];
    for (const auto& record : records)
    {
        std::snprintf(pointer, sizeof(pointer), "%p", record.resource);
        report += "  ";
        report += toString(record.kind);
        report += "  ";
        report += pointer;
        report += "  ";
        appendHumanBytes(report, record.bytes);
        report += "  seq=";
        report += std::to_string(record.sequence);
        if (!record.label.empty())
        {
            report += "  label=";
            report += record.label;
        }
        report.push_back('\n');
    }
    return report;
}

bool GpuResourceMonitor::validate(std::vector<std::string>* issues) const
{
    std::lock_guard<std::mutex> lock(_mutex);
    uint64_t mapCount = 0;
    uint64_t mapBytes = 0;
    std::array<uint64_t, static_cast<size_t>(GpuResourceKind::Count)> categoryCounts{};
    std::array<uint64_t, static_cast<size_t>(GpuResourceKind::Count)> categoryBytes{};

    for (const auto& [resource, record] : _records)
    {
        (void)resource;
        ++mapCount;
        mapBytes += record.bytes;
        categoryCounts[static_cast<size_t>(record.kind)]++;
        categoryBytes[static_cast<size_t>(record.kind)] += record.bytes;
    }

    bool valid = mapCount == _totalCount && mapBytes == _totalBytes;
    for (size_t index = 0; index < static_cast<size_t>(GpuResourceKind::Count); ++index)
    {
        const auto& category = _categories[index];
        if (category.activeCount != categoryCounts[index] || category.activeBytes != categoryBytes[index])
        {
            valid = false;
            if (issues)
            {
                issues->emplace_back(std::string("category ") + toString(static_cast<GpuResourceKind>(index)) +
                                     " aggregate mismatch");
            }
        }
    }
    if (!valid && issues && issues->empty())
        issues->emplace_back("resource map and aggregate counters mismatch");
    return valid;
}

std::string GpuResourceSnapshot::formatReport() const
{
    std::string report;
    report.reserve(1024);
    report += "GPU resource ledger: ";
    report += std::to_string(totalCount);
    report += " objects, ";
    appendHumanBytes(report, totalBytes);
    report += "; baseline ";
    report += std::to_string(baselineCount);
    report += " objects / ";
    appendHumanBytes(report, baselineBytes);
    report += "; peak ";
    report += std::to_string(peakTotalCount);
    report += " objects / ";
    appendHumanBytes(report, peakTotalBytes);
    report.push_back('\n');

    char line[256];
    for (size_t index = 0; index < static_cast<size_t>(GpuResourceKind::Count); ++index)
    {
        const auto& category = categories[index];
        if (category.activeCount == 0 && category.activeBytes == 0 && category.createdCount == 0)
            continue;

        std::string bytes;
        appendHumanBytes(bytes, category.activeBytes);
        std::string baseline;
        appendHumanBytes(baseline, category.baselineBytes);
        std::string peak;
        appendHumanBytes(peak, category.peakBytes);

        std::snprintf(line, sizeof(line),
                      "  %-28s active=%6llu (%10s) baseline=%6llu (%10s) peak=%6llu (%10s) "
                      "created=%llu destroyed=%llu\n",
                      toString(static_cast<GpuResourceKind>(index)),
                      static_cast<unsigned long long>(category.activeCount), bytes.c_str(),
                      static_cast<unsigned long long>(category.baselineCount), baseline.c_str(),
                      static_cast<unsigned long long>(category.peakCount), peak.c_str(),
                      static_cast<unsigned long long>(category.createdCount),
                      static_cast<unsigned long long>(category.destroyedCount));
        report += line;
    }
    return report;
}

}  // namespace ax::rhi
