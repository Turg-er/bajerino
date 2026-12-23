// SPDX-FileCopyrightText: 2024 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "widgets/splits/SplitInput.hpp"

#include "common/Literals.hpp"
#include "controllers/accounts/AccountController.hpp"
#include "controllers/commands/Command.hpp"
#include "controllers/commands/CommandController.hpp"
#include "controllers/completion/TabCompletionModel.hpp"
#include "controllers/hotkeys/Hotkey.hpp"
#include "controllers/hotkeys/HotkeyController.hpp"
#include "controllers/plugins/PluginController.hpp"
#include "controllers/recording/ChatRecordingController.hpp"
#include "messages/Emote.hpp"
#include "messages/MessageElement.hpp"
#include "mocks/BaseApplication.hpp"
#include "mocks/Channel.hpp"
#include "mocks/EmoteController.hpp"
#include "mocks/Helix.hpp"
#include "mocks/TwitchIrcServer.hpp"
#include "providers/bttv/BttvEmotes.hpp"
#include "providers/ffz/FfzEmotes.hpp"
#include "providers/seventv/SeventvEmotes.hpp"
#include "providers/seventv/SeventvPersonalEmotes.hpp"
#include "providers/twitch/TwitchAccount.hpp"
#include "providers/twitch/TwitchChannel.hpp"
#include "singletons/Fonts.hpp"
#include "singletons/Paths.hpp"
#include "singletons/Settings.hpp"
#include "singletons/Theme.hpp"
#include "singletons/WindowManager.hpp"
#include "Test.hpp"
#include "TwitchChannelTestAccess.hpp"
#include "util/Crypto.hpp"
#include "util/MultiChannel.hpp"
#include "widgets/buttons/SvgButton.hpp"
#include "widgets/dialogs/PollDialog.hpp"
#include "widgets/helper/ChannelView.hpp"
#include "widgets/helper/NotebookTab.hpp"
#include "widgets/helper/ResizingTextEdit.hpp"
#include "widgets/listview/GenericListView.hpp"
#include "widgets/Notebook.hpp"
#include "widgets/Scrollbar.hpp"
#include "widgets/splits/InputCompletionItem.hpp"
#include "widgets/splits/InputCompletionPopup.hpp"
#include "widgets/splits/PinnedMessageWidget.hpp"
#include "widgets/splits/Split.hpp"
#include "widgets/splits/SplitContainer.hpp"
#include "widgets/splits/SplitHeader.hpp"

#include <QApplication>
#include <QCheckBox>
#include <QCompleter>
#include <QDebug>
#include <QDialog>
#include <QDialogButtonBox>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPushButton>
#include <QString>

#include <algorithm>
#include <array>
#include <initializer_list>
#include <tuple>

using namespace chatterino;
using namespace chatterino::literals;
using ::testing::Exactly;

namespace {

class HeaderTestTwitchServer : public mock::MockTwitchIrcServer
{
public:
    ChannelPtr getOrAddChannel(const QString &name) override
    {
        return this->getChannelOrEmpty(name);
    }
};

class TestableSplitInput : public SplitInput
{
public:
    using SplitInput::SplitInput;
    using SplitInput::ui_;
    using SplitInput::updateActionRowCompactness;
};

class MockApplication : public mock::BaseApplication
{
public:
    MockApplication()
        : windowManager(this->args_, this->paths_, this->settings, this->theme,
                        this->fonts)
        , commands(this->paths_)
    {
    }

    HotkeyController *getHotkeys() override
    {
        return &this->hotkeys;
    }

    WindowManager *getWindows() override
    {
        return &this->windowManager;
    }

    AccountController *getAccounts() override
    {
        return &this->accounts;
    }

    CommandController *getCommands() override
    {
        return &this->commands;
    }

    EmoteController *getEmotes() override
    {
        return &this->emotes;
    }

    ITwitchIrcServer *getTwitch() override
    {
        return &this->twitch;
    }

    HeaderTestTwitchServer twitch;

    BttvEmotes *getBttvEmotes() override
    {
        return &this->bttv;
    }

    FfzEmotes *getFfzEmotes() override
    {
        return &this->ffz;
    }

    SeventvEmotes *getSeventvEmotes() override
    {
        return &this->seventv;
    }

    SeventvPersonalEmotes *getSeventvPersonalEmotes() override
    {
        return &this->personalEmotes;
    }

    ChatRecordingController *getChatRecordings() override
    {
        return this->recordings.get();
    }

    std::unique_ptr<ChatRecordingController> recordings;

    SeventvPersonalEmotes personalEmotes;
    BttvEmotes bttv;
    FfzEmotes ffz;
    SeventvEmotes seventv;

#ifdef CHATTERINO_HAVE_PLUGINS
    PluginController *getPlugins() override
    {
        return &this->plugins;
    }

    PluginController plugins{this->paths_};
#endif

    HotkeyController hotkeys;
    WindowManager windowManager;
    AccountController accounts;
    CommandController commands;
    mock::EmoteController emotes;
};

class TestSplitInput : public SplitInput
{
public:
    using SplitInput::insertCompletionText;
    using SplitInput::SplitInput;

    void undoInput()
    {
        this->ui_.textEdit->undo();
    }

    bool completionPopupBlocksSendShortcut(const QString &text)
    {
        this->showCompletionPopup(text, CompletionKind::User);
        QKeyEvent event(QEvent::ShortcutOverride, Qt::Key_Return,
                        Qt::NoModifier);
        event.ignore();
        this->eventFilter(this, &event);
        return event.isAccepted();
    }
};

class SplitInputCompletionTest : public ::testing::Test
{
public:
    MockApplication mockApplication;
    Split split{nullptr};
    TestSplitInput input{&this->split};
};

std::shared_ptr<Message> makeReplyableMessage(QString id, QString user,
                                              const QString &text = "message")
{
    auto message = std::make_shared<Message>();
    message->id = std::move(id);
    message->loginName = user;
    message->displayName = std::move(user);
    message->timestamp = QDateTime::currentDateTime();
    message->elements.emplace_back(
        std::make_unique<TextElement>(text, MessageElementFlag::Text));
    return message;
}

class SplitInputTest
    : public ::testing::TestWithParam<std::tuple<QString, QString>>
{
public:
    SplitInputTest()
        : split(new Split(nullptr))
        , input(this->split)
    {
    }

    MockApplication mockApplication;
    Split *split;
    SplitInput input;
};

}  // namespace

