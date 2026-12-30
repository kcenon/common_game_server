/// @file snapshot_manager.cpp
/// @brief SnapshotManager implementation backed by kcenon::container::value_container
///        (MessagePack binary encoding with schema validation and retention policy).

#include "cgs/service/snapshot_manager.hpp"

#include "cgs/foundation/error_code.hpp"
#include "cgs/foundation/game_result.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <kcenon/container/container.h>
#include <kcenon/container/schema.h>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <variant>

namespace cgs::service {

using cgs::foundation::ErrorCode;
using cgs::foundation::GameResult;
using cgs::foundation::makeError;

namespace {

constexpr uint8_t kV2Magic0 = 'C';
constexpr uint8_t kV2Magic1 = 'G';
constexpr uint8_t kV2Magic2 = 'S';
constexpr uint8_t kV2FormatVersion = 0x02;
constexpr std::size_t kV2HeaderBytes = 24;   // 4-byte magic + walSeq(8) + tsUs(8) + count(4)
constexpr std::size_t kV2PlayerHeader = 16;  // playerId(8) + instanceId(4) + dataLen(4)
constexpr std::size_t kMaxPlayersBlobBytes = 256u * 1024u * 1024u;

void appendU32LE(std::vector<uint8_t>& out, uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8) {
        out.push_back(static_cast<uint8_t>((value >> shift) & 0xFFu));
    }
}

void appendU64LE(std::vector<uint8_t>& out, uint64_t value) {
    for (int shift = 0; shift < 64; shift += 8) {
        out.push_back(static_cast<uint8_t>((value >> shift) & 0xFFu));
    }
}

bool readU32LE(std::span<const uint8_t> buf, std::size_t& offset, uint32_t& out) noexcept {
    if (buf.size() - offset < 4) {
        return false;
    }
    uint32_t v = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        v |= static_cast<uint32_t>(buf[offset + i]) << (i * 8);
    }
    offset += 4;
    out = v;
    return true;
}

bool readU64LE(std::span<const uint8_t> buf, std::size_t& offset, uint64_t& out) noexcept {
    if (buf.size() - offset < 8) {
        return false;
    }
    uint64_t v = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        v |= static_cast<uint64_t>(buf[offset + i]) << (i * 8);
    }
    offset += 8;
    out = v;
    return true;
}

const kcenon::container::container_schema& snapshotV2Schema() {
    static const kcenon::container::container_schema kSchema = []() {
        kcenon::container::container_schema s;
        s.require("schema_version", kcenon::container::value_types::int_value)
            .range("schema_version", 2, 2)
            .require("player_count", kcenon::container::value_types::int_value)
            .range("player_count", 0, std::numeric_limits<int>::max())
            .require("players_blob", kcenon::container::value_types::bytes_value)
            .length("players_blob", kV2HeaderBytes, kMaxPlayersBlobBytes)
            .custom(
                "players_blob",
                [](const kcenon::container::optimized_value& val) -> std::optional<std::string> {
                    const auto* bytes = std::get_if<std::vector<uint8_t>>(&val.data);
                    if (!bytes || bytes->size() < kV2HeaderBytes) {
                        return "players_blob shorter than v2 header";
                    }
                    if ((*bytes)[0] != kV2Magic0 || (*bytes)[1] != kV2Magic1 ||
                        (*bytes)[2] != kV2Magic2 || (*bytes)[3] != kV2FormatVersion) {
                        return "players_blob missing CGS v2 header";
                    }
                    return std::nullopt;
                });
        return s;
    }();
    return kSchema;
}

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

std::vector<uint8_t> encodeCompactPlayersBlob(const Snapshot& snap) {
    std::size_t payloadBytes = kV2HeaderBytes;
    for (const auto& p : snap.players) {
        if (p.data.size() > std::numeric_limits<uint32_t>::max()) {
            return {};
        }
        payloadBytes += kV2PlayerHeader + p.data.size();
    }

    std::vector<uint8_t> blob;
    blob.reserve(payloadBytes);
    blob.push_back(kV2Magic0);
    blob.push_back(kV2Magic1);
    blob.push_back(kV2Magic2);
    blob.push_back(kV2FormatVersion);
    appendU64LE(blob, snap.walSequence);
    appendU64LE(blob, snap.timestampUs);
    appendU32LE(blob, static_cast<uint32_t>(snap.players.size()));

    for (const auto& p : snap.players) {
        appendU64LE(blob, p.playerId.value());
        appendU32LE(blob, p.instanceId);
        appendU32LE(blob, static_cast<uint32_t>(p.data.size()));
        blob.insert(blob.end(), p.data.begin(), p.data.end());
    }
    return blob;
}

