#pragma once

/// @file game_serializer.hpp
/// @brief GameSerializer backed by kcenon::container::value_container (MessagePack
///        and JSON serialization, schema building, and CGS_SERIALIZABLE traits).
///
/// Part of the Container System Adapter (SDS-MOD-007).

#include "cgs/foundation/game_result.hpp"

#include <cstdint>
#include <kcenon/container/container.h>
#include <kcenon/container/schema.h>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <variant>
#include <vector>
#include <yaml-cpp/yaml.h>

namespace cgs::foundation {

// ── Specialization point & field descriptor ─────────────────────────────────

/// Specialization point for compile-time field registration via CGS_SERIALIZABLE.
template <typename T>
struct SerializableTraits {
    static constexpr bool is_serializable = false;
};

/// Describes a single serializable field: its name and pointer-to-member.
template <typename T, typename M>
struct FieldDescriptor {
    const char* name;
    M T::* pointer;
};

/// Create a FieldDescriptor from a name and pointer-to-member.
template <typename T, typename M>
constexpr FieldDescriptor<T, M> field(const char* name, M T::* ptr) {
    return {name, ptr};
}

namespace detail {

template <typename T, typename = void>
struct is_serializable : std::false_type {};

template <typename T>
struct is_serializable<T, std::void_t<decltype(SerializableTraits<T>::schema_version)>>
    : std::true_type {};

template <typename T>
inline constexpr bool is_serializable_v = is_serializable<T>::value;

template <typename Tuple, typename Func, std::size_t... Is>
void forEachFieldImpl(const Tuple& t, Func&& f, std::index_sequence<Is...>) {
    (f(std::get<Is>(t), Is), ...);
}

template <typename Tuple, typename Func>
void forEachField(const Tuple& t, Func&& f) {
    forEachFieldImpl(
        t, std::forward<Func>(f), std::make_index_sequence<std::tuple_size_v<Tuple>>{});
}

template <typename T>
constexpr kcenon::container::value_types containerValueType() noexcept {
    if constexpr (std::is_same_v<T, bool>) {
        return kcenon::container::value_types::bool_value;
    } else if constexpr (std::is_same_v<T, std::string>) {
        return kcenon::container::value_types::string_value;
    } else if constexpr (std::is_same_v<T, std::vector<uint8_t>>) {
        return kcenon::container::value_types::bytes_value;
    } else if constexpr (std::is_same_v<T, float>) {
        return kcenon::container::value_types::float_value;
    } else if constexpr (std::is_same_v<T, double>) {
        return kcenon::container::value_types::double_value;
    } else if constexpr (std::is_signed_v<T>) {
        return sizeof(T) > 4 ? kcenon::container::value_types::llong_value
                             : kcenon::container::value_types::int_value;
    } else if constexpr (std::is_unsigned_v<T>) {
        return sizeof(T) > 4 ? kcenon::container::value_types::ullong_value
                             : kcenon::container::value_types::uint_value;
    } else {
        return kcenon::container::value_types::null_value;
    }
}

template <typename T>
void setContainerField(kcenon::container::value_container& vc,
                       const char* name,
                       const T& val,
                       bool forMsgpack = false) {
    if constexpr (std::is_same_v<T, bool> || std::is_same_v<T, std::string> ||
                  std::is_same_v<T, std::vector<uint8_t>> || std::is_same_v<T, float> ||
                  std::is_same_v<T, double>) {
        vc.set(name, val);
    } else if constexpr (std::is_signed_v<T>) {
        if constexpr (sizeof(T) > 4) {
            vc.set(name, static_cast<long long>(val));
        } else {
            vc.set(name, static_cast<int>(val));
        }
    } else if constexpr (std::is_unsigned_v<T>) {
        if constexpr (sizeof(T) > 4) {
            if (forMsgpack) {
                vc.set(name, static_cast<long long>(val));
            } else {
                vc.set(name, static_cast<unsigned long long>(val));
            }
        } else {
            vc.set(name, static_cast<unsigned int>(val));
        }
    }
}

template <typename T>
bool extractContainerField(const kcenon::container::value_variant& var, T& out) {
    return std::visit(
        [&out](const auto& v) -> bool {
            using V = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, bool>) {
                if constexpr (std::is_same_v<V, bool>) {
                    out = v;
                    return true;
                }
                return false;
            } else if constexpr (std::is_same_v<T, std::string>) {
                if constexpr (std::is_same_v<V, std::string>) {
                    out = v;
                    return true;
                }
                return false;
            } else if constexpr (std::is_same_v<T, std::vector<uint8_t>>) {
                if constexpr (std::is_same_v<V, std::vector<uint8_t>>) {
                    out = v;
                    return true;
                } else if constexpr (std::is_same_v<
                                         V,
                                         std::shared_ptr<kcenon::container::value_container>>) {
                    if (v) {
                        auto res = v->serialize(
                            kcenon::container::value_container::serialization_format::msgpack);
                        if (res.is_ok()) {
                            out = std::move(res).value();
                            return true;
                        }
                    }
                }
                return false;
            } else if constexpr (std::is_arithmetic_v<T>) {
                if constexpr (std::is_arithmetic_v<V> && !std::is_same_v<V, bool>) {
                    out = static_cast<T>(v);
                    return true;
                }
                return false;
            } else {
                return false;
            }
        },
        var);
}

inline std::string_view trimJsonWhitespace(std::string_view sv) noexcept {
    while (!sv.empty() &&
           (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\n' || sv.front() == '\r')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() &&
           (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\n' || sv.back() == '\r')) {
        sv.remove_suffix(1);
    }
    return sv;
}

}  // namespace detail

// ── GameSerializer ──────────────────────────────────────────────────────────

/// Serializer backed directly by kcenon::container::value_container.
///
/// Binary encoding uses kcenon::container's MessagePack serializer; JSON
/// encoding uses kcenon::container's JSON serializer. Schema evolution is
/// preserved across named fields: missing fields retain defaults and unknown
/// fields are ignored.
class GameSerializer {
public:
    GameSerializer();
    ~GameSerializer();

    GameSerializer(const GameSerializer&) = delete;
    GameSerializer& operator=(const GameSerializer&) = delete;
    GameSerializer(GameSerializer&&) noexcept;
    GameSerializer& operator=(GameSerializer&&) noexcept;

    // ── Direct value_container conversion & schema ──────────────────────

    /// Convert a CGS_SERIALIZABLE object into a kcenon::container::value_container.
    template <typename T>
    [[nodiscard]] kcenon::container::value_container toContainer(const T& obj) const {
        static_assert(detail::is_serializable_v<T>,
                      "Type must be registered with CGS_SERIALIZABLE");

        kcenon::container::value_container vc;
        vc.set("__v", static_cast<unsigned int>(SerializableTraits<T>::schema_version));

        auto fields = SerializableTraits<T>::fields();
        detail::forEachField(fields, [&](const auto& fd, std::size_t) {
            detail::setContainerField(vc, fd.name, obj.*(fd.pointer));
        });
        return vc;
    }

    /// Populate a CGS_SERIALIZABLE object from a kcenon::container::value_container.
    template <typename T>
    [[nodiscard]] GameResult<T> fromContainer(const kcenon::container::value_container& vc) const {
        static_assert(detail::is_serializable_v<T>,
                      "Type must be registered with CGS_SERIALIZABLE");

        T obj{};
        auto fields = SerializableTraits<T>::fields();
        detail::forEachField(fields, [&](const auto& fd, std::size_t) {
            auto opt = vc.get(fd.name);
            if (opt.has_value()) {
                (void)detail::extractContainerField(opt->data, obj.*(fd.pointer));
            }
        });
        return GameResult<T>::ok(std::move(obj));
    }

    /// Build a kcenon::container::container_schema describing T's registered fields.
    template <typename T>
    [[nodiscard]] kcenon::container::container_schema buildSchema() const {
        static_assert(detail::is_serializable_v<T>,
                      "Type must be registered with CGS_SERIALIZABLE");

        kcenon::container::container_schema schema;
        schema.optional("__v", kcenon::container::value_types::uint_value);

        auto fields = SerializableTraits<T>::fields();
        detail::forEachField(fields, [&](const auto& fd, std::size_t) {
            using FieldType = std::decay_t<decltype(std::declval<const T&>().*(fd.pointer))>;
            schema.optional(fd.name, detail::containerValueType<FieldType>());
        });
        return schema;
    }

    // ── Binary (MessagePack via kcenon::container) ──────────────────────

    /// Serialize an object to MessagePack binary format via value_container.
    template <typename T>
    [[nodiscard]] std::vector<uint8_t> serializeBinary(const T& obj) const {
        static_assert(detail::is_serializable_v<T>,
                      "Type must be registered with CGS_SERIALIZABLE");

        kcenon::container::value_container vc;
        vc.set("__v", static_cast<unsigned int>(SerializableTraits<T>::schema_version));

        auto fields = SerializableTraits<T>::fields();
        detail::forEachField(fields, [&](const auto& fd, std::size_t) {
            detail::setContainerField(vc, fd.name, obj.*(fd.pointer), true);
        });

        auto res = vc.serialize(kcenon::container::value_container::serialization_format::msgpack);
        return res.is_ok() ? std::move(res).value() : std::vector<uint8_t>{};
    }

    /// Deserialize an object from MessagePack binary format via value_container.
    template <typename T>
    [[nodiscard]] GameResult<T> deserializeBinary(std::span<const uint8_t> data) const {
        static_assert(detail::is_serializable_v<T>,
                      "Type must be registered with CGS_SERIALIZABLE");

        if (data.empty()) {
            return GameResult<T>::err(
                makeError(ErrorCode::InvalidBinaryData, "empty binary buffer"));
        }

        kcenon::container::value_container vc;
        auto res =
            vc.deserialize(data, kcenon::container::value_container::serialization_format::msgpack);
        if (res.is_err() || !vc.contains("__v")) {
            return GameResult<T>::err(
                makeError(ErrorCode::InvalidBinaryData,
                          res.is_err() ? res.error().message : "missing schema version field"));
        }
        return fromContainer<T>(vc);
    }

    // ── JSON (via kcenon::container::json_serializer) ───────────────────

    /// Serialize an object to JSON string via kcenon::container::value_container.
    template <typename T>
    [[nodiscard]] std::string serializeJson(const T& obj) const {
        static_assert(detail::is_serializable_v<T>,
                      "Type must be registered with CGS_SERIALIZABLE");

        auto vc = toContainer(obj);
        auto res =
            vc.serialize_string(kcenon::container::value_container::serialization_format::json);
        return res.is_ok() ? std::move(res).value() : std::string("{}");
    }

    /// Deserialize an object from JSON string (supports both kcenon::container
    /// {"header":...,"values":{...}} JSON and flat JSON objects).
    template <typename T>
    [[nodiscard]] GameResult<T> deserializeJson(std::string_view json) const {
        static_assert(detail::is_serializable_v<T>,
                      "Type must be registered with CGS_SERIALIZABLE");

        auto trimmed = detail::trimJsonWhitespace(json);
        if (trimmed.size() < 2 || trimmed.front() != '{' || trimmed.back() != '}') {
            return GameResult<T>::err(
                makeError(ErrorCode::InvalidJsonData, "expected JSON object"));
        }

        YAML::Node root;
        try {
            root = YAML::Load(std::string(trimmed));
        } catch (const YAML::Exception& e) {
            return GameResult<T>::err(makeError(ErrorCode::InvalidJsonData,
                                                std::string("JSON parse error: ") + e.what()));
        }

        if (!root.IsMap()) {
            return GameResult<T>::err(
                makeError(ErrorCode::InvalidJsonData, "expected JSON object"));
        }

        YAML::Node fieldsNode =
            (root["header"] && root["values"] && root["values"].IsMap()) ? root["values"] : root;

        kcenon::container::value_container vc;
        auto fields = SerializableTraits<T>::fields();
        detail::forEachField(fields, [&](const auto& fd, std::size_t) {
            if (auto node = fieldsNode[fd.name]; node && !node.IsNull()) {
                using FieldType = std::decay_t<decltype(std::declval<const T&>().*(fd.pointer))>;
                try {
                    FieldType val = node.template as<FieldType>();
                    detail::setContainerField(vc, fd.name, val);
                } catch (const YAML::Exception&) {
                    // Ignore mismatched field types during lenient schema evolution.
                }
            }
        });

        return fromContainer<T>(vc);
    }

    // ── Singleton ───────────────────────────────────────────────────────

    static GameSerializer& instance();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace cgs::foundation

// ── CGS_SERIALIZABLE macro ──────────────────────────────────────────────────
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage)
#define CGS_SERIALIZABLE(Type, Version, ...)                \
    template <>                                             \
    struct cgs::foundation::SerializableTraits<Type> {      \
        static constexpr bool is_serializable = true;       \
        static constexpr uint32_t schema_version = Version; \
        static constexpr auto fields() {                    \
            using cgs::foundation::field;                   \
            return std::make_tuple(__VA_ARGS__);            \
        }                                                   \
    }
