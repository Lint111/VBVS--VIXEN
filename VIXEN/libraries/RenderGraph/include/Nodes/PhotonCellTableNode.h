// Copyright (C) 2025 Lior Yanai (eLiorg). Licensed under the MIT License.
#pragma once

#include "Nodes/StorageBufferNode.h"

#include <cstdint>
#include <vector>

namespace Vixen::RenderGraph {

class PhotonCellParamsConfigNode;

/**
 * @brief Node type for the fixed-size PhotonCell SSBO.
 *
 * This is intentionally a distinct resource node rather than a generic
 * StorageBufferNode configured by the application.  The table's capacity and
 * entry layout are part of the photon node contract and therefore travel with
 * the reusable node into any graph.
 */
class PhotonCellTableNode;

class PhotonCellTableNodeType : public TypedNodeType<StorageBufferNodeConfig, PhotonCellTableNode> {
public:
    explicit PhotonCellTableNodeType(const std::string& typeName = "PhotonCellTable")
        : TypedNodeType<StorageBufferNodeConfig, PhotonCellTableNode>(typeName) {}
    ~PhotonCellTableNodeType() override = default;

};

/**
 * @brief Zero-initialised, 131072-entry photon/irradiance world-cell cache.
 *
 * The node owns allocation and the debug-only readback hook.  It has no scene
 * or simulation ownership; all writes are GPU render-graph SSBO writes.
 */
class PhotonCellTableNode : public StorageBufferNode {
public:
    using Base = StorageBufferNode;

    static constexpr uint32_t kCapacity = 131072u;
    static constexpr uint32_t kEntryBytes = 64u;
    // StorageBufferNode's explicit size parameter is a uint32_t; the fixed
    // 8 MiB table is safely within that contract.
    static constexpr uint32_t kTableBytes = kCapacity * kEntryBytes;

    PhotonCellTableNode(const std::string& instanceName, NodeType* nodeType);
    ~PhotonCellTableNode() override = default;

    /**
     * @brief Run the opt-in headless diagnostic without forwarding state.
     *
     * The method is kept on the table resource node so the application only
     * composes the readback hook.  It waits for the device, compares current
     * generation occupancy with the march HitRecord buffer, and logs results.
     */
    void RunDiagnostic(StorageBufferNode& hitRecords,
                       const PhotonCellParamsConfigNode& params,
                       Vixen::Vulkan::Resources::VulkanDevice* device,
                       Logger* logger,
                       uint64_t sampleFrame) const;

    /// Headless debug view of the cache as a consumer would read it.  Each
    /// pixel's HitRecord is mapped to its cell with the deposit's own key
    /// rule, the cell is looked up in the table (PhotonCells::FindSlot) and
    /// its folded history radiance is shown.  `density` shows how many
    /// primary hits deposit into that cell per frame.  RGBA8, row-major.
    struct DebugViews {
        uint32_t width = 0;
        uint32_t height = 0;
        std::vector<uint8_t> radiance;
        std::vector<uint8_t> density;
        uint32_t hitPixels = 0;        // primary hits the deposit accepts
        uint32_t cellPixels = 0;       // ... whose cell is in the table with history
        uint32_t missingPixels = 0;    // ... whose cell is absent (claim failed / evicted)
        uint32_t cells = 0;            // distinct cells covering the frame
        uint32_t occupiedSlots = 0;    // published slots in the whole table
        float radianceMedian = 0.0f;   // luminance over cellPixels
        float radianceMax = 0.0f;
        uint32_t densityMax = 0;
    };
    bool BuildDebugViews(StorageBufferNode& hitRecords,
                         const PhotonCellParamsConfigNode& params,
                         Vixen::Vulkan::Resources::VulkanDevice* device,
                         uint32_t width, uint32_t height,
                         DebugViews& out) const;
};

} // namespace Vixen::RenderGraph
