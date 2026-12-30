/// @file game_node_router.cpp
/// @brief Consistent-hash GameNodeRouter implementation.

#include "cgs/service/game_node_router.hpp"

#include "cgs/service/game_grpc.hpp"

#include <algorithm>
#include <mutex>

namespace cgs::service {

namespace {

uint64_t fnv1a64(std::string_view data) noexcept {
    uint64_t hash = 14695981039346656037ULL;
    for (char c : data) {
        hash ^= static_cast<uint64_t>(static_cast<unsigned char>(c));
        hash *= 1099511628211ULL;
    }
    return hash;
}

uint64_t hashUserId(uint64_t userId) noexcept {
    // SplitMix64 mixing so sequential user IDs (1, 2, 3...) distribute uniformly.
    uint64_t z = userId + 0x9e3779b97f4a7c15ULL;
    z = (z ^ (z >> 30U)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27U)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31U);
}

}  // namespace

GameNodeRouter::GameNodeRouter(std::size_t virtualNodesPerNode)
    : virtualNodesPerNode_(virtualNodesPerNode == 0 ? 1 : virtualNodesPerNode) {}

void GameNodeRouter::registerNode(std::string nodeId,
                                  std::shared_ptr<GameGrpcClient> client,
                                  bool healthy) {
    if (nodeId.empty()) {
        return;
    }
    std::unique_lock lock(mutex_);
    nodes_[std::move(nodeId)] = NodeEntry{std::move(client), healthy};
    rebuildRingLocked();
}

void GameNodeRouter::unregisterNode(const std::string& nodeId) {
    std::unique_lock lock(mutex_);
    if (nodes_.erase(nodeId) > 0) {
        rebuildRingLocked();
    }
}

void GameNodeRouter::setNodeHealthy(const std::string& nodeId, bool healthy) {
    std::unique_lock lock(mutex_);
    auto it = nodes_.find(nodeId);
    if (it != nodes_.end() && it->second.healthy != healthy) {
        it->second.healthy = healthy;
        rebuildRingLocked();
    }
}

bool GameNodeRouter::hasNode(const std::string& nodeId) const {
    std::shared_lock lock(mutex_);
    return nodes_.find(nodeId) != nodes_.end();
}

bool GameNodeRouter::isNodeHealthy(const std::string& nodeId) const {
    std::shared_lock lock(mutex_);
    auto it = nodes_.find(nodeId);
    return it != nodes_.end() && it->second.healthy;
}

std::shared_ptr<GameGrpcClient> GameNodeRouter::clientForNode(const std::string& nodeId) const {
    std::shared_lock lock(mutex_);
    auto it = nodes_.find(nodeId);
    return it != nodes_.end() ? it->second.client : nullptr;
}

std::optional<std::string> GameNodeRouter::selectNode(uint64_t userId) const {
    return selectNodeExcluding(userId, {});
}

std::optional<std::string> GameNodeRouter::selectNodeExcluding(
    uint64_t userId, std::string_view excludeNodeId) const {
    std::shared_lock lock(mutex_);
    if (ring_.empty()) {
        return std::nullopt;
    }

    const uint64_t target = hashUserId(userId);
    auto it =
        std::lower_bound(ring_.begin(), ring_.end(), target, [](const RingPoint& pt, uint64_t h) {
            return pt.hash < h;
        });
    if (it == ring_.end()) {
        it = ring_.begin();
    }

    const std::size_t startIdx = static_cast<std::size_t>(it - ring_.begin());
    for (std::size_t offset = 0; offset < ring_.size(); ++offset) {
        const auto& candidate = ring_[(startIdx + offset) % ring_.size()].nodeId;
        if (excludeNodeId.empty() || candidate != excludeNodeId) {
            return candidate;
        }
    }
    return std::nullopt;
}

std::vector<std::string> GameNodeRouter::healthyNodes() const {
    std::shared_lock lock(mutex_);
    std::vector<std::string> out;
    for (const auto& [id, entry] : nodes_) {
        if (entry.healthy) {
            out.push_back(id);
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<std::pair<std::string, std::shared_ptr<GameGrpcClient>>> GameNodeRouter::allClients()
    const {
    std::shared_lock lock(mutex_);
    std::vector<std::pair<std::string, std::shared_ptr<GameGrpcClient>>> out;
    out.reserve(nodes_.size());
    for (const auto& [id, entry] : nodes_) {
        out.emplace_back(id, entry.client);
    }
    std::sort(
        out.begin(), out.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    return out;
}

std::size_t GameNodeRouter::nodeCount() const {
    std::shared_lock lock(mutex_);
    return nodes_.size();
}

void GameNodeRouter::rebuildRingLocked() {
    ring_.clear();
    std::vector<std::string> sortedIds;
    sortedIds.reserve(nodes_.size());
    for (const auto& [id, entry] : nodes_) {
        if (entry.healthy) {
            sortedIds.push_back(id);
        }
    }
    std::sort(sortedIds.begin(), sortedIds.end());

    ring_.reserve(sortedIds.size() * virtualNodesPerNode_);
    for (const auto& id : sortedIds) {
        for (std::size_t v = 0; v < virtualNodesPerNode_; ++v) {
            ring_.push_back(RingPoint{fnv1a64(id + "#" + std::to_string(v)), id});
        }
    }
    std::sort(ring_.begin(), ring_.end(), [](const RingPoint& a, const RingPoint& b) {
        return a.hash != b.hash ? a.hash < b.hash : a.nodeId < b.nodeId;
    });
}

}  // namespace cgs::service
