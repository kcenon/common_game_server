#pragma once

/// @file game_result.hpp
/// @brief Direct type aliases onto kcenon::common::Result<T> and error_info.

#include "cgs/foundation/error_code.hpp"

#include <kcenon/common/patterns/result.h>
#include <string>
#include <type_traits>
#include <utility>

namespace cgs {

/// Direct alias to kcenon::common::Result<T> (maps void to VoidResult).
template <typename T>
using Result =
    std::conditional_t<std::is_void_v<T>, kcenon::common::VoidResult, kcenon::common::Result<T>>;

/// Direct alias to kcenon::common::VoidResult.
using VoidResult = kcenon::common::VoidResult;

/// Direct alias to kcenon::common::error_info.
using Error = kcenon::common::error_info;

using kcenon::common::ok;

}  // namespace cgs

namespace cgs::foundation {

/// Result type for game framework operations, backed directly by kcenon::common::Result<T>.
template <typename T>
using GameResult = cgs::Result<T>;

/// Void result type for game framework operations, backed directly by kcenon::common::VoidResult.
using GameVoidResult = kcenon::common::VoidResult;

using kcenon::common::ok;

/// Construct a kcenon::common::error_info with a CGS negative ErrorCode and subsystem module name.
[[nodiscard]] inline kcenon::common::error_info makeError(ErrorCode code,
                                                          std::string message = {}) {
    return kcenon::common::error_info(
        static_cast<int>(code), std::move(message), std::string(errorSubsystem(code)));
}

/// Construct a kcenon::common::error_info with CGS ErrorCode, message, and diagnostic details.
[[nodiscard]] inline kcenon::common::error_info makeError(ErrorCode code,
                                                          std::string message,
                                                          std::string details) {
    return kcenon::common::error_info(static_cast<int>(code),
                                      std::move(message),
                                      std::string(errorSubsystem(code)),
                                      std::move(details));
}

}  // namespace cgs::foundation
