// examples/02_foundation_adapters.cpp
//
// Tutorial: Foundation adapters and kcenon::common::di::service_container
// See: docs/tutorial_foundation_adapters.dox
//
// This example demonstrates how to:
//   1. Use the built-in GameLogger adapter backed by kcenon::logger
//   2. Inject custom context into log entries via LogContext
//   3. Control per-category verbosity at runtime
//   4. Register services into kcenon::common::di::service_container
//   5. Resolve services by interface type and use them polymorphically

#include "cgs/foundation/game_logger.hpp"
#include "cgs/foundation/types.hpp"

#include <cstdlib>
#include <iostream>
#include <kcenon/common/di/service_container.h>
#include <memory>
#include <string>
#include <vector>

using cgs::foundation::GameLogger;
using cgs::foundation::LogCategory;
using cgs::foundation::LogContext;
using cgs::foundation::LogLevel;
using cgs::foundation::PlayerId;
using kcenon::common::di::IServiceContainer;
using kcenon::common::di::service_container;
using kcenon::common::di::service_lifetime;

// ─── A custom service interface ────────────────────────────────────────────

class IAchievementTracker {
public:
    virtual ~IAchievementTracker() = default;

    /// Record that a player completed an achievement.
    virtual void Unlock(PlayerId player, const std::string& achievementId) = 0;

    /// Return the number of achievements a player has earned.
    [[nodiscard]] virtual std::size_t Count(PlayerId player) const = 0;
};

// ─── In-memory fake implementation for tests ──────────────────────────────

class InMemoryAchievementTracker final : public IAchievementTracker {
public:
    void Unlock(PlayerId player, const std::string& achievementId) override {
        entries_.push_back({player, achievementId});
    }

    [[nodiscard]] std::size_t Count(PlayerId player) const override {
        std::size_t n = 0;
        for (const auto& entry : entries_) {
            if (entry.player == player) {
                ++n;
            }
        }
        return n;
    }

private:
    struct Entry {
        PlayerId player;
        std::string achievementId;
    };
    std::vector<Entry> entries_;
};

// ─── Service consumer ──────────────────────────────────────────────────────

void GrantVictoryAchievement(IServiceContainer& services, PlayerId player) {
    auto logger = services.resolve_or_null<GameLogger>();
    auto tracker = services.resolve_or_null<IAchievementTracker>();

    if (!logger || !tracker) {
        std::cerr << "missing required service\n";
        return;
    }

    tracker->Unlock(player, "first_victory");

    LogContext ctx;
    ctx.playerId = player;
    ctx.extra["achievement"] = "first_victory";
    ctx.extra["total"] = std::to_string(tracker->Count(player));
    logger->logWithContext(LogLevel::Info, LogCategory::Core, "Achievement unlocked", ctx);
}

// ─── main ──────────────────────────────────────────────────────────────────

int main() {
    // Step 1 — Construct a kcenon::common::di::service_container.
    service_container services;

    // Step 2 — Register a GameLogger instance (concrete non-polymorphic adapter).
    (void)services.register_instance<GameLogger>(std::make_shared<GameLogger>());

    // Step 3 — Tune per-category verbosity.
    if (auto logger = services.resolve_or_null<GameLogger>()) {
        logger->setCategoryLevel(LogCategory::ECS, LogLevel::Trace);
        logger->setCategoryLevel(LogCategory::Network, LogLevel::Warning);
    }

    // Step 4 — Register a polymorphic interface with singleton lifetime.
    (void)services.register_type<IAchievementTracker, InMemoryAchievementTracker>(
        service_lifetime::singleton);

    // Step 5 — Invoke game logic that resolves its dependencies from DI.
    const PlayerId hero{42};
    GrantVictoryAchievement(services, hero);

    // Step 6 — Verify the tracker observed the unlock.
    auto trackerResult = services.resolve<IAchievementTracker>();
    std::cout << "player " << hero.value() << " has "
              << (trackerResult.is_ok() ? trackerResult.value()->Count(hero) : 0)
              << " achievement(s)\n";

    // Step 7 — Demonstrate querying before registration.
    class IMatchmaker {
    public:
        virtual ~IMatchmaker() = default;
    };
    if (services.is_registered<IMatchmaker>()) {
        std::cout << "matchmaker registered\n";
    } else {
        std::cout << "matchmaker not registered (expected)\n";
    }

    // Step 8 — Clean up explicitly.
    (void)services.clear();

    return EXIT_SUCCESS;
}
