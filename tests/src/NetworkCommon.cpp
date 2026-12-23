// SPDX-FileCopyrightText: 2021 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "common/network/NetworkCommon.hpp"

#include "common/network/NetworkPrivate.hpp"
#include "Test.hpp"

using namespace chatterino;

TEST(NetworkCommon, parseHeaderList1)
{
    const QString input = "Authorization:secretKey;NextHeader:boo";
    const std::vector<std::pair<QByteArray, QByteArray>> expected = {
        {"Authorization", "secretKey"},
        {"NextHeader", "boo"},
    };

    const auto actual = parseHeaderList(input);

    ASSERT_EQ(expected, actual);
}

TEST(NetworkCommon, parseHeaderListTrimmed)
{
    const QString input = "Authorization:  secretKey; NextHeader   :boo";
    const std::vector<std::pair<QByteArray, QByteArray>> expected = {
        {"Authorization", "secretKey"},
        {"NextHeader", "boo"},
    };

    const auto actual = parseHeaderList(input);

    ASSERT_EQ(expected, actual);
}

TEST(NetworkCommon, parseHeaderListColonInValue)
{
    // The input values first header pair contains an invalid value, too many colons. We expect this value to be skipped
    const QString input = "Authorization:  secretKey:hehe; NextHeader   :boo";
    const std::vector<std::pair<QByteArray, QByteArray>> expected = {
        {"Authorization", "secretKey:hehe"},
        {"NextHeader", "boo"},
    };

    const auto actual = parseHeaderList(input);

    ASSERT_EQ(expected, actual);
}

TEST(NetworkCommon, parseHeaderListBadPair)
{
    // The input values first header pair doesn't have a colon, so we don't know where the header name and value start/end
    const QString input = "Authorization  secretKeybad; NextHeader   :boo";
    const std::vector<std::pair<QByteArray, QByteArray>> expected = {
        {"NextHeader", "boo"},
    };

    const auto actual = parseHeaderList(input);

    ASSERT_EQ(expected, actual);
    ASSERT_EQ(1, actual.size());
}

TEST(NetworkCommon, IsTwitchUrl)
{
    using network::detail::isTwitchUrl;

    EXPECT_TRUE(isTwitchUrl(QUrl("https://twitch.tv/forsen")));
    EXPECT_TRUE(isTwitchUrl(QUrl("https://gql.twitch.tv/gql")));
    EXPECT_TRUE(isTwitchUrl(QUrl("https://API.Twitch.TV/helix/users")));
    EXPECT_FALSE(isTwitchUrl(QUrl("https://static-cdn.jtvnw.net/a.png")));
    EXPECT_FALSE(isTwitchUrl(QUrl("https://nottwitch.tv/")));
    EXPECT_FALSE(isTwitchUrl(QUrl("https://twitch.tv.example.com/")));
    EXPECT_FALSE(isTwitchUrl(QUrl("https://7tv.io/v3/users/twitch/1")));
}

TEST(NetworkCommon, NeedsTwitchProxy)
{
    using network::detail::needsTwitchProxy;

    QNetworkRequest anonymous{QUrl("https://www.twitch.tv/forsen")};
    QNetworkRequest authed{QUrl("https://gql.twitch.tv/gql")};
    authed.setRawHeader("Authorization", "OAuth token");
    QNetworkRequest thirdParty{QUrl("https://7tv.io/v3/gql")};
    thirdParty.setRawHeader("Authorization", "Bearer token");

    // BAJERINO_PROXY_TWITCH
    EXPECT_TRUE(needsTwitchProxy(anonymous, false));
    EXPECT_TRUE(needsTwitchProxy(authed, false));
    EXPECT_FALSE(needsTwitchProxy(thirdParty, false));

    // BAJERINO_PROXY_TWITCH_AUTHED_ONLY
    EXPECT_FALSE(needsTwitchProxy(anonymous, true));
    EXPECT_TRUE(needsTwitchProxy(authed, true));
    EXPECT_FALSE(needsTwitchProxy(thirdParty, true));
}