TEST(PinnedMessageWidget, PreservesEncryptedPinsAndManualVisibility)
{
    MockApplication app;
    testing::NiceMock<mock::Helix> helix;
    initializeHelix(&helix);
    app.settings.encryptionKey = u"pin-regression-key"_s;
    app.settings.alwaysShowPinnedMessage = true;
    // Exercise expansion with a top-level widget as well as a split child.
    app.settings.alwaysExpandPinnedMessages = true;
    auto channel = std::make_shared<TwitchChannel>(u"pajlada"_s);
    PinnedMessageWidget banner;
    banner.resize(400, 180);
    banner.setChannel(channel.get());
    EXPECT_TRUE(banner.isHidden());

    TwitchChannel::PinnedMessage pin;
    pin.messageID = u"pin-1"_s;
    pin.messageText =
        encryptMessage(u"private pinned message", u"pin-regression-key");
    pin.startsAt = QDateTime::currentDateTimeUtc();
    pin.sender.login = u"sender"_s;
    pin.pinnedBy.login = u"moderator"_s;
    channel->setPinnedMessage(pin);
    EXPECT_TRUE(banner.hasPinnedMessage());
    EXPECT_FALSE(banner.isHidden());
    const auto labels = banner.findChildren<QLabel *>();
    EXPECT_TRUE(
        std::any_of(labels.begin(), labels.end(), [](const auto *label) {
            return label->text() == u"private pinned message";
        }));
    EXPECT_TRUE(
        std::any_of(labels.begin(), labels.end(), [](const auto *label) {
            return label->toolTip() == u"Encrypted" && !label->isHidden();
        }));

    banner.toggleUserPinned();
    banner.refreshLayout();
    EXPECT_TRUE(banner.isHidden());
    EXPECT_FALSE(banner.hasPinnedMessage());

    pin.messageID = u"pin-2"_s;
    channel->setPinnedMessage(pin);
    EXPECT_FALSE(banner.isHidden());
    EXPECT_TRUE(banner.hasPinnedMessage());

    pin.messageID = u"expired-pin"_s;
    pin.endsAt = QDateTime::currentDateTimeUtc().addSecs(-1);
    channel->setPinnedMessage(pin);
    EXPECT_TRUE(banner.isHidden());
    EXPECT_FALSE(banner.hasPinnedMessage());
    EXPECT_EQ(channel->getPinnedMessage(), nullptr);
}

TEST(SplitHeader, FollowButtonTracksSingleChannelAndStaysHiddenForMultiChannel)
{
    MockApplication app;
    testing::NiceMock<mock::Helix> helix;
    initializeHelix(&helix);
    auto account = std::make_shared<TwitchAccount>("viewer", "native-token",
                                                   "client", "42");
    app.accounts.twitch.accounts.append(account);
    app.accounts.twitch.currentUsername = "viewer";
    app.accounts.twitch.load();
    app.settings.moltorinoAuthAccounts = R"([{
        "userId":"42", "login":"viewer", "token":"saved-token", "valid":true
    }])";
    app.settings.showFollowButtonInSplitHeader = true;

    auto channel = std::make_shared<TwitchChannel>(u"pajlada"_s);
    app.twitch.mockChannels[channel->getName()] = channel;
    Split split(nullptr);
    split.setChannel(IndirectChannel{channel});
    auto *header = new SplitHeader(&split);
    const auto buttons = header->findChildren<SvgButton *>();
    const auto follow =
        std::find_if(buttons.begin(), buttons.end(), [](auto *button) {
            return button->toolTip() == u"Follow pajlada";
        });
    ASSERT_NE(follow, buttons.end());
    EXPECT_FALSE((*follow)->isHidden());
    channel->setFollowingStatus(true);
    EXPECT_EQ((*follow)->toolTip(), u"Unfollow pajlada"_s);

    const std::array<MultiChannel::Spec, 1> specs{{
        {.platform = MultiChannel::Platform::Twitch, .name = u"pajlada"_s},
    }};
    auto multi = std::make_shared<MultiChannel>(
        specs, MultiChannelIndicatorMode::PlatformBadgeIfUnselected);
    split.setChannel(IndirectChannel{multi});
    EXPECT_TRUE((*follow)->isHidden());
    channel->setFollowingStatus(false);
    EXPECT_TRUE((*follow)->isHidden());

    split.setChannel(IndirectChannel{channel});
    EXPECT_FALSE((*follow)->isHidden());
    EXPECT_EQ((*follow)->toolTip(), u"Follow pajlada"_s);
}

TEST(PollDialog, CreatesPollUsingNativeAccountAndHelix)
{
    MockApplication app;
    testing::NiceMock<mock::Helix> helix;
    initializeHelix(&helix);
    auto account = std::make_shared<TwitchAccount>(
        "broadcaster", "native-token", "client", "42");
    app.accounts.twitch.accounts.append(account);
    app.accounts.twitch.currentUsername = "broadcaster";
    app.accounts.twitch.load();

    auto channel = std::make_shared<TwitchChannel>(u"broadcaster"_s);
    TwitchChannelTestAccess::setRoomId(*channel, u"42"_s);
    PollDialog dialog(channel.get());
    auto *title = dialog.findChild<QLineEdit *>(u"PollTitleInput"_s);
    const auto choices = dialog.findChildren<QLineEdit *>(u"PollOptionInput"_s);
    auto *start = dialog.findChild<QPushButton *>(u"PollCreateStartButton"_s);
    ASSERT_NE(title, nullptr);
    ASSERT_GE(choices.size(), 2);
    ASSERT_NE(start, nullptr);
    title->setText(u"Use the native account?"_s);
    choices[0]->setText(u"Yes"_s);
    choices[1]->setText(u"No"_s);

    EXPECT_CALL(
        helix, createPoll(QString("42"), QString("Use the native account?"),
                          (QStringList{"Yes", "No"}), std::chrono::seconds(120),
                          0, testing::_, testing::_))
        .Times(1);
    start->click();
}

TEST_F(SplitInputCompletionTest, SelectReplyTarget)
{
    auto channel = std::make_shared<TwitchChannel>("test");
    this->split.setChannel(IndirectChannel{channel});

    const auto older = makeReplyableMessage("1", "older");
    auto notReplyable = makeReplyableMessage("2", "system");
    notReplyable->flags.set(MessageFlag::System);
    const auto newer = makeReplyableMessage("3", "newer");
    channel->addMessage(older, MessageContext::Repost);
    channel->addMessage(notReplyable, MessageContext::Repost);
    channel->addMessage(newer, MessageContext::Repost);

    auto &view = this->split.getChannelView();
    auto &input = this->split.getInput();

    // Pressing older without an active reply selects the newest message.
    view.navigateReplyTarget(nullptr, ReplyTargetDirection::Older);
    EXPECT_EQ(input.getInputText(), "@newer ");

    // Skip messages that cannot be replied to.
    view.navigateReplyTarget(newer, ReplyTargetDirection::Older);
    EXPECT_EQ(input.getInputText(), "@older ");

    // Pressing older at the oldest message does nothing.
    view.navigateReplyTarget(older, ReplyTargetDirection::Older);
    EXPECT_EQ(input.getInputText(), "@older ");

    // Pressing newer selects the next replyable message.
    view.navigateReplyTarget(older, ReplyTargetDirection::Newer);
    EXPECT_EQ(input.getInputText(), "@newer ");

    // Moving past the newest replyable message clears the reply.
    view.navigateReplyTarget(newer, ReplyTargetDirection::Newer);
    EXPECT_TRUE(input.getInputText().isEmpty());
}

