/// @file snapshot_manager.cpp
/// @brief SnapshotManager implementation backed by kcenon::container::value_container
///        (MessagePack binary encoding with schema validation and retention policy).

#include "cgs/service/snapshot_manager.hpp"

#include "cgs/foundation/error_code.hpp"
#include "cgs/foundation/game_result.hpp"

#include <algorithm>
#include <fstream>
#include <kcenon/container/container.h>
#include <kcenon/container/schema.h>
#include <mutex>
#include <string>
#include <variant>

namespace cgs::service {

using cgs::foundation::ErrorCode;
using cgs::foundation::GameResult;
using cgs::foundation::makeError;

namespace {

template <typename T>
bool extractUnsigned(const kcenon::container::value_container& vc,
                     std::string_view key,
                     T& out) noexcept {
    auto opt = vc.get(key);
    if (!opt.has_value()) {
        return false;
    }
    return std::visit(
        [&out](const auto& v) -> bool {
            using V = std::decay_t<decltype(v)>;
            if constexpr (std::is_integral_v<V> && !std::is_same_v<V, bool>) {
                if constexpr (sizeof(V) == 8) {
                    out = static_cast<T>(static_cast<uint64_t>(v));
                    return true;
                }
                if constexpr (std::is_signed_v<V>) {
                    if (v < 0) {
                        return false;
                    }
                }
                out = static_cast<T>(v);
                return true;
            }
            return false;
        },
        opt->data);
}

std::vector<uint8_t> serializeSnapshot(const Snapshot& snap) {
    kcenon::container::value_container vc;
    vc.set_message_type("cgs_snapshot");
    vc.set("wal_sequence", static_cast<long long>(snap.walSequence));
    vc.set("timestamp_us", static_cast<long long>(snap.timestampUs));
    vc.set("player_count", static_cast<unsigned int>(snap.players.size()));

    for (std::size_t i = 0; i < snap.players.size(); ++i) {
        const auto& p = snap.players[i];
        const std::string prefix = "p" + std::to_string(i) + "_";
        vc.set(prefix + "id", static_cast<long long>(p.playerId.value()));
        vc.set(prefix + "inst", static_cast<unsigned int>(p.instanceId));
        std::vector<uint8_t> tagged;
        tagged.reserve(p.data.size() + 1);
        tagged.push_back(0x00);
        tagged.insert(tagged.end(), p.data.begin(), p.data.end());
        vc.set(prefix + "data", std::move(tagged));
    }

    auto res = vc.serialize(kcenon::container::value_container::serialization_format::msgpack);
    return res.is_ok() ? std::move(res).value() : std::vector<uint8_t>{};
}

GameResult<Snapshot> deserializeSnapshot(const std::vector<uint8_t>& buf) {
    if (buf.empty()) {
        return GameResult<Snapshot>::err(
            makeError(ErrorCode::SnapshotCorrupted, "empty snapshot buffer"));
    }

    kcenon::container::value_container vc;
    auto res = vc.deserialize(std::span<const uint8_t>(buf),
                              kcenon::container::value_container::serialization_format::msgpack);
    if (res.is_err()) {
        return GameResult<Snapshot>::err(
            makeError(ErrorCode::SnapshotCorrupted,
                      "snapshot MsgPack decode failed: " + res.error().message));
    }

    Snapshot snap;
    uint32_t count = 0;
    if (!extractUnsigned(vc, "wal_sequence", snap.walSequence) ||
        !extractUnsigned(vc, "timestamp_us", snap.timestampUs) ||
        !extractUnsigned(vc, "player_count", count)) {
        return GameResult<Snapshot>::err(
            makeError(ErrorCode::SnapshotCorrupted, "snapshot missing required header fields"));
    }

    snap.players.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        const std::string prefix = "p" + std::to_string(i) + "_";
        uint64_t pid = 0;
        uint32_t instId = 0;
        if (!extractUnsigned(vc, prefix + "id", pid) ||
            !extractUnsigned(vc, prefix + "inst", instId)) {
            return GameResult<Snapshot>::err(makeError(
                ErrorCode::SnapshotCorrupted, "snapshot truncated at player " + std::to_string(i)));
        }

        auto dataOpt = vc.get(prefix + "data");
        if (!dataOpt.has_value() || !std::holds_alternative<std::vector<uint8_t>>(dataOpt->data)) {
            return GameResult<Snapshot>::err(
                makeError(ErrorCode::SnapshotCorrupted, "player data missing or corrupted"));
        }

        const auto& raw = std::get<std::vector<uint8_t>>(dataOpt->data);
        if (raw.empty() || raw[0] != 0x00) {
            return GameResult<Snapshot>::err(
                makeError(ErrorCode::SnapshotCorrupted, "player data envelope corrupted"));
        }

        PlayerSnapshot player;
        player.playerId = cgs::foundation::PlayerId(pid);
        player.instanceId = instId;
        player.data.assign(raw.begin() + 1, raw.end());
        snap.players.push_back(std::move(player));
    }

