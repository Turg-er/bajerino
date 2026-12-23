// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "util/DisplayTime.hpp"

#include "common/Channel.hpp"
#include "controllers/accounts/AccountController.hpp"
#include "messages/layouts/MessageLayout.hpp"
#include "messages/MessageBuilder.hpp"
#include "mocks/BaseApplication.hpp"
#include "mocks/TwitchIrcServer.hpp"
#include "singletons/Settings.hpp"
#include "singletons/WindowManager.hpp"
#include "Test.hpp"
#include "widgets/helper/ChannelView.hpp"

#include <QCoreApplication>

using namespace chatterino;

namespace {

class MockApplication : public mock::BaseApplication
{
public:
    MockApplication()
        : windowManager(this->args_, this->paths_, this->settings, this->theme,
                        this->fonts)
    {
    }

    ~MockApplication() override
    {
        this->settings.timeZone.resetToDefaultValue();
    }

    WindowManager *getWindows() override
    {
        return &this->windowManager;
    }

    AccountController *getAccounts() override
    {
        return &this->accounts;
    }

    ITwitchIrcServer *getTwitch() override
    {
        return &this->twitch;
    }

    AccountController accounts;
    mock::MockTwitchIrcServer twitch;
    WindowManager windowManager;
};

QDateTime fromISO(const char *iso)
{
    return QDateTime::fromString(iso, Qt::ISODate);
}

}  // namespace

TEST(DisplayTime, convert)
{
    MockApplication app;
    const auto convert = [&](const char *zone, const char *iso) {
        app.settings.timeZone = zone;
        return toDisplayTime(fromISO(iso)).toString("yyyy-MM-dd HH:mm");
    };

    EXPECT_EQ(convert("Asia/Tokyo", "2026-12-23T20:30:00Z"),
              "2026-12-24 05:30");
    // with and without daylight saving time
    EXPECT_EQ(convert("America/New_York", "2026-01-15T12:00:00Z"),
              "2026-01-15 07:00");
    EXPECT_EQ(convert("America/New_York", "2026-07-15T12:00:00Z"),
              "2026-07-15 08:00");
    // falls back to the system's time zone, which is UTC in tests
    EXPECT_EQ(convert("", "2026-07-15T12:00:00Z"), "2026-07-15 12:00");
    EXPECT_EQ(convert("Not/A_Zone", "2026-07-15T12:00:00Z"),
              "2026-07-15 12:00");
}

TEST(DisplayTime, messageInChatFollowsSetting)
{
    MockApplication app;

    auto channel = std::make_shared<Channel>("test", Channel::Type::None);
    channel->addMessage(
        makeSystemMessage("foo", fromISO("2026-07-15T12:34:00Z")),
        MessageContext::Original);

    ChannelView view(nullptr);
    view.resize(600, 400);
    view.setChannel(channel);
    view.show();

    const auto shownText = [&] {
        QCoreApplication::processEvents();
        QString text;
        view.getMessagesSnapshot().at(0)->addSelectionText(text);
        return text.trimmed();
    };

    EXPECT_EQ(shownText(), "12:34 foo");
    app.settings.timeZone = "America/New_York";
    EXPECT_EQ(shownText(), "8:34 foo");
    app.settings.timeZone = "Asia/Tokyo";
    EXPECT_EQ(shownText(), "21:34 foo");
}
