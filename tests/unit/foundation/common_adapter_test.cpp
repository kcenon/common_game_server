#include "cgs/foundation/common_adapter.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>

#include <gtest/gtest.h>

using namespace cgs::foundation;
using kcenon::common::di::service_container;
using kcenon::common::di::service_lifetime;

// --- ErrorCode tests ---

TEST(ErrorCodeTest, SubsystemLookupAndNegativeRange) {
    EXPECT_EQ(static_cast<int>(ErrorCode::Success), 0);
    EXPECT_LT(static_cast<int>(ErrorCode::Unknown), -999);
    EXPECT_EQ(errorSubsystem(ErrorCode::Success), "General");
    EXPECT_EQ(errorSubsystem(ErrorCode::InvalidArgument), "General");
    EXPECT_EQ(errorSubsystem(ErrorCode::ConnectionFailed), "Network");
    EXPECT_EQ(errorSubsystem(ErrorCode::QueryFailed), "Database");
    EXPECT_EQ(errorSubsystem(ErrorCode::EntityNotFound), "ECS");
    EXPECT_EQ(errorSubsystem(ErrorCode::PluginLoadFailed), "Plugin");
    EXPECT_EQ(errorSubsystem(ErrorCode::TokenExpired), "Auth");
    EXPECT_EQ(errorSubsystem(ErrorCode::ConfigKeyNotFound), "Config");
    EXPECT_EQ(errorSubsystem(ErrorCode::PersistenceError), "Persistence");
}

TEST(ErrorCodeTest, ErrorCategoryAndTypedErrorCode) {
    auto ec = make_typed_error_code(ErrorCode::NotFound);
    EXPECT_TRUE(static_cast<bool>(ec));
    EXPECT_EQ(ec.value(), static_cast<int>(ErrorCode::NotFound));
    EXPECT_EQ(ec.category_name(), "cgs");
    EXPECT_NE(ec.message().find("General"), std::string::npos);

    auto okEc = make_typed_error_code(ErrorCode::Success);
    EXPECT_FALSE(static_cast<bool>(okEc));
}

// --- kcenon::common::error_info via makeError tests ---

TEST(ErrorInfoTest, MakeErrorPopulatesCodeMessageAndSubsystem) {
    auto err = makeError(ErrorCode::NotFound, "entity missing");
    EXPECT_EQ(errorCode(err), ErrorCode::NotFound);
    EXPECT_EQ(err.code, static_cast<int>(ErrorCode::NotFound));
    EXPECT_EQ(err.message, "entity missing");
    EXPECT_EQ(err.module, "General");
    EXPECT_FALSE(err.details.has_value());
}

TEST(ErrorInfoTest, MakeErrorWithDetails) {
    auto err = makeError(ErrorCode::SystemError, "crash", "line=99");
    EXPECT_EQ(errorCode(err), ErrorCode::SystemError);
    EXPECT_EQ(err.module, "ECS");
    ASSERT_TRUE(err.details.has_value());
    EXPECT_EQ(*err.details, "line=99");
}

// --- GameResult tests (kcenon::common::Result<T>) ---

TEST(GameResultTest, OkValue) {
    auto result = GameResult<int>::ok(42);
    EXPECT_TRUE(result.is_ok());
    EXPECT_EQ(result.value(), 42);
}

TEST(GameResultTest, ErrorValue) {
    auto result = GameResult<int>::err(makeError(ErrorCode::InvalidArgument, "bad input"));
    EXPECT_TRUE(result.is_err());
    EXPECT_EQ(errorCode(result.error()), ErrorCode::InvalidArgument);
    EXPECT_EQ(result.error().message, "bad input");
}

TEST(GameResultTest, VoidOk) {
    auto result = cgs::foundation::ok();
    EXPECT_TRUE(result.is_ok());
}

TEST(GameResultTest, VoidError) {
    auto result = GameResult<void>::err(makeError(ErrorCode::Timeout, "timed out"));
    EXPECT_TRUE(result.is_err());
    EXPECT_EQ(errorCode(result.error()), ErrorCode::Timeout);
}

// --- StrongId / Types tests ---

TEST(StrongIdTest, DefaultInvalid) {
    EntityId id;
    EXPECT_FALSE(id.isValid());
    EXPECT_EQ(id.value(), 0u);
}