    return GameResult<Snapshot>::ok(std::move(snap));
}

uint64_t nowMicros() {
    auto now = std::chrono::system_clock::now();
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count());
}

}  // namespace

// -- Impl -------------------------------------------------------------------

struct SnapshotManager::Impl {
    SnapshotConfig config;
    mutable std::mutex mutex;
    bool open = false;

    explicit Impl(SnapshotConfig cfg) : config(std::move(cfg)) {}

    std::filesystem::path snapshotPath(uint64_t timestampUs) const {
        return config.directory / ("snapshot_" + std::to_string(timestampUs) + ".bin");
    }

    std::vector<std::filesystem::path> listSnapshots() const {
        std::vector<std::filesystem::path> files;

        if (!std::filesystem::exists(config.directory)) {
            return files;
        }

        for (const auto& entry : std::filesystem::directory_iterator(config.directory)) {
            if (entry.is_regular_file() &&
                entry.path().filename().string().starts_with("snapshot_") &&
                entry.path().extension() == ".bin") {
                files.push_back(entry.path());
            }
        }

        std::sort(files.begin(), files.end());
        return files;
    }

    void pruneOldSnapshots() {
        auto files = listSnapshots();
        while (files.size() > config.maxRetained) {
            std::error_code ec;
            std::filesystem::remove(files.front(), ec);
            files.erase(files.begin());
        }
    }
};

// -- Construction / destruction ----------------------------------------------

SnapshotManager::SnapshotManager(SnapshotConfig config)
    : impl_(std::make_unique<Impl>(std::move(config))) {}

SnapshotManager::~SnapshotManager() {
    if (impl_ && impl_->open) {
        close();
    }
}

// -- Lifecycle ---------------------------------------------------------------

GameResult<void> SnapshotManager::open() {
    std::lock_guard lock(impl_->mutex);

    if (impl_->open) {
        return GameResult<void>::ok(std::monostate{});
    }

    std::error_code ec;
    std::filesystem::create_directories(impl_->config.directory, ec);
    if (ec) {
        return GameResult<void>::err(makeError(
            ErrorCode::PersistenceError, "failed to create snapshot directory: " + ec.message()));
    }

    impl_->open = true;
    return GameResult<void>::ok(std::monostate{});
}

void SnapshotManager::close() {
    std::lock_guard lock(impl_->mutex);
    impl_->open = false;
}

// -- Save / Load -------------------------------------------------------------

GameResult<void> SnapshotManager::save(const Snapshot& snapshot) {
    std::lock_guard lock(impl_->mutex);

    if (!impl_->open) {
        return GameResult<void>::err(
            makeError(ErrorCode::PersistenceNotStarted, "snapshot manager is not open"));
    }

    auto timestampUs = snapshot.timestampUs > 0 ? snapshot.timestampUs : nowMicros();

    auto path = impl_->snapshotPath(timestampUs);
    auto data = serializeSnapshot(snapshot);
    if (data.empty()) {
        return GameResult<void>::err(
            makeError(ErrorCode::SnapshotWriteFailed, "failed to serialize snapshot"));
    }

    std::ofstream file(path, std::ios::binary);
    if (!file) {
        return GameResult<void>::err(
            makeError(ErrorCode::SnapshotWriteFailed, "cannot open snapshot file for writing"));
    }

    file.write(reinterpret_cast<const char*>(data.data()),
               static_cast<std::streamsize>(data.size()));
    file.flush();

    if (!file) {
        return GameResult<void>::err(
            makeError(ErrorCode::SnapshotWriteFailed, "failed to write snapshot data"));
    }

    file.close();

    impl_->pruneOldSnapshots();

    return GameResult<void>::ok(std::monostate{});
}

GameResult<Snapshot> SnapshotManager::loadLatest() const {
    std::lock_guard lock(impl_->mutex);

    auto files = impl_->listSnapshots();
    if (files.empty()) {
        return GameResult<Snapshot>::err(
            makeError(ErrorCode::SnapshotReadFailed, "no snapshots found"));
    }

    const auto& latestPath = files.back();

    std::ifstream file(latestPath, std::ios::binary);
    if (!file) {
        return GameResult<Snapshot>::err(
            makeError(ErrorCode::SnapshotReadFailed, "cannot open snapshot file"));
    }

    auto fileSize = std::filesystem::file_size(latestPath);
    std::vector<uint8_t> data(static_cast<std::size_t>(fileSize));
    file.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(fileSize));

    if (static_cast<std::size_t>(file.gcount()) < fileSize) {
        return GameResult<Snapshot>::err(
            makeError(ErrorCode::SnapshotCorrupted, "snapshot file read incomplete"));
    }

    return deserializeSnapshot(data);
}

// -- Queries -----------------------------------------------------------------

std::size_t SnapshotManager::snapshotCount() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->listSnapshots().size();
}

bool SnapshotManager::isOpen() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->open;
}

}  // namespace cgs::service
