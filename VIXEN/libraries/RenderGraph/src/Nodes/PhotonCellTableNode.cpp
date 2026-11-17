// Copyright (C) 2025 Lior Yanai (eLiorg). Licensed under the MIT License.

#include "Nodes/PhotonCellTableNode.h"

#include "Nodes/PhotonCellParamsConfigNode.h"
#include "Core/NodeRegistration.h"
#include "Logger.h"
#include "VulkanDevice.h"

#include "PhotonCells.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace Vixen::RenderGraph {

using namespace Vixen::Vulkan::Resources;
using namespace Vixen::SVO::PhotonCells;


PhotonCellTableNode::PhotonCellTableNode(const std::string& instanceName, NodeType* nodeType)
    : StorageBufferNode(instanceName, nodeType) {
    SetParameter(StorageBufferNodeConfig::PARAM_SIZE_BYTES, kTableBytes);
}

void PhotonCellTableNode::RunDiagnostic(StorageBufferNode& hitRecords,
                                        const PhotonCellParamsConfigNode& params,
                                        VulkanDevice* device,
                                        Logger* logger,
                                        uint64_t sampleFrame) const {
    if (!device || !logger) return;
    vkDeviceWaitIdle(device->device);

    const uint32_t generation = params.GenerationForDiagnostic(sampleFrame);
    std::unordered_map<uint64_t, uint32_t> gpuCounts;
    std::unordered_map<uint64_t, std::array<int32_t, 3>> gpuSums;
    uint32_t gpuOccupied = 0;
    uint32_t gpuTotal = 0;
    if (void* mapped = MapForReadback(device)) {
        const auto* words = reinterpret_cast<const uint32_t*>(mapped);
        for (uint32_t slot = 0; slot < kCapacity; ++slot) {
            const size_t base = static_cast<size_t>(slot) * kEntryWords;
            const uint32_t keyLo = words[base + 0];
            const uint32_t keyHi = words[base + 1];
            const uint32_t storedGeneration = keyHi & kGenerationMask;
            if ((keyLo & kKeyTagBit) == 0u || storedGeneration != generation ||
                storedGeneration == kTransientGeneration) continue;
            const uint64_t key = (static_cast<uint64_t>(keyHi & ~kGenerationMask) << 32u) | keyLo;
            ++gpuOccupied;
            gpuCounts[key] += words[base + 2];
            gpuTotal += words[base + 2];
            auto& sums = gpuSums[key];
            for (uint32_t channel = 0; channel < 3; ++channel) {
                int32_t value = 0;
                std::memcpy(&value, &words[base + 3 + channel], sizeof(value));
                sums[channel] += value;
            }
        }
        UnmapReadback(device);
    }

    std::unordered_map<uint64_t, uint32_t> cpuCounts;
    uint32_t cpuTotal = 0;
    constexpr size_t kHitRecordBytes = 64u;
    const float primaryCoef = params.PrimaryCoef();
    if (void* mapped = hitRecords.MapForReadback(device)) {
        const auto* bytes = reinterpret_cast<const uint8_t*>(mapped);
        const size_t recordCount = static_cast<size_t>(hitRecords.GetSizeBytes()) /
                                   kHitRecordBytes;
        for (size_t index = 0; index < recordCount; ++index) {
            const uint8_t* record = bytes + index * kHitRecordBytes;
            uint32_t flags = 0;
            float hitT = 0.0f;
            glm::vec3 worldPos{0.0f};
            std::memcpy(&flags, record + 44, sizeof(flags));
            if ((flags & 0x1u) == 0u || (flags & 0x4u) != 0u) continue;
            std::memcpy(&hitT, record + 28, sizeof(hitT));
            std::memcpy(&worldPos, record + 32, sizeof(worldPos));
            const CellKey cell = MakeCellKey(worldPos, hitT * primaryCoef +
                                                       params.PrimaryBias(),
                                              params.CellSize0());
            const uint32_t keyLo = PackCellKeyLo(cell.cell);
            const uint32_t keyHiBase = PackCellKeyHiBase(kAnchorId, cell.level);
            if (keyLo == 0u) continue;
            const uint64_t key = (static_cast<uint64_t>(keyHiBase) << 32u) | keyLo;
            ++cpuCounts[key];
            ++cpuTotal;
        }
        hitRecords.UnmapReadback(device);
    }

    uint32_t mismatchedKeys = 0;
    for (const auto& [key, expected] : cpuCounts) {
        const auto it = gpuCounts.find(key);
        if (it == gpuCounts.end() || it->second != expected) ++mismatchedKeys;
    }
    for (const auto& [key, actual] : gpuCounts) {
        if (!cpuCounts.contains(key) && actual != 0u) ++mismatchedKeys;
    }
    logger->Info("[PhotonCellDiag]" +
                 std::string(sampleFrame == 0 ? " frame=shutdown" :
                             " frame=" + std::to_string(sampleFrame)) +
                 " generation=" + std::to_string(generation) +
                 " GPU: occupied=" + std::to_string(gpuOccupied) +
                 " deposits=" + std::to_string(gpuTotal) +
                 " CPU: keys=" + std::to_string(cpuCounts.size()) +
                 " deposits=" + std::to_string(cpuTotal) +
                 " mismatchedKeys=" + std::to_string(mismatchedKeys));
    for (const auto& [key, sums] : gpuSums) {
        const uint32_t count = gpuCounts[key];
        if (count == 0u) continue;
        char keyText[9]{};
        std::snprintf(keyText, sizeof(keyText), "%08X", static_cast<uint32_t>(key));
        logger->Info("[PhotonCellDiag] keyLo=0x" + std::string(keyText) +
                     " count=" + std::to_string(count) +
                     " sumFlux=" + std::to_string(sums[0]) + "," +
                     std::to_string(sums[1]) + "," + std::to_string(sums[2]));
    }
}

