#pragma once

/// @file common_adapter.hpp
/// @brief Aggregate header for the Common System Adapter (SDS-MOD-001).
///
/// Re-exports kcenon::common 2.0.0 Result/error_info/DI primitives together
/// with CGS negative error codes, strong IDs, and YAML/unified configuration.

#include "cgs/foundation/config_manager.hpp"
#include "cgs/foundation/error_code.hpp"
#include "cgs/foundation/game_result.hpp"
#include "cgs/foundation/types.hpp"

#include <kcenon/common/di/service_container.h>