TEST(StrongIdTest, ExplicitConstruction) {
    EntityId id(100);
    EXPECT_TRUE(id.isValid());
    EXPECT_EQ(id.value(), 100u);
}

TEST(StrongIdTest, Equality) {
    EntityId a(1), b(1), c(2);
    EXPECT_EQ(a, b);
    EXPECT_NE(a, c);
}

TEST(StrongIdTest, Ordering) {
    EntityId a(1), b(2);
    EXPECT_LT(a, b);
    EXPECT_GT(b, a);
}

TEST(StrongIdTest, TypeSafety) {
    EntityId eid(1);
    PlayerId pid(1);
    EXPECT_EQ(eid.value(), pid.value());
    static_assert(!std::is_same_v<EntityId, PlayerId>);
}

TEST(StrongIdTest, HashWorks) {
    std::unordered_map<EntityId, std::string> map;
    map[EntityId(1)] = "player";
    EXPECT_EQ(map[EntityId(1)], "player");
    EXPECT_EQ(map.count(EntityId(2)), 0u);
}

// --- kcenon::common::di::service_container tests ---

namespace {
struct ICounter {
    virtual ~ICounter() = default;
    virtual int count() const = 0;
};

class SimpleCounter : public ICounter {
public:
    SimpleCounter() : n_(1) {}
    explicit SimpleCounter(int n) : n_(n) {}
    int count() const override { return n_; }

private:
    int n_;
};
}  // namespace

TEST(ServiceContainerTest, RegisterInstanceAndResolve) {
    service_container container;
    auto reg = container.register_instance<ICounter>(std::make_shared<SimpleCounter>(10));
    ASSERT_TRUE(reg.is_ok());

    auto resolved = container.resolve<ICounter>();
    ASSERT_TRUE(resolved.is_ok());
    ASSERT_NE(resolved.value(), nullptr);
    EXPECT_EQ(resolved.value()->count(), 10);
}

TEST(ServiceContainerTest, ResolveUnregisteredReturnsErrorOrNull) {
    service_container container;
    EXPECT_TRUE(container.resolve<ICounter>().is_err());
    EXPECT_EQ(container.resolve_or_null<ICounter>(), nullptr);
}

TEST(ServiceContainerTest, IsRegisteredAndUnregister) {
    service_container container;
    EXPECT_FALSE(container.is_registered<ICounter>());

    auto regRes = container.register_type<ICounter, SimpleCounter>(service_lifetime::singleton);
    ASSERT_TRUE(regRes.is_ok());
    EXPECT_TRUE(container.is_registered<ICounter>());
    EXPECT_EQ(container.registered_services().size(), 1u);

    ASSERT_TRUE(container.unregister<ICounter>().is_ok());
    EXPECT_FALSE(container.is_registered<ICounter>());
    EXPECT_EQ(container.registered_services().size(), 0u);
}

TEST(ServiceContainerTest, ClearRemovesAllServices) {
    service_container container;
    ASSERT_TRUE(container.register_instance<ICounter>(std::make_shared<SimpleCounter>(5)).is_ok());
    ASSERT_TRUE(container.clear().is_ok());
    EXPECT_TRUE(container.registered_services().empty());
    EXPECT_EQ(container.resolve_or_null<ICounter>(), nullptr);
}

// --- ConfigManager tests (integrated with kcenon::common::config) ---

class ConfigManagerTest : public ::testing::Test {
protected:
    void SetUp() override {
        auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        auto dirname = std::string("cgs_test_") + info->name();
        tmpDir_ = std::filesystem::temp_directory_path() / dirname;
        std::filesystem::create_directories(tmpDir_);
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(tmpDir_, ec);
    }

    std::filesystem::path writeYaml(const std::string& filename, const std::string& content) {
        auto path = tmpDir_ / filename;
        std::ofstream ofs(path);
        ofs << content;
        return path;
    }

    std::filesystem::path tmpDir_;
};

TEST_F(ConfigManagerTest, LoadAndGet) {
    auto path = writeYaml("test.yaml", R"(
server:
  port: 8080
  name: "GameServer"
)");

    ConfigManager config;
    auto loadResult = config.load(path);
    ASSERT_TRUE(loadResult.is_ok());

    auto port = config.get<int>("server.port");
    ASSERT_TRUE(port.is_ok());
    EXPECT_EQ(port.value(), 8080);

    auto name = config.get<std::string>("server.name");
    ASSERT_TRUE(name.is_ok());
    EXPECT_EQ(name.value(), "GameServer");
}