namespace {

// Packs a CellKey into one map key (level in the top bits, then the biased
// coordinates) — the same identity PackCellKeyLo/PackCellKeyHiBase encode.
uint64_t DebugCellId(const CellKey& key) {
    return (static_cast<uint64_t>(PackCellKeyHiBase(kAnchorId, key.level)) << 32u) |
           PackCellKeyLo(key.cell);
}

// Dark-to-bright ramp for the density view (blue -> teal -> yellow -> white).
std::array<uint8_t, 3> DensityRamp(float t) {
    static constexpr std::array<std::array<float, 3>, 5> kStops{{
        {0.05f, 0.03f, 0.25f}, {0.10f, 0.35f, 0.75f}, {0.10f, 0.70f, 0.60f},
        {0.95f, 0.85f, 0.20f}, {1.00f, 1.00f, 1.00f}}};
    t = std::clamp(t, 0.0f, 1.0f) * static_cast<float>(kStops.size() - 1);
    const size_t index = std::min(static_cast<size_t>(t), kStops.size() - 2);
    const float frac = t - static_cast<float>(index);
    std::array<uint8_t, 3> rgb{};
    for (size_t channel = 0; channel < 3; ++channel) {
        const float value = kStops[index][channel] +
                            (kStops[index + 1][channel] - kStops[index][channel]) * frac;
        rgb[channel] = static_cast<uint8_t>(std::lround(std::clamp(value, 0.0f, 1.0f) * 255.0f));
    }
    return rgb;
}

void PutPixel(std::vector<uint8_t>& image, size_t pixel, uint8_t r, uint8_t g, uint8_t b) {
    image[pixel * 4 + 0] = r;
    image[pixel * 4 + 1] = g;
    image[pixel * 4 + 2] = b;
    image[pixel * 4 + 3] = 255;
}

float Luminance(const glm::vec3& c) {
    return 0.2126f * c.r + 0.7152f * c.g + 0.0722f * c.b;
}

} // namespace

