#pragma once

/// @file event_bus.hpp
/// @brief Type-safe event bus for plugin-to-plugin communication backed by
///        kcenon::common::simple_event_bus.
///
/// Provides synchronous and deferred event publishing with priority
/// ordering, automatic subscription management, and interoperability with
/// kcenon::common::simple_event_bus.
///
/// @see SRS-PLG-003
/// @see SDS-MOD-017

#include <algorithm>
#include <any>
#include <cstdint>
#include <functional>
#include <kcenon/common/patterns/event_bus.h>
#include <memory>
#include <mutex>
#include <typeindex>
#include <unordered_map>
#include <vector>

namespace cgs::plugin {

/// Unique identifier for an event subscription.
using SubscriptionId = uint64_t;

/// Type-safe event bus supporting synchronous and deferred delivery.
///
/// Handlers are invoked in priority order (lower value = higher priority).
/// Within the same priority, handlers are called in subscription order.
/// Synchronous publications are also forwarded to an internal
/// kcenon::common::simple_event_bus for ecosystem listeners.
class EventBus {
public:
    EventBus() : commonBus_(std::make_unique<kcenon::common::simple_event_bus>()) {}
    ~EventBus() = default;

    EventBus(const EventBus&) = delete;
    EventBus& operator=(const EventBus&) = delete;

    EventBus(EventBus&& other) noexcept {
        std::lock_guard lock(other.mutex_);
        handlers_ = std::move(other.handlers_);
        subscriptionTypes_ = std::move(other.subscriptionTypes_);
        deferredQueue_ = std::move(other.deferredQueue_);
        nextId_ = other.nextId_;
        commonBus_ = std::move(other.commonBus_);
        if (!commonBus_) {
            commonBus_ = std::make_unique<kcenon::common::simple_event_bus>();
        }
    }

    EventBus& operator=(EventBus&& other) noexcept {
        if (this != &other) {
            std::scoped_lock lock(mutex_, other.mutex_);
            handlers_ = std::move(other.handlers_);
            subscriptionTypes_ = std::move(other.subscriptionTypes_);
            deferredQueue_ = std::move(other.deferredQueue_);
            nextId_ = other.nextId_;
            commonBus_ = std::move(other.commonBus_);
            if (!commonBus_) {
                commonBus_ = std::make_unique<kcenon::common::simple_event_bus>();
            }
        }
        return *this;
    }

    // -- Underlying kcenon::common event bus ----------------------------------

    /// Access the underlying kcenon::common::simple_event_bus bridged by Publish().
    [[nodiscard]] kcenon::common::simple_event_bus& CommonBus() noexcept { return *commonBus_; }

    [[nodiscard]] const kcenon::common::simple_event_bus& CommonBus() const noexcept {
        return *commonBus_;
    }

    // -- Subscribe ------------------------------------------------------------

    /// Subscribe a handler for events of type E.
    ///
    /// @tparam E  The event type to subscribe to.
    /// @param handler   Callback invoked when an event of type E is published.
    /// @param priority  Handler priority (lower = called first, default 0).
    /// @return A unique subscription ID for later unsubscription.
    template <typename E>
    SubscriptionId Subscribe(std::function<void(const E&)> handler, int32_t priority = 0) {
        std::lock_guard lock(mutex_);

        auto id = nextId_++;
        auto typeIdx = std::type_index(typeid(E));

        HandlerEntry entry;
        entry.id = id;
        entry.priority = priority;
        entry.handler = [fn = std::move(handler)](const std::any& event) {
            fn(std::any_cast<const E&>(event));
        };

        auto& handlers = handlers_[typeIdx];
        handlers.push_back(std::move(entry));
        sortHandlers(handlers);

        subscriptionTypes_.insert_or_assign(id, typeIdx);

        return id;
    }

    // -- Unsubscribe ----------------------------------------------------------

