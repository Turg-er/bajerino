// SPDX-FileCopyrightText: 2026 Contributors to Bajerino
//
// SPDX-License-Identifier: MIT

#include "util/Crypto.hpp"

#include "Test.hpp"

using namespace chatterino;
using namespace Qt::StringLiterals;

TEST(Crypto, RoundTrip)
{
    for (const auto &text : {u"a"_s, u"hello world"_s, u"öäü 😂 한국어"_s})
    {
        auto message = encryptMessage(text, u"password");
        EXPECT_NE(message, text);
        EXPECT_TRUE(isMaybeEncrypted(message));
        EXPECT_TRUE(decryptMessage(message, u"password"));
        EXPECT_EQ(message, text);
    }
}

TEST(Crypto, PlainTextIsNotEncrypted)
{
    auto message = u"just a regular message that is longer than the minimum"_s;
    const auto original = message;
    EXPECT_FALSE(isMaybeEncrypted(message));
    EXPECT_FALSE(decryptMessage(message, u"password"));
    EXPECT_EQ(message, original);
}

TEST(Crypto, WrongPasswordDoesNotShowGarbage)
{
    // The padding happens to be valid for about 1 in 256 messages.
    const auto text = u"a longer message that spans multiple AES blocks"_s;
    for (int i = 0; i < 4096; i++)
    {
        const auto encrypted = encryptMessage(text, u"password");
        auto message = encrypted;
        EXPECT_FALSE(decryptMessage(message, u"wrong password"));
        EXPECT_EQ(message, encrypted);
    }
}