TEST_F(SplitInputCompletionTest, ReplyTargetScrolling)
{
    auto channel = std::make_shared<TwitchChannel>("test");
    this->split.setChannel(IndirectChannel{channel});
    this->split.resize(500, 300);
    this->split.show();
    auto &view = this->split.getChannelView();
    view.resize(500, 250);
    view.show();

    std::vector<MessagePtr> messages;
    for (int i = 0; i < 30; ++i)
    {
        auto message = makeReplyableMessage(QString::number(i), "user");
        messages.push_back(message);
        channel->addMessage(message, MessageContext::Repost);
    }
    QApplication::processEvents();

    auto &scrollbar = view.getScrollBar();
    ASSERT_GT(scrollbar.getPageSize(), 0);
    scrollbar.scrollToBottom();

    // Navigate far enough back to scroll away from the latest messages.
    view.navigateReplyTarget(nullptr, ReplyTargetDirection::Older);
    for (int i = 29; i > 19; --i)
    {
        view.navigateReplyTarget(messages[i], ReplyTargetDirection::Older);
        QApplication::processEvents();
        QApplication::processEvents();
    }

    ASSERT_LT(scrollbar.getDesiredValue(), scrollbar.getBottom());

    // Moving towards newer messages scrolls only far enough to reveal them.
    bool adjustedScroll = false;
    for (int i = 19; i < 29; ++i)
    {
        const auto previousScroll = scrollbar.getDesiredValue();
        view.navigateReplyTarget(messages[i], ReplyTargetDirection::Newer);
        QApplication::processEvents();
        QApplication::processEvents();

        if (scrollbar.getDesiredValue() > previousScroll)
        {
            adjustedScroll = true;
            EXPECT_LT(scrollbar.getDesiredValue(), i + 1);
        }
    }
    EXPECT_TRUE(adjustedScroll);

    // Cancelling after navigating from the bottom returns to the bottom.
    this->split.getInput().setReply(nullptr, {});
    QApplication::processEvents();
    EXPECT_GE(scrollbar.getDesiredValue(), scrollbar.getBottom());

    // We do not force the view back to the selected target if the user
    // manually scrolls away
    view.navigateReplyTarget(nullptr, ReplyTargetDirection::Older);
    QApplication::processEvents();
    scrollbar.scrollToTop();
    QApplication::processEvents();
    QApplication::processEvents();
    EXPECT_EQ(scrollbar.getDesiredValue(), scrollbar.getMinimum());

    // After manually scrolling, cancelling the reply does not
    // return the view to the bottom
    this->split.getInput().setReply(nullptr, {});
    QApplication::processEvents();
    EXPECT_EQ(scrollbar.getDesiredValue(), scrollbar.getMinimum());
}

TEST_F(SplitInputCompletionTest, OversizedReplyTargetAlignsToTop)
{
    auto channel = std::make_shared<TwitchChannel>("test");
    this->split.setChannel(IndirectChannel{channel});
    this->split.resize(500, 300);
    this->split.show();
    auto &view = this->split.getChannelView();
    view.resize(500, 100);
    view.show();

    const auto oversized = makeReplyableMessage(
        "1", "oversized", QString("forsen ").repeated(200));
    const auto newer = makeReplyableMessage("2", "newer");
    channel->addMessage(oversized, MessageContext::Repost);
    channel->addMessage(newer, MessageContext::Repost);
    QApplication::processEvents();

    auto &scrollbar = view.getScrollBar();
    scrollbar.scrollToBottom();

    // An oversized target cannot be fully shown, so align it to the top.
    view.navigateReplyTarget(nullptr, ReplyTargetDirection::Older);
    view.navigateReplyTarget(newer, ReplyTargetDirection::Older);
    QApplication::processEvents();
    QApplication::processEvents();

    EXPECT_EQ(scrollbar.getDesiredValue(), scrollbar.getMinimum());
}

TEST(SplitInput, SetWhisperTarget)
{
    MockApplication app;
    Split split{nullptr};
    TestSplitInput input{&split};
    auto *edit = input.findChild<QTextEdit *>();
    ASSERT_NE(edit, nullptr);

    input.insertText("please stop whispering me");
    auto cursor = edit->textCursor();
    cursor.setPosition(6);
    cursor.setPosition(11, QTextCursor::KeepAnchor);
    edit->setTextCursor(cursor);

    // Prepending keeps existing input text, and does not replace selected text
    input.setWhisperTarget("forsen");
    EXPECT_EQ(input.getInputText(), "/w forsen please stop whispering me");
    EXPECT_EQ(edit->textCursor().position(), input.getInputText().size());

    // Undo removes the prefix without clearing undo history
    input.undoInput();
    EXPECT_EQ(input.getInputText(), "please stop whispering me");
    input.undoInput();
    EXPECT_TRUE(input.getInputText().isEmpty());
}

TEST(SplitInput, SetWhisperTargetWithEmptyInput)
{
    MockApplication app;
    Split split{nullptr};
    TestSplitInput input{&split};

    input.setWhisperTarget("forsen");
    EXPECT_EQ(input.getInputText(), "/w forsen ");
}

TEST(SplitInput, RepeatedWhisperTarget)
{
    MockApplication app;
    Split split{nullptr};
    TestSplitInput input{&split};

    input.insertText("please stop whispering me");
    input.setWhisperTarget("forsen");
    input.setWhisperTarget("forsen");
    EXPECT_EQ(input.getInputText(), "/w forsen please stop whispering me");
}

TEST(SplitInput, ChangeWhisperTarget)
{
    MockApplication app;
    Split split{nullptr};
    TestSplitInput input{&split};

    input.insertText(".w pajlada FeelsDankMan");
    input.setWhisperTarget("forsen");
    EXPECT_EQ(input.getInputText(), "/w forsen FeelsDankMan");

    input.undoInput();
    EXPECT_EQ(input.getInputText(), ".w pajlada FeelsDankMan");
}

TEST(SplitInput, SetWhisperTargetWithoutMessage)
{
    MockApplication app;
    Split split{nullptr};
    TestSplitInput input{&split};

    for (const auto &text : {"/w", "/w ", "/w pajlada", ".w pajlada "})
    {
        input.setInputText(text);
        input.setWhisperTarget("forsen");
        EXPECT_EQ(input.getInputText(), "/w forsen ") << text;
    }
}

namespace chatterino {

class PopupCycleFixture : public ::testing::Test
{
public:
    PopupCycleFixture()
        : input(this->split.getInput())
    {
        this->app.settings.mentionUsersWithComma.setValue(true);
    }

    void setChannel(ChannelPtr channel)
    {
        this->split.setChannel(IndirectChannel(std::move(channel)));
        this->split.show();
    }

    void setChatters(std::initializer_list<QString> names)
    {
        auto channel = std::make_shared<TwitchChannel>("forsen");
        for (const auto &name : names)
        {
            channel->addRecentChatter(name);
        }
        this->setChannel(channel);
    }

    void setEmotes(std::initializer_list<QString> names, bool zeroWidth = false)
    {
        auto emotes = std::make_shared<EmoteMap>();
        for (const auto &name : names)
        {
            auto emote = std::make_shared<Emote>();
            emote->name = EmoteName{name};
            emote->zeroWidth = zeroWidth;
            emotes->emplace(emote->name, std::move(emote));
        }
        auto channel = std::make_shared<TwitchChannel>("forsen");
        channel->setBttvEmotes(std::move(emotes));
        this->setChannel(channel);
    }

    ResizingTextEdit *edit() const
    {
        return this->input.ui_.textEdit;
    }

    InputCompletionPopup *popup()
    {
        return this->input.inputCompletionPopup_;
    }

    void showUserPopup(const QString &text)
    {
        this->input.showCompletionPopup(text, CompletionKind::User);
    }

    GenericListView *list()
    {
        auto *result = this->popup();
        return result ? result->ui_.listView : nullptr;
    }

    void pressTab() const
    {
        QKeyEvent tab(QEvent::KeyPress, Qt::Key_Tab, Qt::NoModifier, "\t");
        QApplication::sendEvent(this->edit(), &tab);
    }

    void pressBacktab() const
    {
        QKeyEvent backtab(QEvent::KeyPress, Qt::Key_Backtab, Qt::ShiftModifier);
        QApplication::sendEvent(this->edit(), &backtab);
    }

    MockApplication app;
    Split split{nullptr};
    SplitInput &input;
};

}  // namespace chatterino