bool PhotonCellTableNode::BuildDebugViews(StorageBufferNode& hitRecords,
                                          const PhotonCellParamsConfigNode& params,
                                          VulkanDevice* device,
                                          uint32_t width, uint32_t height,
                                          DebugViews& out) const {
    out = DebugViews{};
    if (!device || width == 0 || height == 0) return false;
    constexpr size_t kHitRecordBytes = 64u;
    const size_t pixelCount = static_cast<size_t>(width) * height;
    if (static_cast<size_t>(hitRecords.GetSizeBytes()) / kHitRecordBytes < pixelCount) return false;
    vkDeviceWaitIdle(device->device);

    std::vector<PhotonCellEntry> table(kCapacity);
    void* mappedTable = MapForReadback(device);
    if (!mappedTable) return false;
    std::memcpy(table.data(), mappedTable, static_cast<size_t>(kTableBytes));
    UnmapReadback(device);
    for (const PhotonCellEntry& entry : table) {
        if ((entry.keyLo & kKeyTagBit) != 0u &&
            (entry.keyHi & kGenerationMask) != kTransientGeneration) ++out.occupiedSlots;
    }

    // Per pixel: the deposit's key (PhotonDeposit.comp: hit, not far field,
    // footprint = hitT * primaryCoef + primaryBias) or no key.
    enum class PixelKind : uint8_t { Miss, FarField, Hit };
    std::vector<PixelKind> kinds(pixelCount, PixelKind::Miss);
    std::vector<CellKey> keys(pixelCount);
    std::unordered_map<uint64_t, uint32_t> depositsPerCell;
    void* mappedRecords = hitRecords.MapForReadback(device);
    if (!mappedRecords) return false;
    const auto* bytes = reinterpret_cast<const uint8_t*>(mappedRecords);
    for (size_t pixel = 0; pixel < pixelCount; ++pixel) {
        const uint8_t* record = bytes + pixel * kHitRecordBytes;
        uint32_t flags = 0;
        float hitT = 0.0f;
        glm::vec3 worldPos{0.0f};
        std::memcpy(&flags, record + 44, sizeof(flags));
        if ((flags & 0x1u) == 0u) continue;
        if ((flags & 0x4u) != 0u) { kinds[pixel] = PixelKind::FarField; continue; }
        std::memcpy(&hitT, record + 28, sizeof(hitT));
        std::memcpy(&worldPos, record + 32, sizeof(worldPos));
        keys[pixel] = MakeCellKey(worldPos, hitT * params.PrimaryCoef() + params.PrimaryBias(),
                                  params.CellSize0());
        kinds[pixel] = PixelKind::Hit;
        ++depositsPerCell[DebugCellId(keys[pixel])];
    }
    hitRecords.UnmapReadback(device);

    out.width = width;
    out.height = height;
    out.radiance.assign(pixelCount * 4, 0);
    out.density.assign(pixelCount * 4, 0);
    out.cells = static_cast<uint32_t>(depositsPerCell.size());
    for (const auto& [id, count] : depositsPerCell) out.densityMax = std::max(out.densityMax, count);

    // Radiance: the folded history of each pixel's cell.  Display uses a
    // global Reinhard with an automatic key so the structure is visible at any
    // scene scale; the logged median/max carry the absolute values.
    std::vector<glm::vec3> cellRadiance(pixelCount, glm::vec3(0.0f));
    std::vector<uint8_t> resolved(pixelCount, 0);
    std::vector<float> lumas;
    double logSum = 0.0;
    for (size_t pixel = 0; pixel < pixelCount; ++pixel) {
        if (kinds[pixel] != PixelKind::Hit) continue;
        ++out.hitPixels;
        const uint32_t slot = FindSlot(table.data(), keys[pixel]);
        if (slot >= kCapacity || table[slot].historyW <= 0.0f) { ++out.missingPixels; continue; }
        const PhotonCellEntry& entry = table[slot];
        cellRadiance[pixel] = glm::vec3(entry.history[0], entry.history[1], entry.history[2]);
        resolved[pixel] = 1;
        ++out.cellPixels;
        const float luma = Luminance(cellRadiance[pixel]);
        lumas.push_back(luma);
        logSum += std::log(1e-4 + static_cast<double>(luma));
    }
    float exposure = 1.0f;
    if (!lumas.empty()) {
        std::sort(lumas.begin(), lumas.end());
        out.radianceMedian = lumas[lumas.size() / 2];
        out.radianceMax = lumas.back();
        const double logAverage = std::exp(logSum / static_cast<double>(lumas.size()));
        exposure = static_cast<float>(0.18 / std::max(logAverage, 1e-6));
    }

    const float densityScale = out.densityMax > 0u
        ? 1.0f / std::log2(1.0f + static_cast<float>(out.densityMax)) : 0.0f;
    for (size_t pixel = 0; pixel < pixelCount; ++pixel) {
        if (kinds[pixel] == PixelKind::Miss) {
            PutPixel(out.radiance, pixel, 0, 0, 0);
            PutPixel(out.density, pixel, 0, 0, 0);
            continue;
        }
        if (kinds[pixel] == PixelKind::FarField) {  // the deposit skips far-field hits
            PutPixel(out.radiance, pixel, 20, 20, 60);
            PutPixel(out.density, pixel, 20, 20, 60);
            continue;
        }
        // Cell checkerboard so cell boundaries read in both views.
        const glm::ivec3& c = keys[pixel].cell;
        const float checker = ((c.x + c.y + c.z) & 1) != 0 ? 1.0f : 0.82f;

        const uint32_t deposits = depositsPerCell[DebugCellId(keys[pixel])];
        const auto ramp = DensityRamp(std::log2(1.0f + static_cast<float>(deposits)) * densityScale);
        PutPixel(out.density, pixel, static_cast<uint8_t>(ramp[0] * checker),
                 static_cast<uint8_t>(ramp[1] * checker), static_cast<uint8_t>(ramp[2] * checker));

        if (!resolved[pixel]) {  // a hit whose cell the table does not hold
            PutPixel(out.radiance, pixel, 255, 0, 255);
            continue;
        }
        const glm::vec3 scaled = cellRadiance[pixel] * exposure;
        const glm::vec3 mapped = scaled / (1.0f + Luminance(scaled));
        uint8_t rgb[3];
        for (int channel = 0; channel < 3; ++channel) {
            const float display = std::pow(std::clamp(mapped[channel], 0.0f, 1.0f), 1.0f / 2.2f) * checker;
            rgb[channel] = static_cast<uint8_t>(std::lround(display * 255.0f));
        }
        PutPixel(out.radiance, pixel, rgb[0], rgb[1], rgb[2]);
    }
    return true;
}

} // namespace Vixen::RenderGraph

VIXEN_REGISTER_NODE(Vixen::RenderGraph::PhotonCellTableNodeType);
