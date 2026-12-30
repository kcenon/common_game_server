#pragma once

/// @file game_node_router.hpp
/// @brief Consistent-hash stateful router mapping users and pinned sessions
///        to named GameServer nodes (`game-0`, `game-1`, ...).

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace cgs::service {

class GameGrpcClient;

/// Thread-safe consistent-hash router over named GameServer gRPC clients.
///
/// Ensures all sequential frames for a given userId route deterministically to
/// the same GameServer instance, while distributing distinct players across
/// registered healthy nodes and supporting failover when a node becomes unhealthy.
class GameNodeRouter {
public:
    static constexpr std::size_t kDefaultVirtualNodes = 64;

    explicit GameNodeRouter(std::size_t virtualNodesPerNode = kDefaultVirtualNodes);

    void registerNode(std::string nodeId,
                      std::shared_ptr<GameGrpcClient> client,
                      bool healthy = true);

    void unregisterNode(const std::string& nodeId);

    void setNodeHealthy(const std::string& nodeId, bool healthy);

    [[nodiscard]] bool hasNode(const std::string& nodeId) const;
    [[nodiscard]] bool isNodeHealthy(const std::string& nodeId) const;

    [[nodiscard]] std::shared_ptr<GameGrpcClient> clientForNode(const std::string& nodeId) const;

    /// Deterministically select a healthy game node for `userId`.
    [[nodiscard]] std::optional<std::string> selectNode(uint64_t userId) const;

    /// Select the next healthy game node skipping `excludeNodeId` (for failover).
    [[nodiscard]] std::optional<std::string> selectNodeExcluding(
        uint64_t userId, std::string_view excludeNodeId) const;

    [[nodiscard]] std::vector<std::string> healthyNodes() const;
    [[nodiscard]] std::vector<std::pair<std::string, std::shared_ptr<GameGrpcClient>>> allClients()
        const;
    [[nodiscard]] std::size_t nodeCount() const;

private:
    struct NodeEntry {
        std::shared_ptr<GameGrpcClient> client;
        bool healthy = true;
    };

    struct RingPoint {
        uint64_t hash = 0;
        std::string nodeId;
    };

    void rebuildRingLocked();

    std::size_t virtualNodesPerNode_;
    mutable std::shared_mutex mutex_;
    std::unordered_map<std::string, NodeEntry> nodes_;
    std::vector<RingPoint> ring_;
};

}  // namespace cgs::service