std::vector<uint8_t> serializeSnapshot(const Snapshot& snap) {
    if (snap.players.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        return {};
    }
    auto blob = encodeCompactPlayersBlob(snap);
    if (blob.empty()) {
        return {};
    }

    kcenon::container::value_container vc;
    vc.set_message_type("cgs_snapshot");
    vc.set("schema_version", static_cast<int>(kV2FormatVersion));
    vc.set("wal_sequence", static_cast<long long>(snap.walSequence));
    vc.set("timestamp_us", static_cast<long long>(snap.timestampUs));
    vc.set("player_count", static_cast<int>(snap.players.size()));
    vc.set("players_blob", std::move(blob));

    auto res = vc.serialize(kcenon::container::value_container::serialization_format::msgpack);
    return res.is_ok() ? std::move(res).value() : std::vector<uint8_t>{};
}

GameResult<Snapshot> deserializeSnapshotV2(const kcenon::container::value_container& vc) {
    auto schemaRes = snapshotV2Schema().validate_result(vc);
    if (schemaRes.is_err()) {
        return GameResult<Snapshot>::err(
            makeError(ErrorCode::SnapshotCorrupted,
                      "snapshot schema validation failed: " + schemaRes.error().message));
    }

    Snapshot snap;
    uint32_t expectedCount = 0;
    if (!extractUnsigned(vc, "wal_sequence", snap.walSequence) ||
        !extractUnsigned(vc, "timestamp_us", snap.timestampUs) ||
        !extractUnsigned(vc, "player_count", expectedCount)) {
        return GameResult<Snapshot>::err(
            makeError(ErrorCode::SnapshotCorrupted, "snapshot missing required header fields"));
    }

    auto blobOpt = vc.get("players_blob");
    if (!blobOpt.has_value() || !std::holds_alternative<std::vector<uint8_t>>(blobOpt->data)) {
        return GameResult<Snapshot>::err(
            makeError(ErrorCode::SnapshotCorrupted, "snapshot missing players_blob"));
    }

    const auto& blobVec = std::get<std::vector<uint8_t>>(blobOpt->data);
    std::span<const uint8_t> blob(blobVec.data(), blobVec.size());
    std::size_t offset = 4;  // Magic header already validated by container_schema.
    uint64_t blobWalSeq = 0;
    uint64_t blobTsUs = 0;
    uint32_t blobCount = 0;
    if (!readU64LE(blob, offset, blobWalSeq) || !readU64LE(blob, offset, blobTsUs) ||
        !readU32LE(blob, offset, blobCount)) {
        return GameResult<Snapshot>::err(
            makeError(ErrorCode::SnapshotCorrupted, "truncated compact snapshot binary header"));
    }
    if (blobWalSeq != snap.walSequence || blobTsUs != snap.timestampUs ||
        blobCount != expectedCount) {
        return GameResult<Snapshot>::err(
            makeError(ErrorCode::SnapshotCorrupted, "snapshot metadata/binary header mismatch"));
    }

    if (blob.size() - offset < static_cast<std::size_t>(blobCount) * kV2PlayerHeader) {
        return GameResult<Snapshot>::err(
            makeError(ErrorCode::SnapshotCorrupted, "compact snapshot truncated for player count"));
    }

    snap.players.reserve(blobCount);
    for (uint32_t i = 0; i < blobCount; ++i) {
        uint64_t pid = 0;
        uint32_t instId = 0;
        uint32_t dataLen = 0;
        if (!readU64LE(blob, offset, pid) || !readU32LE(blob, offset, instId) ||
            !readU32LE(blob, offset, dataLen)) {
            return GameResult<Snapshot>::err(
                makeError(ErrorCode::SnapshotCorrupted,
                          "compact snapshot truncated at player " + std::to_string(i)));
        }
        if (blob.size() - offset < dataLen) {
            return GameResult<Snapshot>::err(
                makeError(ErrorCode::SnapshotCorrupted,
                          "compact snapshot payload truncated at player " + std::to_string(i)));
        }

        PlayerSnapshot player;
        player.playerId = cgs::foundation::PlayerId(pid);
        player.instanceId = instId;
        player.data.assign(blob.begin() + static_cast<std::ptrdiff_t>(offset),
                           blob.begin() + static_cast<std::ptrdiff_t>(offset + dataLen));
        offset += dataLen;
        snap.players.push_back(std::move(player));
    }

    if (offset != blob.size()) {
        return GameResult<Snapshot>::err(
            makeError(ErrorCode::SnapshotCorrupted, "compact snapshot contains trailing bytes"));
    }

    return GameResult<Snapshot>::ok(std::move(snap));
}

GameResult<Snapshot> deserializeSnapshotV1(const kcenon::container::value_container& vc) {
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

    if (vc.get("schema_version").has_value()) {
        return deserializeSnapshotV2(vc);
    }
    return deserializeSnapshotV1(vc);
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