TEST_F(SplitInputCompletionTest, EmoteCompletionPreservesUndoHistory)
{
    this->input.insertText("don't ping him :paja");
    ASSERT_EQ("don't ping him :paja", this->input.getInputText());

    this->input.insertCompletionText("pajaGIGA");
    ASSERT_EQ("don't ping him pajaGIGA ", this->input.getInputText());

    this->input.undoInput();
    EXPECT_EQ("don't ping him :paja", this->input.getInputText());
    this->input.undoInput();
    EXPECT_TRUE(this->input.getInputText().isEmpty());
}

TEST_F(SplitInputCompletionTest, UsernameCompletionPreservesUndoHistory)
{
    this->input.insertText("boring game @fors");
    ASSERT_EQ("boring game @fors", this->input.getInputText());

    this->input.insertCompletionText("forsen");
    ASSERT_EQ("boring game @forsen ", this->input.getInputText());

    this->input.undoInput();
    EXPECT_EQ("boring game @fors", this->input.getInputText());
    this->input.undoInput();
    EXPECT_TRUE(this->input.getInputText().isEmpty());
}

TEST_F(SplitInputCompletionTest, EmptyPopupDoesNotBlockSendShortcut)
{
    auto channel = std::make_shared<TwitchChannel>("forsen");
    channel->addRecentChatter("pajlada");
    this->split.setChannel(IndirectChannel{channel});

    // An empty completion popup does not block the send shortcut.
    EXPECT_FALSE(this->input.completionPopupBlocksSendShortcut("@nothing"));

    // A matching completion still takes priority over sending.
    EXPECT_TRUE(this->input.completionPopupBlocksSendShortcut("@paj"));
}

TEST_F(PopupCycleFixture, CustomSendShortcutWorksWithEmptyPopup)
{
    class RecordingChannel : public mock::MockChannel
    {
    public:
        RecordingChannel()
            : mock::MockChannel("forsen")
        {
        }

        void sendMessage(const QString &message) override
        {
            this->sentMessages.append(message);
        }

        QStringList sentMessages;
    };

    this->app.hotkeys.replaceHotkey(
        "send message",
        std::make_shared<Hotkey>(HotkeyCategory::SplitInput, QKeySequence("F6"),
                                 "sendMessage", std::vector<QString>{},
                                 "send message"));
    this->app.hotkeys.onItemsUpdated.invoke();
    auto channel = std::make_shared<RecordingChannel>();
    this->setChannel(channel);
    QApplication::setActiveWindow(&this->split);
    this->edit()->setFocus();
    QApplication::processEvents();
    ASSERT_TRUE(this->edit()->hasFocus());

    const auto pressSend = [this] {
        QKeyEvent press(QEvent::KeyPress, Qt::Key_F6, Qt::NoModifier);
        QApplication::sendEvent(this->edit(), &press);
        QKeyEvent release(QEvent::KeyRelease, Qt::Key_F6, Qt::NoModifier);
        QApplication::sendEvent(this->edit(), &release);
        QApplication::processEvents();
    };

    // The custom binding sends normally without a popup
    this->input.insertText("hello");
    pressSend();
    ASSERT_EQ(channel->sentMessages, QStringList{"hello"});
    ASSERT_TRUE(this->input.getInputText().isEmpty());

    // An empty popup doesn't block the custom send binding
    this->input.insertText("@zznothingmatches");
    this->showUserPopup("@zznothingmatches");
    ASSERT_NE(this->popup(), nullptr);
    QApplication::setActiveWindow(&this->split);
    this->edit()->setFocus();
    this->popup()->show();
    ASSERT_TRUE(this->edit()->hasFocus());
    ASSERT_TRUE(this->popup()->isVisible());
    ASSERT_EQ(this->list()->model()->rowCount(), 0);
    pressSend();
    EXPECT_EQ(channel->sentMessages,
              (QStringList{"hello", "@zznothingmatches"}));
    EXPECT_TRUE(this->input.getInputText().isEmpty());
}

TEST_F(PopupCycleFixture, UsernameSelectionCyclesWithTab)
{
    this->setChatters({"zzpopupfirst", "zzpopupsecond"});
    ASSERT_NE(this->edit(), nullptr);

    this->input.insertText("@zzpopup");
    auto *list = this->list();
    ASSERT_NE(list, nullptr);
    ASSERT_TRUE(this->popup()->isVisible());
    ASSERT_EQ(list->model()->rowCount(), 2);
    list->setCurrentIndex(list->model()->index(1, 0));
    const auto *selected = dynamic_cast<const InputCompletionItem *>(
        GenericListItem::fromVariant(list->currentIndex().data()));
    ASSERT_NE(selected, nullptr);
    const auto selectedText = "@" + selected->insertionText() + ", ";

    // The first tab accepts the selected username
    this->pressTab();
    const auto first = this->input.getInputText();
    EXPECT_EQ(first, selectedText);

    // Further tabs cycle through the popup usernames
    this->pressTab();
    const auto second = this->input.getInputText();
    EXPECT_TRUE(second == "@zzpopupfirst, " || second == "@zzpopupsecond, ");
    EXPECT_NE(second, first);
    this->pressTab();
    EXPECT_EQ(this->input.getInputText(), first);
    this->pressBacktab();
    EXPECT_EQ(this->input.getInputText(), second);
}

TEST_F(PopupCycleFixture, EnterAcceptanceCyclesWithTab)
{
    this->setChatters({"zzpopupfirst", "zzpopupsecond"});
    this->input.insertText("@zzpopup");
    auto *list = this->list();
    ASSERT_NE(list, nullptr);
    ASSERT_EQ(list->model()->rowCount(), 2);
    list->setCurrentIndex(list->model()->index(1, 0));

    // Enter accepts the popup item and tab continues through its list
    QKeyEvent enter(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier, "\r");
    QApplication::sendEvent(this->edit(), &enter);
    const auto first = this->input.getInputText();
    EXPECT_TRUE(first == "@zzpopupfirst, " || first == "@zzpopupsecond, ");
    this->pressTab();
    EXPECT_NE(this->input.getInputText(), first);
}

TEST_F(PopupCycleFixture, OneCharacterSelectionCyclesAfterClick)
{
    this->setEmotes({"⚽", "⚽more"}, true);
    this->input.insertText(":~⚽");
    auto *list = this->list();
    ASSERT_NE(list, nullptr);
    ASSERT_EQ(list->model()->rowCount(), 2);
    const auto *first = dynamic_cast<const InputCompletionItem *>(
        GenericListItem::fromVariant(list->model()->index(0, 0).data()));
    ASSERT_NE(first, nullptr);
    const auto selection = list->model()->index(
        first->insertionText() == QString::fromUtf8("⚽") ? 0 : 1, 0);
    const auto *selected = dynamic_cast<const InputCompletionItem *>(
        GenericListItem::fromVariant(selection.data()));
    ASSERT_NE(selected, nullptr);
    ASSERT_EQ(selected->insertionText(), QString::fromUtf8("⚽"));

    // Clicking a one-character result still allows tab to choose the next
    list->setCurrentIndex(selection);
    Q_EMIT list->clicked(selection);
    EXPECT_EQ(this->input.getInputText(), QString::fromUtf8("⚽ "));
    this->pressTab();
    EXPECT_EQ(this->input.getInputText(), QString::fromUtf8("⚽more "));
}

TEST_F(PopupCycleFixture, CompletionAfterNewlineKeepsPreviousLine)
{
    this->setChatters({"zzpopupfirst", "zzpopupsecond"});
    this->input.insertText("previous\n@zzpopup");
    auto *list = this->list();
    ASSERT_NE(list, nullptr);
    ASSERT_EQ(list->model()->rowCount(), 2);
    list->setCurrentIndex(list->model()->index(0, 0));

    // Cycling a completion on a new line keeps the text before the newline
    this->pressTab();
    const auto first = this->input.getInputText();
    ASSERT_TRUE(first.startsWith("previous\n@"));
    this->pressTab();
    const auto second = this->input.getInputText();
    EXPECT_TRUE(second.startsWith("previous\n@"));
    EXPECT_NE(second, first);
}

