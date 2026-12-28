#include "cgs/cgs.hpp"

#include <gtest/gtest.h>

TEST(VersionTest, MajorMinorPatch) {
    EXPECT_EQ(cgs::Version::major, 2);
    EXPECT_EQ(cgs::Version::minor, 0);
    EXPECT_EQ(cgs::Version::patch, 0);
}

TEST(VersionTest, VersionString) {
    EXPECT_STREQ(cgs::Version::string, "2.0.0");
}

TEST(ResultTest, OkValue) {
    auto result = cgs::Result<int>::ok(42);
    EXPECT_TRUE(result.is_ok());
    EXPECT_FALSE(result.is_err());
    EXPECT_EQ(result.value(), 42);
}

TEST(ResultTest, ErrorValue) {
    auto result = cgs::Result<int>::err(cgs::Error("something failed"));
    EXPECT_FALSE(result.is_ok());
    EXPECT_TRUE(result.is_err());
    EXPECT_EQ(result.error().message, "something failed");
    EXPECT_EQ(result.error().code, -1);
}

TEST(ResultTest, ErrorWithCode) {
    using cgs::foundation::ErrorCode;
    using cgs::foundation::makeError;

    auto result = cgs::Result<int>::err(makeError(ErrorCode::NotFound, "not found"));
    EXPECT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::NotFound);
    EXPECT_LT(result.error().code, 0);
    EXPECT_EQ(result.error().message, "not found");
    EXPECT_EQ(result.error().module, "General");
}

TEST(ResultTest, ValueOr) {
    auto ok = cgs::Result<int>::ok(10);
    auto err = cgs::Result<int>::err(cgs::Error("fail"));
    EXPECT_EQ(ok.value_or(0), 10);
    EXPECT_EQ(err.value_or(0), 0);
}

TEST(ResultTest, MonadicCombinators) {
    auto doubled = cgs::Result<int>::ok(21).map([](int v) { return v * 2; }).and_then([](int v) {
        return cgs::Result<int>::ok(v + 1);
    });
    ASSERT_TRUE(doubled.is_ok());
    EXPECT_EQ(doubled.value(), 43);

    auto propagated = cgs::Result<int>::err(cgs::Error("fail")).map([](int v) { return v * 2; });
    EXPECT_TRUE(propagated.is_err());
    EXPECT_EQ(propagated.error().message, "fail");
}

TEST(ResultVoidTest, Ok) {
    auto result = cgs::ok();
    EXPECT_TRUE(result.is_ok());
    EXPECT_FALSE(result.is_err());
}

TEST(ResultVoidTest, Error) {
    auto result = cgs::VoidResult::err(cgs::Error("void error"));
    EXPECT_FALSE(result.is_ok());
    EXPECT_TRUE(result.is_err());
    EXPECT_EQ(result.error().message, "void error");
}
