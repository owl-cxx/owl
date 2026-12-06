#include <gtest/gtest.h>

#include <cstdint>
#include <optional>

#include <owl/extract/parse.h>

TEST(Parse, SignedIntegerTakesOneOptionalSign) {
    EXPECT_EQ(owl::fromString<int>("42"), 42);
    EXPECT_EQ(owl::fromString<int>("+42"), 42);
    EXPECT_EQ(owl::fromString<int>("-42"), -42);
    EXPECT_EQ(owl::fromString<int>("+-5"), std::nullopt);
    EXPECT_EQ(owl::fromString<int>("-+5"), std::nullopt);
    EXPECT_EQ(owl::fromString<int>("++5"), std::nullopt);
    EXPECT_EQ(owl::fromString<int>("+"), std::nullopt);
    EXPECT_EQ(owl::fromString<int>(""), std::nullopt);
}

TEST(Parse, UnsignedIntegerTakesNoSign) {
    EXPECT_EQ(owl::fromString<std::uint32_t>("42"), 42u);
    EXPECT_EQ(owl::fromString<std::uint32_t>("+42"), std::nullopt);
    EXPECT_EQ(owl::fromString<std::uint32_t>("-1"), std::nullopt);
}

TEST(Parse, IntegerMustBeConsumedWhole) {
    EXPECT_EQ(owl::fromString<int>("42abc"), std::nullopt);
    EXPECT_EQ(owl::fromString<int>(" 42"), std::nullopt);
}