    /// Remove a subscription by ID.
    void Unsubscribe(SubscriptionId id) {
        std::lock_guard lock(mutex_);
        unsubscribeInternal(id);
    }

    /// Remove all subscriptions, clearing the handler table entirely.
    void UnsubscribeAll() {
        std::lock_guard lock(mutex_);
        handlers_.clear();
        subscriptionTypes_.clear();
    }

    // -- Synchronous publish --------------------------------------------------

    /// Publish an event synchronously to priority-ordered handlers and the bridged
    /// kcenon::common::simple_event_bus.
    template <typename E>
    void Publish(const E& event) {
        std::vector<HandlerEntry> snapshot;
        {
            std::lock_guard lock(mutex_);
            auto it = handlers_.find(std::type_index(typeid(E)));
            if (it != handlers_.end()) {
                snapshot = it->second;
            }
        }

        if (!snapshot.empty()) {
            std::any wrapped = event;
            for (const auto& entry : snapshot) {
                entry.handler(wrapped);
            }
        }

        if constexpr (kcenon::common::concepts::EventType<E>) {
            if (commonBus_) {
                commonBus_->publish(event);
            }
        }
    }

    // -- Deferred publish -----------------------------------------------------

    /// Queue an event for deferred processing at frame boundaries.
    template <typename E>
    void PublishDeferred(E event) {
        std::lock_guard lock(mutex_);
        deferredQueue_.push_back([this, evt = std::move(event)]() { Publish(evt); });
    }

    /// Flush the deferred event queue in FIFO order.
    void ProcessDeferred() {
        std::vector<std::function<void()>> queue;
        {
            std::lock_guard lock(mutex_);
            queue.swap(deferredQueue_);
        }

        for (auto& fn : queue) {
            fn();
        }
    }

    // -- Queries --------------------------------------------------------------

    [[nodiscard]] std::size_t HandlerCount() const {
        std::lock_guard lock(mutex_);
        std::size_t count = 0;
        for (const auto& [_, handlers] : handlers_) {
            count += handlers.size();
        }
        return count;
    }

    template <typename E>
    [[nodiscard]] std::size_t HandlerCountFor() const {
        std::lock_guard lock(mutex_);
        auto it = handlers_.find(std::type_index(typeid(E)));
        if (it == handlers_.end()) {
            return 0;
        }
        return it->second.size();
    }

    [[nodiscard]] std::size_t DeferredCount() const {
        std::lock_guard lock(mutex_);
        return deferredQueue_.size();
    }

private:
    struct HandlerEntry {
        SubscriptionId id = 0;
        int32_t priority = 0;
        std::function<void(const std::any&)> handler;
    };

    static void sortHandlers(std::vector<HandlerEntry>& handlers) {
        std::stable_sort(
            handlers.begin(), handlers.end(), [](const HandlerEntry& a, const HandlerEntry& b) {
                return a.priority < b.priority;
            });
    }

    void unsubscribeInternal(SubscriptionId id) {
        auto typeIt = subscriptionTypes_.find(id);
        if (typeIt == subscriptionTypes_.end()) {
            return;
        }

        auto handlersIt = handlers_.find(typeIt->second);
        if (handlersIt != handlers_.end()) {
            auto& vec = handlersIt->second;
            vec.erase(
                std::remove_if(
                    vec.begin(), vec.end(), [id](const HandlerEntry& e) { return e.id == id; }),
                vec.end());

            if (vec.empty()) {
                handlers_.erase(handlersIt);
            }
        }

        subscriptionTypes_.erase(typeIt);
    }

    std::unordered_map<std::type_index, std::vector<HandlerEntry>> handlers_;
    std::unordered_map<SubscriptionId, std::type_index> subscriptionTypes_;
    std::vector<std::function<void()>> deferredQueue_;
    SubscriptionId nextId_ = 1;
    std::unique_ptr<kcenon::common::simple_event_bus> commonBus_;
    mutable std::mutex mutex_;
};

}  // namespace cgs::plugin
