#pragma once

/// @file json_util.hpp
/// @brief Lightweight strict flat-object JSON parser and string escaper shared
///        between Gateway public auth handlers and AuthHttpAdapter.

#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace cgs::service::json {

/// Escape a string for safe emission inside JSON double quotes.
[[nodiscard]] std::string escape(std::string_view input);

/// Parse a flat JSON object (`{"key":"val","num":123}`) into string fields.
/// Returns std::nullopt on syntax errors or non-object roots.
[[nodiscard]] std::optional<std::unordered_map<std::string, std::string>> parseFlatObject(
    std::string_view input);

}  // namespace cgs::service::json