TEST_F(PopupCycleFixture, DuplicateEmoteNamesCycleOnce)
{
    this->setEmotes({"zzdupone", "zzduptwo"});
    auto duplicate = std::make_shared<Emote>();
    duplicate->name = EmoteName{"zzdupone"};
    auto globalEmotes = std::make_shared<EmoteMap>();
    globalEmotes->emplace(duplicate->name, duplicate);
    this->app.bttv.setEmotes(std::move(globalEmotes));

    this->input.insertText(":zzdup");
    auto *list = this->list();
    ASSERT_NE(list, nullptr);
    // The same emote name appears in both the channel and global results
    ASSERT_EQ(list->model()->rowCount(), 3);

    int lastDuplicateRow = -1;
    int duplicateCount = 0;
    for (int row = 0; row < list->model()->rowCount(); ++row)
    {
        const auto *item = dynamic_cast<const InputCompletionItem *>(
            GenericListItem::fromVariant(list->model()->index(row, 0).data()));
        ASSERT_NE(item, nullptr);
        if (item->insertionText() == "zzdupone")
        {
            lastDuplicateRow = row;
            ++duplicateCount;
        }
    }
    ASSERT_EQ(duplicateCount, 2);
    ASSERT_GE(lastDuplicateRow, 0);
    list->setCurrentIndex(list->model()->index(lastDuplicateRow, 0));

    // Selecting a duplicate skips the other copy on the next tab
    this->pressTab();
    EXPECT_EQ(this->input.getInputText(), "zzdupone ");
    this->pressTab();
    EXPECT_EQ(this->input.getInputText(), "zzduptwo ");
}

TEST_F(SplitInputCompletionTest, TabCompletionPreservesUndoHistory)
{
    ResizingTextEdit edit;
    QCompleter completer;
    edit.setCompleter(&completer);
    edit.insertPlainText("UR DONE BA");

    Q_EMIT completer.highlighted(QString("BAND "));
    ASSERT_EQ("UR DONE BAND ", edit.toPlainText());

    edit.undo();
    EXPECT_EQ("UR DONE BA", edit.toPlainText());
    edit.undo();
    EXPECT_TRUE(edit.toPlainText().isEmpty());
}

TEST_P(SplitInputTest, Reply)
{
    std::tuple<QString, QString> params = this->GetParam();
    auto [inputText, expected] = params;
    ASSERT_EQ("", this->input.getInputText());
    this->input.setInputText(inputText);
    ASSERT_EQ(inputText, this->input.getInputText());

    auto *message = new Message();
    message->displayName = "forsen";
    auto reply = MessagePtr(message);
    this->input.setReply(reply, {});
    QString actual = this->input.getInputText();
    ASSERT_EQ(expected, actual) << "Input text after setReply should be '"
                                << expected << "', but got '" << actual << "'";
}

TEST(SplitInput, EncryptedMessageLength)
{
    MockApplication app;
    testing::NiceMock<mock::Helix> helix;
    initializeHelix(&helix);
    app.settings.showMessageLength = true;
    app.settings.messageOverflow = MessageOverflow::Highlight;

    auto channel = std::make_shared<TwitchChannel>(u"pajlada"_s);
    Split split(nullptr);
    split.setChannel(IndirectChannel{channel});
    TestableSplitInput input(&split);
    auto *label = input.ui_.textEditLength;

    const auto setEncrypted = [&](bool encrypted) {
        app.settings.encryptionChannelStates =
            QHash<QString, bool>{{u"pajlada"_s, encrypted}};
    };
    const auto isRed = [&] {
        return label->styleSheet().contains(u"red");
    };
    // The start of the red part of the input, or -1
    const auto redFrom = [&] {
        for (const auto &selection : input.ui_.textEdit->extraSelections())
        {
            if (selection.format.foreground().color() == QColor(Qt::red))
            {
                return selection.cursor.selectionStart();
            }
        }
        return -1;
    };

    // not encrypted
    input.setInputText(QString(500, 'a'));
    EXPECT_EQ(label->text(), u"500");
    EXPECT_FALSE(isRed());

    // toggling updates the length without changing the input
    setEncrypted(true);
    EXPECT_EQ(label->text(), u"528");
    EXPECT_TRUE(isRed());
    EXPECT_EQ(redFrom(), 479);
    EXPECT_EQ(input.getInputText().size(), 500);
    setEncrypted(false);
    EXPECT_EQ(label->text(), u"500");
    EXPECT_FALSE(isRed());
    EXPECT_EQ(redFrom(), -1);
    setEncrypted(true);

    input.setInputText(QString(479, 'a'));
    EXPECT_EQ(label->text(), u"496");
    EXPECT_FALSE(isRed());
    EXPECT_EQ(redFrom(), -1);
    input.setInputText(QString(480, 'a'));
    EXPECT_EQ(label->text(), u"512");
    EXPECT_TRUE(isRed());
    EXPECT_EQ(redFrom(), 479);

    // characters that take up multiple bytes (3 and 4)
    input.setInputText(QString(159, u'한'));
    EXPECT_FALSE(isRed());
    input.setInputText(QString(160, u'한'));
    EXPECT_TRUE(isRed());
    EXPECT_EQ(redFrom(), 159);
    input.setInputText(u"😂"_s.repeated(119));
    EXPECT_FALSE(isRed());
    input.setInputText(u"😂"_s.repeated(120));
    EXPECT_TRUE(isRed());
    EXPECT_EQ(redFrom(), 119 * 2);

    // /d sends without encryption, /me is encrypted
    input.setInputText(u"/d "_s + QString(480, 'a'));
    EXPECT_FALSE(isRed());
    input.setInputText(u"/me "_s + QString(476, 'a'));
    EXPECT_TRUE(isRed());

    // /e always encrypts
    setEncrypted(false);
    input.setInputText(u"/e "_s + QString(479, 'a'));
    EXPECT_FALSE(isRed());
    input.setInputText(u"/e "_s + QString(480, 'a'));
    EXPECT_TRUE(isRed());
    EXPECT_EQ(redFrom(), 3 + 479);

    // the input is limited to what can be sent
    app.settings.messageOverflow = MessageOverflow::Prevent;
    setEncrypted(true);
    input.setInputText(QString(500, 'a'));
    EXPECT_EQ(input.getInputText().size(), 479);
    EXPECT_FALSE(isRed());
    input.setInputText(u"😂"_s.repeated(130));
    EXPECT_EQ(input.getInputText(), u"😂"_s.repeated(119));
    setEncrypted(false);
    input.setInputText(QString(510, 'a'));
    EXPECT_EQ(input.getInputText().size(), 500);
}