TEST_F(ConfigManagerTest, PopulatesUnifiedConfigSection) {
    auto path = writeYaml("unified.yaml", R"(
unified_system:
  thread:
    pool_size: 6
  logger:
    level: debug
server:
  port: 7777
)");

    ConfigManager config;
    ASSERT_TRUE(config.load(path).is_ok());

    auto unified = config.unifiedConfig();
    EXPECT_EQ(unified.thread.pool_size, 6u);
    EXPECT_EQ(unified.logger.level, "debug");

    auto port = config.get<int>("server.port");
    ASSERT_TRUE(port.is_ok());
    EXPECT_EQ(port.value(), 7777);
}

TEST_F(ConfigManagerTest, KeyNotFound) {
    auto path = writeYaml("empty.yaml", "{}");
    ConfigManager config;
    ASSERT_TRUE(config.load(path).is_ok());

    auto result = config.get<int>("nonexistent.key");
    EXPECT_TRUE(result.is_err());
    EXPECT_EQ(errorCode(result.error()), ErrorCode::ConfigKeyNotFound);
}

TEST_F(ConfigManagerTest, TypeMismatch) {
    auto path = writeYaml("types.yaml", "value: hello");
    ConfigManager config;
    ASSERT_TRUE(config.load(path).is_ok());

    auto result = config.get<int>("value");
    EXPECT_TRUE(result.is_err());
    EXPECT_EQ(errorCode(result.error()), ErrorCode::ConfigTypeMismatch);
}

TEST_F(ConfigManagerTest, LoadNonexistentFile) {
    ConfigManager config;
    auto result = config.load("/nonexistent/path.yaml");
    EXPECT_TRUE(result.is_err());
    EXPECT_EQ(errorCode(result.error()), ErrorCode::ConfigLoadFailed);
}

TEST_F(ConfigManagerTest, SetAndGet) {
    ConfigManager config;
    config.set<int>("server.port", 9090);

    auto result = config.get<int>("server.port");
    ASSERT_TRUE(result.is_ok());
    EXPECT_EQ(result.value(), 9090);
}

TEST_F(ConfigManagerTest, HasKey) {
    auto path = writeYaml("check.yaml", "key: value");
    ConfigManager config;
    ASSERT_TRUE(config.load(path).is_ok());

    EXPECT_TRUE(config.hasKey("key"));
    EXPECT_FALSE(config.hasKey("missing"));
}

TEST_F(ConfigManagerTest, WatchNotification) {
    ConfigManager config;
    bool notified = false;
    std::string notifiedKey;

    config.watch("server.port", [&](std::string_view key) {
        notified = true;
        notifiedKey = std::string(key);
    });

    config.set<int>("server.port", 3000);
    EXPECT_TRUE(notified);
    EXPECT_EQ(notifiedKey, "server.port");
}

TEST_F(ConfigManagerTest, WatchFileHotReload) {
    auto path = writeYaml("hot_reload.yaml", "game:\n  tick_rate: 20\nlogging:\n  level: info\n");
    ConfigManager config;
    ASSERT_TRUE(config.load(path).is_ok());

    std::atomic<int> notifications{0};
    config.watch("game.tick_rate", [&](std::string_view key) {
        EXPECT_EQ(key, "game.tick_rate");
        notifications.fetch_add(1, std::memory_order_relaxed);
    });

    ASSERT_TRUE(config.startWatching().is_ok());
    EXPECT_TRUE(config.isWatching());

    // Overwrite file to trigger kqueue/inotify hot reload.
    {
        std::ofstream out(path, std::ios::trunc);
        ASSERT_TRUE(out.is_open());
        out << "game:\n  tick_rate: 60\nlogging:\n  level: debug\n";
        out.flush();
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (notifications.load(std::memory_order_relaxed) == 0 &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    config.stopWatching();
    EXPECT_FALSE(config.isWatching());
    EXPECT_GE(notifications.load(std::memory_order_relaxed), 1);

    auto tickRate = config.get<int>("game.tick_rate");
    ASSERT_TRUE(tickRate.is_ok());
    EXPECT_EQ(tickRate.value(), 60);
    auto logLevel = config.get<std::string>("logging.level");
    ASSERT_TRUE(logLevel.is_ok());
    EXPECT_EQ(logLevel.value(), "debug");
}