TEST(SplitInput, EscapeCancelsReply)
{
    MockApplication app;
    Split split(nullptr);
    auto &input = split.getInput();
    auto *edit = input.findChild<QTextEdit *>();
    ASSERT_NE(edit, nullptr);

    auto message = std::make_shared<Message>();
    message->displayName = "forsen";
    input.setReply(message, {});
    input.insertText("FeelsWeirdMan");
    ASSERT_EQ(input.getInputText(), "@forsen FeelsWeirdMan");

    split.show();
    split.activateWindow();
    edit->setFocus();
    QApplication::processEvents();

    QKeyEvent escape(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
    QApplication::sendEvent(edit, &escape);
    EXPECT_EQ(input.getInputText(), "FeelsWeirdMan");
}

TEST(SplitInput, ReboundCancelReplyShortcut)
{
    MockApplication app;
    app.hotkeys.replaceHotkey(
        "cancel reply",
        std::make_shared<Hotkey>(HotkeyCategory::SplitInput,
                                 QKeySequence("Ctrl+Alt+Y"), "cancelReply",
                                 std::vector<QString>{}, "cancel reply"));

    Split split(nullptr);
    auto &input = split.getInput();
    auto *edit = input.findChild<QTextEdit *>();
    ASSERT_NE(edit, nullptr);

    auto message = std::make_shared<Message>();
    message->displayName = "forsen";
    input.setReply(message, {});
    input.insertText("FeelsWeirdMan");

    split.show();
    split.activateWindow();
    edit->setFocus();
    QApplication::processEvents();

    // Escape no longer cancels replies after rebinding
    QKeyEvent escape(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
    QApplication::sendEvent(edit, &escape);
    EXPECT_EQ(input.getInputText(), "@forsen FeelsWeirdMan");

    QKeyEvent cancel(QEvent::KeyPress, Qt::Key_Y,
                     Qt::ControlModifier | Qt::AltModifier);
    QApplication::sendEvent(edit, &cancel);
    EXPECT_EQ(input.getInputText(), "FeelsWeirdMan");
}

TEST(SplitInput, EscapeClosesCompletionWithoutCancellingReply)
{
    MockApplication app;
    app.settings.emoteCompletionWithColon = true;
    Split split(nullptr);
    auto &input = split.getInput();
    auto *edit = input.findChild<QTextEdit *>();
    ASSERT_NE(edit, nullptr);

    split.show();
    split.activateWindow();
    edit->setFocus();
    QApplication::processEvents();

    auto message = std::make_shared<Message>();
    message->displayName = "forsen";
    input.setReply(message, {});
    input.insertText(":forsen");
    auto *window = input.findChild<BaseWindow *>();
    // NOLINTNEXTLINE(clazy-unneeded-cast)
    auto *popup = dynamic_cast<InputCompletionPopup *>(window);
    ASSERT_NE(popup, nullptr);
    ASSERT_TRUE(popup->isVisible());

    // Close completion before cancelling the reply
    QKeyEvent escape(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
    QApplication::sendEvent(edit, &escape);
    EXPECT_FALSE(popup->isVisible());
    EXPECT_EQ(input.getInputText(), "@forsen :forsen");
}

TEST(SplitInput, ReplyCommandCompletion)
{
    MockApplication app;
    app.commands.items.append(Command{"/slashreplycompletion", "test"});
    app.commands.items.append(Command{".dotreplycompletion", "test"});
    Split split(nullptr);
    SplitInput input(&split);
    auto *textEdit = input.findChild<QTextEdit *>();
    // NOLINTNEXTLINE(clazy-unneeded-cast)
    auto *edit = dynamic_cast<ResizingTextEdit *>(textEdit);
    ASSERT_NE(edit, nullptr);
    mock::MockChannel channel("forsen");
    edit->setCompleter(new QCompleter(channel.getCompletionModel(), edit));

    // Slash and dot commands can be completed in replies
    for (const auto &trigger :
         {QString("/slashreplycomp"), QString(".dotreplycomp")})
    {
        auto message = std::make_shared<Message>();
        message->displayName = "forsen";
        input.setInputText("");
        input.setReply(message, {});
        input.insertText(trigger);

        // Commands are completed at the first word after the reply prefix `@username `
        QKeyEvent tab(QEvent::KeyPress, Qt::Key_Tab, Qt::NoModifier);
        QApplication::sendEvent(edit, &tab);
        EXPECT_EQ(input.getInputText(), "@forsen " + trigger + "letion ");

        // Commands are not completed later than the first word after the prefix
        input.setInputText("@forsen test " + trigger);
        edit->moveCursor(QTextCursor::End);
        QApplication::sendEvent(edit, &tab);
        EXPECT_EQ(input.getInputText(), "@forsen test " + trigger);

        // Manually restoring an edited prefix does not restore reply completion
        input.setInputText("@forsenX " + trigger);
        input.setInputText("@forsen " + trigger);
        edit->moveCursor(QTextCursor::End);
        QApplication::sendEvent(edit, &tab);
        EXPECT_EQ(input.getInputText(), "@forsen " + trigger);

        // Normal command completion works after cancelling a reply
        input.setReply(message, {});
        input.setReply(nullptr, {});
        input.setInputText(trigger);
        edit->moveCursor(QTextCursor::End);
        QApplication::sendEvent(edit, &tab);
        EXPECT_EQ(input.getInputText(), trigger + "letion ");
    }
}

TEST(SplitInput, EmptyReplyUsernameCompletion)
{
    MockApplication app;
    app.settings.mentionUsersWithComma = true;
    app.settings.alwaysIncludeBroadcasterInUserCompletions = true;
    app.commands.items.append(Command{"/slashreplycompletion", "test"});
    Split split(nullptr);
    SplitInput input(&split);
    auto *textEdit = input.findChild<QTextEdit *>();
    // NOLINTNEXTLINE(clazy-unneeded-cast)
    auto *edit = dynamic_cast<ResizingTextEdit *>(textEdit);
    ASSERT_NE(edit, nullptr);
    TwitchChannel channel("forsen");
    edit->setCompleter(new QCompleter(channel.getCompletionModel(), edit));

    auto message = std::make_shared<Message>();
    message->displayName = "forsen";
    input.setReply(message, {});

    // Completing the username in an empty reply does not add a comma
    QKeyEvent tab(QEvent::KeyPress, Qt::Key_Tab, Qt::NoModifier);
    QApplication::sendEvent(edit, &tab);
    EXPECT_EQ(input.getInputText(), "@forsen ");

    // Reply completion still works after completing the prefix username
    input.insertText("/slashreplycomp");
    QApplication::sendEvent(edit, &tab);
    EXPECT_EQ(input.getInputText(), "@forsen /slashreplycompletion ");
}

TEST(SplitInput, ReplyBodyUsernameCompletion)
{
    MockApplication app;
    Split split(nullptr);
    SplitInput input(&split);
    auto *textEdit = input.findChild<QTextEdit *>();
    // NOLINTNEXTLINE(clazy-unneeded-cast)
    auto *edit = dynamic_cast<ResizingTextEdit *>(textEdit);
    ASSERT_NE(edit, nullptr);
    TwitchChannel channel("forsen");
    channel.addRecentChatter("pajlada");
    edit->setCompleter(new QCompleter(channel.getCompletionModel(), edit));

    auto message = std::make_shared<Message>();
    message->displayName = "forsen";
    input.setReply(message, {});

    for (bool mentionComma : {true, false})
    {
        app.settings.mentionUsersWithComma = mentionComma;

        // The first username in the reply body respects the comma setting
        input.setInputText("@forsen @paj");
        edit->moveCursor(QTextCursor::End);
        EXPECT_TRUE(input.isEditFirstWord());
        QKeyEvent tab(QEvent::KeyPress, Qt::Key_Tab, Qt::NoModifier);
        QApplication::sendEvent(edit, &tab);
        EXPECT_EQ(input.getInputText(),
                  mentionComma ? "@forsen @pajlada, " : "@forsen @pajlada ");

        // Usernames later in the reply body do not get a comma
        input.setInputText("@forsen test @paj");
        edit->moveCursor(QTextCursor::End);
        EXPECT_FALSE(input.isEditFirstWord());
        QApplication::sendEvent(edit, &tab);
        EXPECT_EQ(input.getInputText(), "@forsen test @pajlada ");
    }
}

TEST(SplitInput, ReplyPrefixFormatting)
{
    MockApplication app;
    Split split(nullptr);
    SplitInput input(&split);
    auto *edit = input.findChild<QTextEdit *>();
    ASSERT_NE(edit, nullptr);

    auto message = std::make_shared<Message>();
    message->displayName = "forsen";
    input.setReply(message, {});
    input.insertText("pretty much everywhere, it's gonna be hot");

    auto prefixFormatting = [&](const QString &prefix) {
        QList<QTextEdit::ExtraSelection> result;
        const auto selections = edit->extraSelections();
        for (const auto &selection : selections)
        {
            if (selection.cursor.selectionStart() == 0 &&
                selection.cursor.selectionEnd() == prefix.size())
            {
                result.append(selection);
            }
        }
        return result;
    };

    // Reply prefix is set when replying
    ASSERT_EQ(prefixFormatting("@forsen ").size(), 1);
    EXPECT_EQ(prefixFormatting("@forsen ").constFirst().cursor.selectedText(),
              "@forsen ");

    // Reply prefix uses the theme's placeholder colour
    EXPECT_EQ(
        prefixFormatting("@forsen ").constFirst().format.foreground().color(),
        app.theme.messages.textColors.chatPlaceholder);

    // The cursor stays in position after the message
    EXPECT_EQ(edit->textCursor().position(), input.getInputText().size());

    // Changing the reply target updates the prefix
    auto other = std::make_shared<Message>();
    other->displayName = "pajlada";
    input.setReply(other, {});
    ASSERT_EQ(prefixFormatting("@pajlada ").size(), 1);
    EXPECT_EQ(prefixFormatting("@pajlada ").constFirst().cursor.selectedText(),
              "@pajlada ");

    // Editing the prefix invalidates it
    input.setInputText("@pajladaX pajaBing");
    EXPECT_TRUE(prefixFormatting("@pajlada ").isEmpty());

    // Restoring the prefix manually does not restore it on our end
    input.setInputText("@pajlada pajaBing");
    EXPECT_TRUE(prefixFormatting("@pajlada ").isEmpty());

    // Cancelling the reply invalidates the prefix
    input.setReply(message, {});
    input.setReply(nullptr, {});
    EXPECT_TRUE(prefixFormatting("@forsen ").isEmpty());

    // Clearing the input invalidates the reply prefix
    input.setReply(message, {});
    input.setInputText("");
    EXPECT_TRUE(prefixFormatting("@forsen ").isEmpty());
}

INSTANTIATE_TEST_SUITE_P(
    SplitInput, SplitInputTest,
    testing::Values(
        // Ensure message is retained
        std::make_tuple<QString, QString>(
            // Pre-existing text in the input
            "Test message",
            // Expected text after replying to forsen
            "@forsen Test message "),

        // Ensure mention is stripped, no message
        std::make_tuple<QString, QString>(
            // Pre-existing text in the input
            "@forsen",
            // Expected text after replying to forsen
            "@forsen "),

        // Ensure mention with space is stripped, no message
        std::make_tuple<QString, QString>(
            // Pre-existing text in the input
            "@forsen ",
            // Expected text after replying to forsen
            "@forsen "),

        // Ensure mention is stripped, retain message
        std::make_tuple<QString, QString>(
            // Pre-existing text in the input
            "@forsen Test message",
            // Expected text after replying to forsen
            "@forsen Test message "),

        // Ensure mention with comma is stripped, no message
        std::make_tuple<QString, QString>(
            // Pre-existing text in the input
            "@forsen,",
            // Expected text after replying to forsen
            "@forsen "),

        // Ensure mention with comma is stripped, retain message
        std::make_tuple<QString, QString>(
            // Pre-existing text in the input
            "@forsen Test message",
            // Expected text after replying to forsen
            "@forsen Test message "),

        // Ensure mention with comma and space is stripped, no message
        std::make_tuple<QString, QString>(
            // Pre-existing text in the input
            "@forsen, ",
            // Expected text after replying to forsen
            "@forsen "),

        // Ensure it works with no message
        std::make_tuple<QString, QString>(
            // Pre-existing text in the input
            "",
            // Expected text after replying to forsen
            "@forsen ")));

TEST(ResizingTextEditTest, HeightForWidthUsesRequestedWidth)
{
    MockApplication mockApplication;

    ResizingTextEdit input;
    input.setPlainText(
        "this is a long enough message to wrap across multiple lines");

    auto wideHeight = static_cast<const QWidget &>(input).heightForWidth(320);
    auto narrowHeight = static_cast<const QWidget &>(input).heightForWidth(120);

    EXPECT_GT(narrowHeight, wideHeight);
}

TEST(SplitInputTest, ChannelPointsChromeStaysCompact)
{
    MockApplication mockApplication;

    auto split = std::make_unique<Split>(nullptr);
    TestableSplitInput input(split.get());

    EXPECT_EQ(input.ui_.channelPointsLabel->font().pointSizeF(),
              input.ui_.textEditLength->font().pointSizeF());
    EXPECT_EQ(input.ui_.channelPointsLabel->toolTip(),
              QString("Channel Points (click to open rewards)"));
    EXPECT_FALSE(input.ui_.channelPointsLabel->isVisible());
}

TEST(SplitInputTest, StatusLabelsReserveTextWidth)
{
    MockApplication mockApplication;

    auto split = std::make_unique<Split>(nullptr);
    TestableSplitInput input(split.get());

    input.ui_.textEditLength->setText("123");
    input.setSendWaitStatus("1:23");
    input.updateActionRowCompactness();

    EXPECT_EQ(input.ui_.buttonsRow->indexOf(input.ui_.textEditLength), -1);
    EXPECT_GT(input.ui_.textEditLength->minimumWidth(), 0);
    EXPECT_GT(input.ui_.sendWaitStatus->minimumWidth(), 0);

    input.ui_.textEditLength->clear();
    input.setSendWaitStatus({});
    input.updateActionRowCompactness();

    EXPECT_EQ(input.ui_.textEditLength->minimumWidth(), 0);
    EXPECT_EQ(input.ui_.sendWaitStatus->minimumWidth(), 0);
}

TEST(SplitHeader, EmoteSourcesDialogDefaultsAndIndividualOverrides)
{
    MockApplication app;
    testing::NiceMock<mock::Helix> helix;
    initializeHelix(&helix);
    app.settings.enableBTTVChannelEmotes = false;
    app.settings.enableFFZChannelEmotes = false;
    app.settings.enableSevenTVChannelEmotes = false;
    auto channel = std::make_shared<TwitchChannel>("emote_dialog");
    app.twitch.mockChannels[channel->getName()] = channel;
    Split split(nullptr);
    split.setChannel(IndirectChannel{channel});
    auto *header = new SplitHeader(&split);

    QMouseEvent click(QEvent::MouseButtonPress, QPointF(4, 4), QPointF(4, 4),
                      Qt::RightButton, Qt::RightButton, Qt::NoModifier);
    QApplication::sendEvent(header, &click);
    auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
    ASSERT_NE(menu, nullptr);
    QAction *editSources = nullptr;
    const auto actions = menu->actions();
    for (auto *action : actions)
    {
        if (action->text() == "Emote sources...")
        {
            editSources = action;
        }
    }
    ASSERT_NE(editSources, nullptr);
    editSources->trigger();
    menu->close();
    auto *dialog = header->findChild<QDialog *>();
    ASSERT_NE(dialog, nullptr);
    auto *shared = dialog->findChild<QLineEdit *>("SharedEmoteSourceID");
    auto *individual = dialog->findChild<QCheckBox *>("IndividualEmoteSources");
    auto *ffz = dialog->findChild<QLineEdit *>("EmoteSourceIDFFZ");
    ASSERT_NE(shared, nullptr);
    ASSERT_NE(individual, nullptr);
    ASSERT_NE(ffz, nullptr);
    EXPECT_TRUE(shared->text().isEmpty());
    EXPECT_FALSE(individual->isChecked());
    EXPECT_TRUE(shared->placeholderText().isEmpty());
    EXPECT_FALSE(ffz->isVisibleTo(dialog));

    TwitchChannelTestAccess::setRoomId(*channel, "42");
    EXPECT_EQ(shared->placeholderText(), "42");
    shared->setText("99");
    individual->setChecked(true);
    EXPECT_FALSE(shared->isEnabled());
    EXPECT_TRUE(ffz->isVisibleTo(dialog));
    EXPECT_EQ(ffz->text(), "99");
    ffz->clear();
    EXPECT_EQ(ffz->placeholderText(), "42");
    auto *buttons = dialog->findChild<QDialogButtonBox *>();
    ASSERT_NE(buttons, nullptr);
    buttons->button(QDialogButtonBox::Save)->click();
    EXPECT_EQ(channel->emoteSourceID(ChannelEmoteProvider::SevenTV), "99");
    EXPECT_EQ(channel->emoteSourceID(ChannelEmoteProvider::Bttv), "99");
    EXPECT_EQ(channel->emoteSourceID(ChannelEmoteProvider::Ffz), "42");
    EXPECT_TRUE(
        channel->emoteSourceOverride(ChannelEmoteProvider::Ffz).isEmpty());
    QApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    TwitchChannelTestAccess::setRoomId(*channel, "43");
    EXPECT_EQ(channel->emoteSourceID(ChannelEmoteProvider::Ffz), "43");
}

TEST(NotebookTab, EmoteSourcesFollowClickedTabAndChannelChanges)
{
    MockApplication app;
    testing::NiceMock<mock::Helix> helix;
    initializeHelix(&helix);
    app.recordings = std::make_unique<ChatRecordingController>(app.paths_);
    app.settings.enableBTTVChannelEmotes = false;
    app.settings.enableFFZChannelEmotes = false;
    app.settings.enableSevenTVChannelEmotes = false;
    const auto first = std::make_shared<TwitchChannel>("emote_tab_first");
    const auto second = std::make_shared<TwitchChannel>("emote_tab_second");
    for (const auto &channel : {first, second})
    {
        app.twitch.mockChannels[channel->getName()] = channel;
    }
    TwitchChannelTestAccess::setRoomId(*first, "42");
    TwitchChannelTestAccess::setRoomId(*second, "43");

    Notebook notebook(nullptr);
    notebook.setAllowUserTabManagement(true);
    auto *page = new SplitContainer(&notebook);
    auto *tab = notebook.addPage(page);
    page->setTab(tab);
    auto *split = new Split(page);
    split->setChannel(IndirectChannel{first});
    page->insertSplit(split);
    auto *otherPage = new SplitContainer(&notebook);
    otherPage->setTab(notebook.addPage(otherPage, "Other", true));
    auto *otherSplit = new Split(otherPage);
    otherSplit->setChannel(IndirectChannel{second});
    otherPage->insertSplit(otherSplit);

    const auto openMenu = [tab] {
        QMouseEvent click(QEvent::MouseButtonPress, QPointF(4, 4),
                          QPointF(4, 4), Qt::RightButton, Qt::RightButton,
                          Qt::NoModifier);
        QApplication::sendEvent(tab, &click);
        return qobject_cast<QMenu *>(QApplication::activePopupWidget());
    };
    const auto findAction = [](QMenu *menu, const QString &text) -> QAction * {
        const auto actions = menu->actions();
        for (auto *action : actions)
        {
            if (action->isVisible() && action->text() == text)
            {
                return action;
            }
        }
        return nullptr;
    };

    auto *menu = openMenu();
    ASSERT_NE(menu, nullptr);
    EXPECT_EQ(menu->actions().constFirst()->text(), "Close Tab");
    auto *record = findAction(menu, "Record tab");
    ASSERT_NE(record, nullptr);
    EXPECT_GT(menu->actions().indexOf(record),
              menu->actions().indexOf(findAction(menu, "Tab Color")));
    auto *edit = findAction(menu, "Emote sources...");
    ASSERT_NE(edit, nullptr);
    edit->trigger();
    menu->close();
    auto *dialog = tab->findChild<QDialog *>();
    ASSERT_NE(dialog, nullptr);
    EXPECT_EQ(dialog->windowTitle(), "Emote sources for #emote_tab_first");
    auto *shared = dialog->findChild<QLineEdit *>("SharedEmoteSourceID");
    ASSERT_NE(shared, nullptr);
    EXPECT_EQ(shared->placeholderText(), "42");
    shared->setText("99");
    dialog->reject();
    QApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    EXPECT_TRUE(first->emoteSources().sharedTwitchID.isEmpty());

    const std::array<MultiChannel::Spec, 2> specs{{
        {.platform = MultiChannel::Platform::Twitch, .name = first->getName()},
        {.platform = MultiChannel::Platform::Twitch, .name = second->getName()},
    }};
    auto multi = std::make_shared<MultiChannel>(
        specs, MultiChannelIndicatorMode::PlatformBadgeIfUnselected);
    split->setChannel(IndirectChannel{multi});
    auto *duplicate = new Split(page);
    duplicate->setChannel(IndirectChannel{second});
    page->insertSplit(duplicate);

    menu = openMenu();
    ASSERT_NE(menu, nullptr);
    EXPECT_EQ(findAction(menu, "Emote sources..."), nullptr);
    auto *choose = findAction(menu, "Emote sources");
    ASSERT_NE(choose, nullptr);
    ASSERT_NE(choose->menu(), nullptr);
    EXPECT_EQ(choose->menu()->actions().size(), 2);
    edit = findAction(choose->menu(), "#emote_tab_second");
    ASSERT_NE(edit, nullptr);
    edit->trigger();
    menu->close();
    dialog = tab->findChild<QDialog *>();
    ASSERT_NE(dialog, nullptr);
    EXPECT_EQ(dialog->windowTitle(), "Emote sources for #emote_tab_second");
    shared = dialog->findChild<QLineEdit *>("SharedEmoteSourceID");
    ASSERT_NE(shared, nullptr);
    EXPECT_EQ(shared->placeholderText(), "43");
    shared->setText("99");
    auto *buttons = dialog->findChild<QDialogButtonBox *>();
    ASSERT_NE(buttons, nullptr);
    buttons->button(QDialogButtonBox::Save)->click();
    QApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    EXPECT_EQ(second->emoteSources().sharedTwitchID, "99");
    EXPECT_TRUE(first->emoteSources().sharedTwitchID.isEmpty());

    split->setChannel(IndirectChannel{Channel::getEmpty()});
    duplicate->setChannel(IndirectChannel{Channel::getEmpty()});
    menu = openMenu();
    ASSERT_NE(menu, nullptr);
    EXPECT_EQ(findAction(menu, "Emote sources..."), nullptr);
    EXPECT_EQ(findAction(menu, "Emote sources"), nullptr);
    menu->close();
}
