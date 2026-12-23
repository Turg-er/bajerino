// SPDX-FileCopyrightText: 2018 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "providers/twitch/TwitchIrcServer.hpp"

#include "Application.hpp"
#include "common/Channel.hpp"
#include "common/Common.hpp"
#include "common/Env.hpp"
#include "common/Literals.hpp"
#include "common/QLogging.hpp"
#include "controllers/accounts/AccountController.hpp"
#include "messages/Message.hpp"
#include "messages/MessageBuilder.hpp"
#include "providers/bttv/BttvEmotes.hpp"
#include "providers/bttv/BttvLiveUpdates.hpp"
#include "providers/bttv/liveupdates/BttvLiveUpdateMessages.hpp"  // IWYU pragma: keep
#include "providers/ffz/FfzEmotes.hpp"
#include "providers/irc/IrcConnection2.hpp"
#include "providers/kick/KickChannel.hpp"
#include "providers/kick/KickChatServer.hpp"
#include "providers/moltorino/MoltorinoAuth.hpp"
#include "providers/moltorino/MoltorinoSupporterBadges.hpp"
#include "providers/NetworkConfigurationProvider.hpp"
#include "providers/seventv/eventapi/Dispatch.hpp"
#include "providers/seventv/SeventvEmotes.hpp"
#include "providers/seventv/SeventvEventAPI.hpp"
#include "providers/seventv/SeventvPersonalEmotes.hpp"
#include "providers/twitch/ActivityChannel.hpp"
#include "providers/twitch/api/Helix.hpp"
#include "providers/twitch/api/TwitchGql.hpp"
#include "providers/twitch/IrcMessageHandler.hpp"
#include "providers/twitch/PubSubManager.hpp"
#include "providers/twitch/TwitchAccount.hpp"
#include "providers/twitch/TwitchChannel.hpp"
#include "providers/twitch/TwitchCommon.hpp"
#include "providers/twitch/TwitchHelpers.hpp"
#include "singletons/Settings.hpp"
#include "singletons/WindowManager.hpp"
#include "util/PostToThread.hpp"
#include "util/RatelimitBucket.hpp"
#include "util/Twitch.hpp"

#include <IrcCommand>
#include <IrcMessage>
#include <pajlada/signals/signal.hpp>
#include <pajlada/signals/signalholder.hpp>
#include <QAbstractSocket>
#include <QCoreApplication>
#include <QMetaEnum>
#include <QRandomGenerator>

#include <cassert>
#include <functional>
#include <mutex>

using namespace Qt::StringLiterals;

using namespace std::chrono_literals;

namespace {

using namespace chatterino;

// Ratelimits for the authenticated read connection's JOINs.
constexpr int JOIN_RATELIMIT_BUDGET = 18;
constexpr int JOIN_RATELIMIT_COOLDOWN = 12500;

bool isWarningAcknowledgeNotice(const QString &text)
{
    return text.startsWith(
               "You received a Warning from a moderator in this channel.",
               Qt::CaseInsensitive) ||
           text.contains("Acknowledge the Warning at", Qt::CaseInsensitive);
}

QString getUserPointsChannelId(const QJsonObject &payload)
{
    const auto data = payload.value("data").toObject();

    // Balance events and claim events use different payload shapes.
    auto channelId =
        data.value("balance").toObject().value("channel_id").toString();
    if (channelId.isEmpty())
    {
        channelId =
            data.value("claim").toObject().value("channel_id").toString();
    }
    if (channelId.isEmpty())
    {
        channelId = data.value("channel_id").toString();
    }
    return channelId;
}

thread_local bool PREFER_ANONYMOUS_TWITCH_CHANNELS = false;

class ScopedAnonymousTwitchLookup
{
public:
    explicit ScopedAnonymousTwitchLookup(bool enabled)
        : previous_(PREFER_ANONYMOUS_TWITCH_CHANNELS)
    {
        PREFER_ANONYMOUS_TWITCH_CHANNELS = enabled;
    }

    ~ScopedAnonymousTwitchLookup()
    {
        PREFER_ANONYMOUS_TWITCH_CHANNELS = this->previous_;
    }

private:
    bool previous_;
};

QStringList makeIrcTags(QStringList tags = {})
{
    if (getSettings()->spoofIrcMessagesAsWeb)
    {
        tags.prepend(u"client-nonce="_s + makeTwitchClientNonce());
    }

    return tags;
}

QString makePrivmsg(const QString &channelName, const QString &message,
                    const QStringList &tags = {})
{
    QString prefix;
    if (!tags.isEmpty())
    {
        prefix = u"@"_s + tags.join(QLatin1Char(';')) + u" "_s;
    }

    return prefix + u"PRIVMSG #"_s + channelName + u" :"_s + message;
}

void sendHelixMessage(const std::shared_ptr<TwitchChannel> &channel,
                      const QString &message, const QString &replyParentId = {})
{
    auto broadcasterID = channel->roomId();
    if (broadcasterID.isEmpty())
    {
        channel->addSystemMessage(
            "Sending messages in this channel isn't possible.");
        return;
    }

    getHelix()->sendChatMessage(
        {
            .broadcasterID = broadcasterID,
            .senderID =
                getApp()->getAccounts()->twitch.getCurrent()->getUserId(),
            .message = message,
            .replyParentMessageID = replyParentId,
        },
        [weak = std::weak_ptr(channel)](const auto &res) {
            auto chan = weak.lock();
            if (!chan)
            {
                return;
            }

            if (res.isSent)
            {
                return;
            }

            if (res.dropReason)
            {
                if (isWarningAcknowledgeNotice(res.dropReason->message))
                {
                    chan->handleChatWarningNotice();
                    return;
                }

                chan->addSystemMessage(res.dropReason->message);
            }
            else
            {
                chan->addSystemMessage("Your message was not sent.");
            }
        },
        [weak = std::weak_ptr(channel)](auto error, auto message) {
            auto chan = weak.lock();
            if (!chan)
            {
                return;
            }

            if (message.isEmpty())
            {
                message = "(empty message)";
            }

            using Error = decltype(error);

            auto errorMessage = [&]() -> QString {
                switch (error)
                {
                    case Error::MissingText:
                        return "You can't send an empty message.";
                    case Error::BadRequest:
                        return "Failed to send message: " + message;
                    case Error::Forbidden:
                        return "You are not allowed to send messages in this "
                               "channel.";
                    case Error::MessageTooLarge:
                        return "Your message was too long.";
                    case Error::UserMissingScope:
                        return "Missing required scope. Re-login with your "
                               "account and try again.";
                    case Error::Forwarded:
                        return message;
                    case Error::Unknown:
                    default:
                        return "Unknown error: " + message;
                }
            }();
            if (isWarningAcknowledgeNotice(errorMessage))
            {
                chan->handleChatWarningNotice();
                return;
            }

            chan->addSystemMessage(errorMessage);
        });
}

}  // namespace

namespace chatterino {

using namespace literals;

TwitchIrcServer::TwitchIrcServer()
    : whispersChannel(new Channel("/whispers", Channel::Type::TwitchWhispers))
    , mentionsChannel(new Channel("/mentions", Channel::Type::TwitchMentions))
    , liveChannel(new Channel("/live", Channel::Type::TwitchLive))
    , automodChannel(new Channel("/automod", Channel::Type::TwitchAutomod))
    , watchingChannel(Channel::getEmpty(), Channel::Type::TwitchWatching)
{
    // Initialize the connections
    // XXX: don't create write connection if there is no separate write connection.
    this->writeConnection_.reset(new IrcConnection);
    this->writeConnection_->moveToThread(
        QCoreApplication::instance()->thread());

    this->readConnection_.reset(new IrcConnection);
    this->readConnection_->moveToThread(QCoreApplication::instance()->thread());

    auto actuallyJoin = [this](const QString &channelName) {
        bool shouldJoin = false;
        {
            std::scoped_lock lock(this->channelMutex);
            auto it = this->channels.find(channelName);
            shouldJoin = it != this->channels.end() && !it.value().expired();
        }
        if (!shouldJoin)
        {
            return;
        }
        this->readConnection_->sendRaw("JOIN #" + channelName);
    };
    this->joinBucket_.reset(new RatelimitBucket(
        JOIN_RATELIMIT_BUDGET, JOIN_RATELIMIT_COOLDOWN, actuallyJoin, this));

    QObject::connect(this->writeConnection_.get(),
                     &Communi::IrcConnection::messageReceived, this,
                     &TwitchIrcServer::writeConnectionMessageReceived);
    this->signalHolder.managedConnect(
        this->writeConnection_->connectionLost, [this](bool timeout) {
            qCDebug(chatterinoIrc)
                << "Write connection reconnect requested. Timeout:" << timeout;
            this->writeConnection_->smartReconnect();
        });

    QObject::connect(this->readConnection_.get(),
                     &Communi::IrcConnection::messageReceived, this,
                     [this](auto *msg) {
                         this->readConnectionMessageReceived(msg);
                     });
    QObject::connect(this->readConnection_.get(),
                     &Communi::IrcConnection::privateMessageReceived, this,
                     [this](auto *msg) {
                         this->privateMessageReceived(msg);
                     });
    QObject::connect(this->readConnection_.get(),
                     &Communi::IrcConnection::connected, this, [this] {
                         this->onReadConnected(this->readConnection_.get());
                     });
    QObject::connect(this->readConnection_.get(),
                     &Communi::IrcConnection::disconnected, this,
                     &TwitchIrcServer::onDisconnected);
    this->signalHolder.managedConnect(
        this->readConnection_->connectionLost, [this](bool timeout) {
            qCDebug(chatterinoIrc)
                << "Authenticated read connection reconnect requested. "
                   "Timeout:"
                << timeout;
            if (timeout)
            {
                this->addGlobalConnectionNotice(
                    "Server connection timed out, reconnecting");
            }
            this->readConnection_->smartReconnect();
        });
    this->signalHolder.managedConnect(this->readConnection_->heartbeat, [this] {
        this->markChannelsConnected();
    });

    this->rebuildAnonymousReadConnection();
}

void TwitchIrcServer::initialize()
{
    this->signalHolder.managedConnect(
        getApp()->getAccounts()->twitch.currentUserChanged, [this]() {
            postToThread([this] {
                if (this->clearAnonymousReadFallbacks())
                {
                    this->reevaluateChannelRouting();
                }
                else
                {
                    this->connect();
                }
            });
        });

    getSettings()->twitchDefaultChannelMode.connect(
        [this] {
            postToThread([this] {
                this->reevaluateChannelRouting();
            });
        },
        false);  // above getAccounts will already trigger this so theres no point

    getSettings()->twitchAnonymousReadParallel.connect(
        [this] {
            postToThread([this] {
                this->reevaluateChannelRouting();
            });
        },
        false);

    this->signalHolder.managedConnect(
        getApp()->getTwitchPubSub()->pointReward.redeemed, [this](auto &data) {
            QString channelId = data.value("channel_id").toString();
            if (channelId.isEmpty())
            {
                qCDebug(chatterinoApp)
                    << "Couldn't find channel id of point reward";
                return;
            }

            auto chan = this->getChannelOrEmptyByID(channelId);

            auto reward = ChannelPointReward(data);

            postToThread([chan, reward] {
                if (isAppAboutToQuit())
                {
                    return;
                }

                if (auto *channel = dynamic_cast<TwitchChannel *>(chan.get()))
                {
                    channel->addChannelPointReward(reward);
                }
            });
        });

    this->signalHolder.managedConnect(
        getApp()->getTwitchPubSub()->pinnedChatUpdates.updated,
        [this](const PubSubPinnedChatUpdate &update) {
            if (update.channelId.isEmpty())
            {
                return;
            }

            auto chan = this->getChannelOrEmptyByID(update.channelId);
            postToThread([chan, update] {
                if (isAppAboutToQuit())
                {
                    return;
                }

                if (auto *channel = dynamic_cast<TwitchChannel *>(chan.get()))
                {
                    channel->handlePinnedChatUpdate(update);
                }
            });
        });

    this->signalHolder.managedConnect(
        getApp()->getTwitchPubSub()->poll.updated,
        [this](const QJsonObject &payload) {
            const auto topic = payload.value("topic").toString();
            if (!topic.startsWith("polls."))
            {
                return;
            }

            const auto channelId = topic.sliced(6);
            if (channelId.isEmpty())
            {
                return;
            }

            auto chan = this->getChannelOrEmptyByID(channelId);
            postToThread([chan, payload] {
                if (isAppAboutToQuit())
                {
                    return;
                }

                if (auto *channel = dynamic_cast<TwitchChannel *>(chan.get()))
                {
                    channel->handlePollUpdate(payload);
                }
            });
        });

    this->signalHolder.managedConnect(
        getApp()->getTwitchPubSub()->raid.updated,
        [this](const QJsonObject &payload) {
            const auto topic = payload.value("topic").toString();
            if (!topic.startsWith("raid."))
            {
                return;
            }

            const auto channelId = topic.sliced(5);
            if (channelId.isEmpty())
            {
                return;
            }

            auto chan = this->getChannelOrEmptyByID(channelId);
            postToThread([chan, payload] {
                if (isAppAboutToQuit())
                {
                    return;
                }

                if (auto *channel = dynamic_cast<TwitchChannel *>(chan.get()))
                {
                    channel->handleRaidUpdate(payload);
                }
            });
        });

    this->signalHolder.managedConnect(
        getApp()->getTwitchPubSub()->userPoints.updated,
        [this](const QJsonObject &payload) {
            const auto account = getApp()->getAccounts()->twitch.getCurrent();
            const auto auth = MoltorinoAuth::resolveCurrentUserToken();
            const auto expectedUserId =
                auth.userId.isEmpty() ? account->getUserId() : auth.userId;
            if (expectedUserId.isEmpty() ||
                !payload.value("topic").toString().endsWith(expectedUserId))
            {
                return;
            }

            const auto channelId = getUserPointsChannelId(payload);
            if (channelId.isEmpty())
            {
                return;
            }

            auto chan = this->getChannelOrEmptyByID(channelId);
            postToThread([chan, payload] {
                if (isAppAboutToQuit())
                {
                    return;
                }

                if (auto *channel = dynamic_cast<TwitchChannel *>(chan.get());
                    channel && channel->usesAuthenticatedFeatures())
                {
                    channel->handleUserPointsUpdate(payload);
                }
            });
        });

    this->signalHolder.managedConnect(
        getApp()->getTwitchPubSub()->prediction.updated,
        [this](const auto &data) {
            QString topic = data.value("topic").toString();

            if (!topic.startsWith("predictions-channel-v1."))
            {
                return;
            }
            QString channelId = topic.mid(23);
            if (channelId.isEmpty())
            {
                return;
            }

            auto chan = this->getChannelOrEmptyByID(channelId);

            postToThread([chan, data] {
                if (isAppAboutToQuit())
                {
                    return;
                }

                if (auto *channel = dynamic_cast<TwitchChannel *>(chan.get()))
                {
                    channel->handlePredictionUpdate(data);
                }
            });
        });

    this->signalHolder.managedConnect(
        getApp()->getTwitchPubSub()->chatWarning.updated,
        [this](const auto &payload) {
            const auto data = payload.value("data").toObject();
            const auto channelId = data.value("channel_id").toString();
            if (channelId.isEmpty())
            {
                qCDebug(chatterinoApp)
                    << "Couldn't find channel id of chat warning";
                return;
            }

            auto chan = this->getChannelOrEmptyByID(channelId);

            postToThread([chan, payload] {
                if (isAppAboutToQuit())
                {
                    return;
                }

                if (auto *channel = dynamic_cast<TwitchChannel *>(chan.get());
                    channel && channel->usesAuthenticatedFeatures())
                {
                    channel->handleChatWarningPubSub(payload);
                }
            });
        });

    getSettings()->enableBTTVChannelEmotes.connect(
        [this] {
            this->reloadAllBTTVChannelEmotes();
        },
        this->signalHolder, false);
    getSettings()->enableFFZChannelEmotes.connect(
        [this] {
            this->reloadAllFFZChannelEmotes();
        },
        this->signalHolder, false);
    getSettings()->enableSevenTVChannelEmotes.connect(
        [this] {
            this->reloadAllSevenTVChannelEmotes();
        },
        this->signalHolder, false);
}

void TwitchIrcServer::aboutToQuit()
{
    this->signalHolder.clear();

    this->channels.clear();
    this->anonymousChannels.clear();
}

void TwitchIrcServer::initializeConnection(IrcConnection *connection,
                                           ConnectionType type)
{
    std::shared_ptr<TwitchAccount> account =
        getApp()->getAccounts()->twitch.getCurrent();
    // TwitchReadConnectionPool uses Read. Authenticated channels use the
    // dedicated AuthenticatedRead connection so both modes can coexist.
    const bool anonymous = type == ConnectionType::Read || account->isAnon();

    // twitch.tv/tags enables IRCv3 tags on messages. See https://dev.twitch.tv/docs/irc/tags
    // twitch.tv/commands enables a bunch of miscellaneous command capabilities. See https://dev.twitch.tv/docs/irc/commands
    // twitch.tv/membership enables the JOIN/PART/NAMES commands. See https://dev.twitch.tv/docs/irc/membership
    // This is enabled so we receive USERSTATE messages when joining channels / typing messages, along with the other command capabilities
    QStringList caps{"twitch.tv/tags", "twitch.tv/commands"};
    if (type != ConnectionType::Write)
    {
        caps.push_back("twitch.tv/membership");
    }

    connection->network()->setSkipCapabilityValidation(true);
    connection->network()->setRequestedCapabilities(caps);

    QString username = account->getUserName();
    QString oauthToken = account->getOAuthToken();

    if (anonymous)
    {
        username = u"justinfan%1"_s.arg(
            QRandomGenerator::global()->bounded(100000, 1000000));
    }

    if (!anonymous && !oauthToken.startsWith("oauth:"))
    {
        oauthToken.prepend("oauth:");
    }

    qCDebug(chatterinoIrc).noquote()
        << "Initializing a" << qmagicenum::enumName(type) << "connection {"
        << "username:" << username << "anon:" << anonymous << "}";

    connection->setUserName(username);
    connection->setNickName(username);
    connection->setRealName(username);

    if (!anonymous)
    {
        connection->setPassword(oauthToken);
    }
    else
    {
        // Twitch uses this as their anon password
        connection->setPassword(u"SCHMOOPIIE"_s);
    }

    // https://dev.twitch.tv/docs/irc#connecting-to-the-twitch-irc-server
    // SSL disabled: irc://irc.chat.twitch.tv:6667 (or port 80)
    // SSL enabled: irc://irc.chat.twitch.tv:6697 (or port 443)
    connection->setHost(Env::get().twitchServerHost);
    connection->setPort(Env::get().twitchServerPort);
    connection->setSecure(Env::get().twitchServerSecure);

    // Selective proxying sends authenticated IRC through the proxy while
    // leaving anonymous reads direct in authed-only mode. This must come after
    // setSecure(), which may swap out the underlying socket.
    const auto proxyConnection = anonymous ? ProxyConnection::AnonymousTwitch
                                           : ProxyConnection::AuthedTwitch;
    const auto &env = Env::get();
    if (auto *socket = connection->socket())
    {
        if (NetworkConfigurationProvider::shouldProxy(env, proxyConnection))
        {
            if (const auto proxy =
                    NetworkConfigurationProvider::proxyFromEnv(env))
            {
                socket->setProxy(*proxy);
            }
            else if (env.proxyTwitchAuthedOnly || env.proxyTwitch)
            {
                socket->setProxy(QNetworkProxy::NoProxy);
            }
        }
        else
        {
            socket->setProxy(QNetworkProxy::NoProxy);
        }
    }

    connection->open();
}

std::shared_ptr<Channel> TwitchIrcServer::createChannel(
    const QString &channelName, std::optional<TwitchChannelMode> modeOverride)
{
    auto channel = std::make_shared<TwitchChannel>(channelName, modeOverride);
    channel->initialize();

    // We can safely ignore these signal connections since the TwitchIrcServer is only
    // ever destroyed when the full Application state is about to be destroyed, at which point
    // no Channel's should live
    // NOTE: CHANNEL_LIFETIME
    std::ignore = channel->sendMessageSignal.connect(
        [this, channel = std::weak_ptr(channel)](auto &msg, bool &sent) {
            auto c = channel.lock();
            if (!c)
            {
                return;
            }
            this->onMessageSendRequested(c, msg, sent);
        });
    std::ignore = channel->sendReplySignal.connect(
        [this, channel = std::weak_ptr(channel)](auto &msg, auto &replyId,
                                                 bool &sent) {
            auto c = channel.lock();
            if (!c)
            {
                return;
            }
            this->onReplySendRequested(c, msg, replyId, sent);
        });

    return channel;
}

void TwitchIrcServer::privateMessageReceived(
    Communi::IrcPrivateMessage *message, bool anonymous)
{
    if (anonymous)
    {
        ScopedAnonymousTwitchLookup lookup(true);

        QString channelName;
        if (!trimChannelName(message->target(), channelName))
        {
            return;
        }

        auto chan = this->getAnonymousChannelOrEmpty(channelName);
        auto *twitchChannel = dynamic_cast<TwitchChannel *>(chan.get());
        if (!twitchChannel)
        {
            return;
        }

        IrcMessageHandler::parsePrivMessageInto(message, *twitchChannel,
                                                twitchChannel);
        activityfeed::addCheer(*message, *twitchChannel);
        return;
    }

    IrcMessageHandler::instance().handlePrivMessage(message, *this);
}

bool TwitchIrcServer::clearAnonymousReadFallbacks()
{
    std::vector<std::shared_ptr<TwitchChannel>> resetChannels;
    this->forEachChannel([&](const ChannelPtr &channel) {
        if (auto tc = std::dynamic_pointer_cast<TwitchChannel>(channel);
            tc && tc->anonymousReadFallback_)
        {
            tc->anonymousReadFallback_ = false;
            resetChannels.push_back(std::move(tc));
        }
    });
    for (const auto &channel : resetChannels)
    {
        channel->channelModeChanged.invoke();
    }
    return !resetChannels.empty();
}

void TwitchIrcServer::handleReadBlock(Communi::IrcMessage *message)
{
    const auto tags = message->tags();
    if (!getSettings()->connectAnonymouslyWhenBanned || tags.has("historical"))
    {
        return;
    }
    const auto account = getApp()->getAccounts()->twitch.getCurrent();
    if (!account || account->isAnon())
    {
        return;
    }
    const auto notice = tags.getOrEmpty("msg-id");
    const bool blockedNotice =
        message->command() == "NOTICE" &&
        (notice == "msg_banned" || notice == "msg_channel_blocked");
    const auto targetID = tags.getOrEmpty("target-user-id");
    const bool selfBan =
        message->command() == "CLEARCHAT" && !tags.has("ban-duration") &&
        (!targetID.isEmpty()
             ? targetID == account->getUserId()
             : message->parameter(1).compare(account->getUserName(),
                                             Qt::CaseInsensitive) == 0);
    if ((!blockedNotice && !selfBan) || !message->parameter(0).startsWith('#'))
    {
        return;
    }
    const auto name = cleanChannelName(message->parameter(0));
    std::shared_ptr<TwitchChannel> channel;
    bool authenticatedReadEmpty = false;
    {
        std::scoped_lock lock(this->channelMutex);
        channel = std::dynamic_pointer_cast<TwitchChannel>(
            this->channels.value(name).lock());
        if (!channel || channel->usesAnonymousReadConnection())
        {
            return;
        }
        channel->anonymousReadFallback_ = true;
        this->channels.remove(name);
        this->anonymousChannels.insert(name, channel);
        authenticatedReadEmpty = this->channels.isEmpty();
    }
    this->joinBucket_->removePending(name);
    const auto generation = channel->expectReconnectPart();
    this->readConnection_->sendRaw("PART #" + name);
    QTimer::singleShot(10000, this,
                       [weak = channel->weakFromThis(), generation] {
                           if (auto current = weak.lock())
                           {
                               current->clearExpectedReconnectPart(generation);
                           }
                       });
    if (authenticatedReadEmpty)
    {
        this->readConnectionStarted_ = false;
        this->readConnection_->close();
    }
    channel->channelModeChanged.invoke();
    channel->addSystemMessage(
        "You are banned from this channel. Connecting anonymously to keep "
        "reading. Reconnect after an unban to restore your configured read "
        "mode.");
    if (this->anonymousReadConnection_)
    {
        this->anonymousReadConnection_->onChannelCreated(*channel);
        if (!this->anonymousReadConnectionStarted_)
        {
            this->anonymousReadConnectionStarted_ = true;
            this->anonymousReadConnection_->reconnect();
        }
    }
}

void TwitchIrcServer::readConnectionMessageReceived(
    Communi::IrcMessage *message, bool anonymous)
{
    if (message->type() == Communi::IrcMessage::Type::Private)
    {
        // We already have a handler for private messages
        return;
    }

    ScopedAnonymousTwitchLookup lookup(anonymous);

    const QString &command = message->command();

    auto &handler = IrcMessageHandler::instance();

    // Below commands enabled through the twitch.tv/membership CAP REQ
    if (command == "JOIN")
    {
        handler.handleJoinMessage(message);
    }
    else if (command == "PART")
    {
        handler.handlePartMessage(message);
    }
    else if (command == "USERSTATE")
    {
        // Received USERSTATE upon JOINing a channel
        handler.handleUserStateMessage(message);
    }
    else if (command == "ROOMSTATE")
    {
        // Received ROOMSTATE upon JOINing a channel
        handler.handleRoomStateMessage(message);
    }
    else if (command == "CLEARCHAT")
    {
        handler.handleClearChatMessage(message);
    }
    else if (command == "CLEARMSG")
    {
        handler.handleClearMessageMessage(message);
    }
    else if (command == "USERNOTICE")
    {
        handler.handleUserNoticeMessage(message, *this);
    }
    else if (command == "NOTICE")
    {
        handler.handleNoticeMessage(
            static_cast<Communi::IrcNoticeMessage *>(message));
    }
    else if (command == "WHISPER")
    {
        handler.handleWhisperMessage(message);
    }
    else if (command == "RECONNECT")
    {
        if (anonymous)
        {
            this->reconnectAnonymousChannels();
            return;
        }

        this->addGlobalConnectionNotice(
            "Twitch Servers requested us to reconnect, reconnecting");
        this->markChannelsConnected();
        this->connect();
    }
    if (!anonymous && (command == "NOTICE" || command == "CLEARCHAT"))
    {
        this->handleReadBlock(message);
    }
}

void TwitchIrcServer::writeConnectionMessageReceived(
    Communi::IrcMessage *message)
{
    const QString &command = message->command();

    auto &handler = IrcMessageHandler::instance();

    if (command == "USERSTATE")
    {
        // Received USERSTATE upon sending PRIVMSG messages
        handler.handleUserStateMessage(message);
    }
    else if (command == "NOTICE")
    {
        // List of expected NOTICE messages on write connection
        // https://git.kotmisia.pl/Mm2PL/docs/src/branch/master/irc_msg_ids.md#command-results
        handler.handleNoticeMessage(
            static_cast<Communi::IrcNoticeMessage *>(message));
    }
    else if (command == "RECONNECT")
    {
        this->addGlobalConnectionNotice(
            "Twitch Servers requested us to reconnect, reconnecting");
        this->connect();
    }
    else if (command == "WHISPER")
    {
        handler.handleWhisperMessage(message);
    }
    if (command == "NOTICE")
    {
        this->handleReadBlock(message);
    }
}

void TwitchIrcServer::onReadConnected(IrcConnection *connection)
{
    (void)connection;

    std::vector<ChannelPtr> activeChannels;
    {
        std::lock_guard lock(this->channelMutex);

        activeChannels.reserve(this->channels.size());
        for (const auto &weak : this->channels)
        {
            if (auto channel = weak.lock())
            {
                activeChannels.push_back(channel);
            }
        }
    }

    // put the visible channels first
    auto visible = getApp()->getWindows()->getVisibleChannelNames();

    std::ranges::stable_partition(activeChannels, [&](const auto &chan) {
        return visible.contains(chan->getName());
    });

    // join channels
    for (const auto &channel : activeChannels)
    {
        // HACK(mm2pl): This prevents custom invalid twitch channels used by plugins from being joined
        if (channel->getName().startsWith("/"))
        {
            continue;
        }
        this->joinBucket_->send(channel->getName());
    }

    // connected/disconnected message
    auto connectedMsg = makeSystemMessage("connected");
    connectedMsg->flags.set(MessageFlag::ConnectedMessage);
    auto reconnected = makeSystemMessage("reconnected");
    reconnected->flags.set(MessageFlag::ConnectedMessage);

    for (const auto &chan : activeChannels)
    {
        MessagePtr last = chan->getLastMessage();

        bool replaceMessage =
            last && last->flags.has(MessageFlag::DisconnectedMessage);

        if (replaceMessage)
        {
            chan->replaceMessage(last, reconnected);
        }
        else
        {
            chan->addMessage(connectedMsg, MessageContext::Original);
        }
    }
}

void TwitchIrcServer::onDisconnected()
{
    std::lock_guard<std::mutex> lock(this->channelMutex);

    MessageBuilder b(systemMessage, "disconnected");
    b->flags.set(MessageFlag::DisconnectedMessage);
    auto disconnectedMsg = b.release();

    for (std::weak_ptr<Channel> &weak : this->channels.values())
    {
        std::shared_ptr<Channel> chan = weak.lock();
        if (!chan)
        {
            continue;
        }

        chan->addMessage(disconnectedMsg, MessageContext::Original);

        if (auto *channel = dynamic_cast<TwitchChannel *>(chan.get()))
        {
            channel->markDisconnected();
        }
    }
}

std::shared_ptr<Channel> TwitchIrcServer::getCustomChannel(
    const QString &channelName)
{
    if (channelName == "/whispers")
    {
        return this->whispersChannel;
    }

    if (channelName == "/mentions")
    {
        return this->mentionsChannel;
    }

    if (channelName == "/live")
    {
        return this->liveChannel;
    }

    if (channelName == "/automod")
    {
        return this->automodChannel;
    }

    if (channelName == "/activity")
    {
        return activityfeed::Feed::create(
            activityfeed::Config{.allOpen = true});
    }

    static auto getTimer = [this](ChannelPtr channel, int msBetweenMessages,
                                  bool addInitialMessages) {
        if (addInitialMessages)
        {
            for (auto i = 0; i < 1000; i++)
            {
                channel->addSystemMessage(QString::number(i + 1));
            }
        }

        auto *timer = new QTimer;
        QObject::connect(timer, &QTimer::timeout, this, [channel] {
            channel->addSystemMessage(QTime::currentTime().toString());
        });
        timer->start(msBetweenMessages);
        return timer;
    };

    if (channelName == "$$$")
    {
        static auto channel = std::make_shared<Channel>(
            channelName, chatterino::Channel::Type::Misc);
        getTimer(channel, 500, true);

        return channel;
    }
    if (channelName == "$$$:e")
    {
        static auto channel = std::make_shared<Channel>(
            channelName, chatterino::Channel::Type::Misc);
        getTimer(channel, 500, false);

        return channel;
    }
    if (channelName == "$$$$")
    {
        static auto channel = std::make_shared<Channel>(
            channelName, chatterino::Channel::Type::Misc);
        getTimer(channel, 250, true);

        return channel;
    }
    if (channelName == "$$$$:e")
    {
        static auto channel = std::make_shared<Channel>(
            channelName, chatterino::Channel::Type::Misc);
        getTimer(channel, 250, false);

        return channel;
    }
    if (channelName == "$$$$$")
    {
        static auto channel = std::make_shared<Channel>(
            channelName, chatterino::Channel::Type::Misc);
        getTimer(channel, 100, true);

        return channel;
    }
    if (channelName == "$$$$$:e")
    {
        static auto channel = std::make_shared<Channel>(
            channelName, chatterino::Channel::Type::Misc);
        getTimer(channel, 100, false);

        return channel;
    }
    if (channelName == "$$$$$$")
    {
        static auto channel = std::make_shared<Channel>(
            channelName, chatterino::Channel::Type::Misc);
        getTimer(channel, 50, true);

        return channel;
    }
    if (channelName == "$$$$$$:e")
    {
        static auto channel = std::make_shared<Channel>(
            channelName, chatterino::Channel::Type::Misc);
        getTimer(channel, 50, false);

        return channel;
    }
    if (channelName == "$$$$$$$")
    {
        static auto channel = std::make_shared<Channel>(
            channelName, chatterino::Channel::Type::Misc);
        getTimer(channel, 25, true);

        return channel;
    }
    if (channelName == "$$$$$$$:e")
    {
        static auto channel = std::make_shared<Channel>(
            channelName, chatterino::Channel::Type::Misc);
        getTimer(channel, 25, false);

        return channel;
    }

    return nullptr;
}

void TwitchIrcServer::forEachChannelAndSpecialChannels(
    std::function<void(ChannelPtr)> func)
{
    this->forEachTwitchChannel([&](TwitchChannel &channel) {
        func(channel.shared_from_this());
    });

    func(this->whispersChannel);
    func(this->mentionsChannel);
    func(this->liveChannel);
    func(this->automodChannel);
}

std::shared_ptr<Channel> TwitchIrcServer::getChannelOrEmptyByID(
    const QString &channelId)
{
    std::lock_guard<std::mutex> lock(this->channelMutex);

    for (const auto &weakChannel : this->channels)
    {
        auto channel = weakChannel.lock();
        if (!channel)
        {
            continue;
        }

        auto twitchChannel = std::dynamic_pointer_cast<TwitchChannel>(channel);
        if (!twitchChannel)
        {
            continue;
        }

        if (twitchChannel->roomId() == channelId &&
            twitchChannel->getName().count(':') < 2)
        {
            return twitchChannel;
        }
    }

    for (const auto &weakChannel : this->anonymousChannels)
    {
        auto channel = weakChannel.lock();
        if (!channel)
        {
            continue;
        }

        auto twitchChannel = std::dynamic_pointer_cast<TwitchChannel>(channel);
        if (!twitchChannel)
        {
            continue;
        }

        if (twitchChannel->roomId() == channelId &&
            twitchChannel->getName().count(':') < 2)
        {
            return twitchChannel;
        }
    }

    return Channel::getEmpty();
}

bool TwitchIrcServer::prepareToSend(
    const std::shared_ptr<TwitchChannel> &channel)
{
    std::lock_guard<std::mutex> guard(this->lastMessageMutex_);

    auto &lastMessage = channel->hasHighRateLimit() ? this->lastMessageMod_
                                                    : this->lastMessagePleb_;
    size_t maxMessageCount = channel->hasHighRateLimit() ? 99 : 19;
    auto minMessageOffset = (channel->hasHighRateLimit() ? 100ms : 1100ms);

    auto now = std::chrono::steady_clock::now();

    // check if you are sending messages too fast
    if (!lastMessage.empty() && lastMessage.back() + minMessageOffset > now)
    {
        if (this->lastErrorTimeSpeed_ + 30s < now)
        {
            channel->addSystemMessage("You are sending messages too quickly.");

            this->lastErrorTimeSpeed_ = now;
        }
        return false;
    }

    // remove messages older than 30 seconds
    while (!lastMessage.empty() && lastMessage.front() + 32s < now)
    {
        lastMessage.pop();
    }

    // check if you are sending too many messages
    if (lastMessage.size() >= maxMessageCount)
    {
        if (this->lastErrorTimeAmount_ + 30s < now)
        {
            channel->addSystemMessage("You are sending too many messages.");

            this->lastErrorTimeAmount_ = now;
        }
        return false;
    }

    lastMessage.push(now);
    return true;
}

void TwitchIrcServer::onMessageSendRequested(
    const std::shared_ptr<TwitchChannel> &channel, const QString &message,
    bool &sent)
{
    sent = false;

    bool canSend = this->prepareToSend(channel);
    if (!canSend)
    {
        return;
    }

    if (getSettings()->shouldSendHelixChat())
    {
        sendHelixMessage(channel, message);
    }
    else
    {
        this->sendMessage(channel->getName(), message);
    }

    sent = true;
}

void TwitchIrcServer::onReplySendRequested(
    const std::shared_ptr<TwitchChannel> &channel, const QString &message,
    const QString &replyId, bool &sent)
{
    sent = false;

    bool canSend = this->prepareToSend(channel);
    if (!canSend)
    {
        return;
    }

    if (getSettings()->shouldSendHelixChat())
    {
        sendHelixMessage(channel, message, replyId);
    }
    else
    {
        this->sendRawMessage(makePrivmsg(
            channel->getName(), message,
            makeIrcTags(QStringList{u"reply-parent-msg-id="_s + replyId})));
    }
    sent = true;
}

const IndirectChannel &TwitchIrcServer::getWatchingChannel() const
{
    return this->watchingChannel;
}

void TwitchIrcServer::setWatchingChannel(ChannelPtr newWatchingChannel)
{
    assertInGuiThread();

    this->watchingChannel.reset(newWatchingChannel);
}

ChannelPtr TwitchIrcServer::getWhispersChannel() const
{
    return this->whispersChannel;
}

ChannelPtr TwitchIrcServer::getMentionsChannel() const
{
    return this->mentionsChannel;
}

ChannelPtr TwitchIrcServer::getLiveChannel() const
{
    return this->liveChannel;
}

ChannelPtr TwitchIrcServer::getAutomodChannel() const
{
    return this->automodChannel;
}

ChannelPtr TwitchIrcServer::getActivityChannel() const
{
    return activityfeed::Feed::findOpen();
}

QString TwitchIrcServer::getLastUserThatWhisperedMe() const
{
    return this->lastUserThatWhisperedMe.get();
}

void TwitchIrcServer::setLastUserThatWhisperedMe(const QString &user)
{
    assertInGuiThread();

    this->lastUserThatWhisperedMe.set(user);
}

void TwitchIrcServer::initEventAPIs(BttvLiveUpdates *bttvLiveUpdates,
                                    SeventvEventAPI *seventvEventAPI)
{
    assertInGuiThread();

    if (bttvLiveUpdates != nullptr)
    {
        this->signalHolder.managedConnect(
            bttvLiveUpdates->signals_.emoteAdded, [&](const auto &data) {
                postToThread(
                    [this, data] {
                        this->forEachChannel([&data](const auto &chan) {
                            if (auto *channel =
                                    dynamic_cast<TwitchChannel *>(chan.get());
                                channel && channel->emoteSourceID(
                                               ChannelEmoteProvider::Bttv) ==
                                               data.channelID)
                            {
                                channel->addBttvEmote(data);
                            }
                        });
                    },
                    this);
            });
        this->signalHolder.managedConnect(
            bttvLiveUpdates->signals_.emoteUpdated, [&](const auto &data) {
                postToThread(
                    [this, data] {
                        this->forEachChannel([&data](const auto &chan) {
                            if (auto *channel =
                                    dynamic_cast<TwitchChannel *>(chan.get());
                                channel && channel->emoteSourceID(
                                               ChannelEmoteProvider::Bttv) ==
                                               data.channelID)
                            {
                                channel->updateBttvEmote(data);
                            }
                        });
                    },
                    this);
            });
        this->signalHolder.managedConnect(
            bttvLiveUpdates->signals_.emoteRemoved, [&](const auto &data) {
                postToThread(
                    [this, data] {
                        this->forEachChannel([&data](const auto &chan) {
                            if (auto *channel =
                                    dynamic_cast<TwitchChannel *>(chan.get());
                                channel && channel->emoteSourceID(
                                               ChannelEmoteProvider::Bttv) ==
                                               data.channelID)
                            {
                                channel->removeBttvEmote(data);
                            }
                        });
                    },
                    this);
            });
    }
    else
    {
        qCDebug(chatterinoBttv)
            << "Skipping initialization of Live Updates as it's disabled";
    }

    if (seventvEventAPI != nullptr)
    {
        this->signalHolder.managedConnect(
            seventvEventAPI->signals_.emoteAdded, [&](const auto &data) {
                if (getApp()->getSeventvPersonalEmotes()->hasEmoteSet(
                        data.emoteSetID))
                {
                    getApp()->getSeventvPersonalEmotes()->updateEmoteSet(
                        data.emoteSetID, data);
                }
                postToThread(
                    [this, data] {
                        this->forEachSeventvEmoteSet(
                            data.emoteSetID, [data](TwitchChannel &chan) {
                                chan.addSeventvEmote(data);
                            });
                    },
                    this);
            });
        this->signalHolder.managedConnect(
            seventvEventAPI->signals_.emoteUpdated, [&](const auto &data) {
                if (getApp()->getSeventvPersonalEmotes()->hasEmoteSet(
                        data.emoteSetID))
                {
                    getApp()->getSeventvPersonalEmotes()->updateEmoteSet(
                        data.emoteSetID, data);
                }
                postToThread(
                    [this, data] {
                        this->forEachSeventvEmoteSet(
                            data.emoteSetID, [data](TwitchChannel &chan) {
                                chan.updateSeventvEmote(data);
                            });
                    },
                    this);
            });
        this->signalHolder.managedConnect(
            seventvEventAPI->signals_.emoteRemoved, [&](const auto &data) {
                if (getApp()->getSeventvPersonalEmotes()->hasEmoteSet(
                        data.emoteSetID))
                {
                    getApp()->getSeventvPersonalEmotes()->updateEmoteSet(
                        data.emoteSetID, data);
                }
                postToThread(
                    [this, data] {
                        this->forEachSeventvEmoteSet(
                            data.emoteSetID, [data](TwitchChannel &chan) {
                                chan.removeSeventvEmote(data);
                            });
                    },
                    this);
            });
        this->signalHolder.managedConnect(
            seventvEventAPI->signals_.userUpdated, [&](const auto &data) {
                postToThread(
                    [this, data] {
                        this->forEachSeventvUser(
                            data.userID, [data](TwitchChannel &chan) {
                                chan.updateSeventvUser(data);
                            });
                    },
                    this);
            });
        this->signalHolder.managedConnect(
            seventvEventAPI->signals_.personalEmoteSetAdded,
            [&](const seventv::eventapi::PersonalEmoteSetAdded &data) {
                QVarLengthArray<QString, 1> names;
                for (const auto &user : data.connections)
                {
                    if (const auto *u =
                            std::get_if<seventv::eventapi::TwitchUser>(&user))
                    {
                        names.emplace_back(u->userName);
                    }
                }
                if (names.empty())
                {
                    return;
                }

                postToThread(
                    [this, emoteSet = data.emoteSet,
                     names{std::move(names)}]() {
                        this->forEachChannelAndSpecialChannels([&](const auto
                                                                       &chan) {
                            if (auto *twitchChannel =
                                    dynamic_cast<TwitchChannel *>(chan.get()))
                            {
                                for (const auto &name : names)
                                {
                                    twitchChannel->upsertPersonalSeventvEmotes(
                                        name, emoteSet);
                                }
                            }
                        });
                    },
                    this);
            });
    }
    else
    {
        qCDebug(chatterinoSeventvEventAPI)
            << "Skipping initialization as the EventAPI is disabled";
    }
}

void TwitchIrcServer::dropBttvChannel(const QString &channelID)
{
    auto *updates = getApp()->getBttvLiveUpdates();
    if (updates == nullptr || channelID.isEmpty())
    {
        return;
    }
    bool inUse = false;
    this->forEachChannel([&](const auto &chan) {
        if (const auto *channel = dynamic_cast<TwitchChannel *>(chan.get()))
        {
            inUse |= channel->roomId() == channelID ||
                     (getSettings()->enableBTTVChannelEmotes &&
                      channel->emoteSourceID(ChannelEmoteProvider::Bttv) ==
                          channelID);
        }
    });
    if (!inUse)
    {
        updates->partChannel(channelID);
    }
}

void TwitchIrcServer::reloadAllBTTVChannelEmotes()
{
    this->forEachChannel([](const auto &chan) {
        if (auto *channel = dynamic_cast<TwitchChannel *>(chan.get()))
        {
            channel->refreshBTTVChannelEmotes(false);
        }
    });
}

void TwitchIrcServer::reloadAllFFZChannelEmotes()
{
    this->forEachChannel([](const auto &chan) {
        if (auto *channel = dynamic_cast<TwitchChannel *>(chan.get()))
        {
            channel->refreshFFZChannelEmotes(false);
        }
    });
}

void TwitchIrcServer::reloadAllSevenTVChannelEmotes()
{
    this->forEachTwitchChannel([](TwitchChannel &channel) {
        channel.refreshSevenTVChannelEmotes(false);
    });
}

void TwitchIrcServer::forEachTwitchChannel(
    std::function<void(TwitchChannel &)> func)
{
    QVarLengthArray<ChannelPtr, 16> channels;
    {
        std::lock_guard lock(this->channelMutex);
        for (const auto *map : {&this->channels, &this->anonymousChannels})
        {
            for (const auto &weak : *map)
            {
                if (auto channel = weak.lock())
                {
                    channels.push_back(std::move(channel));
                }
            }
        }
    }
    for (const auto &channel : channels)
    {
        if (auto *twitch = dynamic_cast<TwitchChannel *>(channel.get()))
        {
            func(*twitch);
        }
    }
}

void TwitchIrcServer::forEachSeventvEmoteSet(
    const QString &emoteSetId, std::function<void(TwitchChannel &)> func)
{
    this->forEachTwitchChannel([&](TwitchChannel &channel) {
        if (channel.seventvEmoteSetID() == emoteSetId)
        {
            func(channel);
        }
    });
}
void TwitchIrcServer::forEachSeventvUser(
    const QString &userId, std::function<void(TwitchChannel &)> func)
{
    this->forEachTwitchChannel([&](TwitchChannel &channel) {
        if (channel.seventvUserID() == userId)
        {
            func(channel);
        }
    });
}

void TwitchIrcServer::dropSeventvChannel(const QString &userID,
                                         const QString &emoteSetID,
                                         const QString &roomID)
{
    if (!getApp()->getSeventvEventAPI())
    {
        return;
    }

    bool skipUser = userID.isEmpty();
    bool skipSet = emoteSetID.isEmpty();

    bool foundUser = skipUser;
    bool foundSet = skipSet;
    bool foundRoom = roomID.isEmpty();
    this->forEachTwitchChannel([&](TwitchChannel &channel) {
        if (!foundSet && channel.seventvEmoteSetID() == emoteSetID)
        {
            foundSet = true;
        }
        if (!foundUser && channel.seventvUserID() == userID)
        {
            foundUser = true;
        }

        if (!foundRoom && channel.roomId() == roomID)
        {
            foundRoom = true;
        }
    });

    if (!foundSet || !foundUser)
    {
        if (auto *kick = getApp()->getKickChatServer())
        {
            kick->forEachChannel([&](KickChannel &channel) {
                foundSet =
                    foundSet || channel.seventvEmoteSetID() == emoteSetID;
                foundUser = foundUser || channel.seventvUserID() == userID;
            });
        }
    }
    if (!foundSet)
    {
        foundSet =
            getApp()->getSeventvPersonalEmotes()->hasEmoteSet(emoteSetID);
    }

    if (!foundUser)
    {
        getApp()->getSeventvEventAPI()->unsubscribeUser(userID);
    }
    if (!foundSet)
    {
        getApp()->getSeventvEventAPI()->unsubscribeEmoteSet(emoteSetID);
    }
    if (!foundRoom)
    {
        getApp()->getSeventvEventAPI()->unsubscribeTwitchChannel(roomID);
    }
}

void TwitchIrcServer::markChannelsConnected()
{
    std::scoped_lock lock(this->channelMutex);

    for (std::weak_ptr<Channel> const &weak : this->channels.values())
    {
        auto chan = weak.lock();
        if (!chan)
        {
            continue;
        }

        if (auto *channel = dynamic_cast<TwitchChannel *>(chan.get()))
        {
            channel->markConnected();
        }
    }
}

void TwitchIrcServer::ensureWriteConnection()
{
    bool shouldStart = false;
    {
        std::scoped_lock locker(this->connectionMutex_);

        if (this->writeConnection_ && !this->writeConnection_->isConnected() &&
            !this->writeConnectionStarted_)
        {
            this->writeConnectionStarted_ = true;
            shouldStart = true;
        }
    }

    if (shouldStart)
    {
        TwitchIrcServer::initializeConnection(this->writeConnection_.get(),
                                              ConnectionType::Write);
    }
}

void TwitchIrcServer::ensureReadConnection()
{
    bool shouldStart = false;
    {
        std::scoped_lock locker(this->connectionMutex_);

        if (this->readConnection_ && !this->readConnection_->isConnected() &&
            !this->readConnectionStarted_)
        {
            this->readConnectionStarted_ = true;
            shouldStart = true;
        }
    }

    if (!shouldStart)
    {
        return;
    }

    TwitchIrcServer::initializeConnection(this->readConnection_.get(),
                                          ConnectionType::AuthenticatedRead);
}

void TwitchIrcServer::rebuildAnonymousReadConnection()
{
    if (this->anonymousReadConnection_)
    {
        this->anonymousReadConnection_->close();
    }
    this->anonymousReadConnectionStarted_ = false;
    this->anonymousReadConnection_.reset(createTwitchConnectionPool(
        this, getSettings()->twitchAnonymousReadParallel));

    auto *pool = this->anonymousReadConnection_.get();
    this->signalHolder.managedConnect(pool->messageReceived, [this](auto *msg) {
        this->readConnectionMessageReceived(msg, true);
    });
    this->signalHolder.managedConnect(
        pool->privateMessageReceived, [this](auto *msg) {
            this->privateMessageReceived(msg, true);
        });

    std::vector<std::shared_ptr<TwitchChannel>> activeChannels;
    {
        std::scoped_lock lock(this->channelMutex);
        activeChannels.reserve(this->anonymousChannels.size());
        for (const auto &weak : this->anonymousChannels)
        {
            if (auto channel =
                    std::dynamic_pointer_cast<TwitchChannel>(weak.lock()))
            {
                activeChannels.push_back(std::move(channel));
            }
        }
    }

    for (const auto &channel : activeChannels)
    {
        if (!channel->getName().startsWith("/"))
        {
            pool->onChannelCreated(*channel);
        }
    }
}

bool TwitchIrcServer::hasAuthenticatedChannels()
{
    std::scoped_lock lock(this->channelMutex);
    for (const auto *map : {&this->channels, &this->anonymousChannels})
    {
        for (const auto &weak : *map)
        {
            const auto channel =
                std::dynamic_pointer_cast<TwitchChannel>(weak.lock());
            if (channel && channel->usesAuthenticatedFeatures())
            {
                return true;
            }
        }
    }
    return false;
}

void TwitchIrcServer::reevaluateChannelRouting()
{
    // Re-partition all open channels by their current read-connection choice.
    {
        std::scoped_lock lock(this->channelMutex);

        QMap<QString, std::weak_ptr<Channel>> authed;
        QMap<QString, std::weak_ptr<Channel>> anonymous;
        auto repartition =
            [&](const QMap<QString, std::weak_ptr<Channel>> &map) {
                for (auto it = map.begin(); it != map.end(); ++it)
                {
                    auto chan = it.value().lock();
                    if (!chan)
                    {
                        continue;
                    }
                    auto *tc = dynamic_cast<TwitchChannel *>(chan.get());
                    if (tc && tc->usesAnonymousReadConnection())
                    {
                        anonymous.insert(it.key(), it.value());
                    }
                    else
                    {
                        authed.insert(it.key(), it.value());
                    }
                }
            };
        repartition(this->channels);
        repartition(this->anonymousChannels);
        this->channels = authed;
        this->anonymousChannels = anonymous;
    }

    if (!this->hasAuthenticatedChannels())
    {
        getApp()->getTwitchPubSub()->clearAuthenticatedTopics();
    }

    // The pool owns its channel-to-connection assignment, so rebuilding it is
    // the only way to remove channels that switched back to authenticated IRC.
    this->rebuildAnonymousReadConnection();
    this->connect();
}

void TwitchIrcServer::addFakeMessage(const QString &data)
{
    assertInGuiThread();

    auto *fakeMessage = Communi::IrcMessage::fromData(
        data.toUtf8(), this->writeConnection_.get());

    if (fakeMessage->command() == "PRIVMSG")
    {
        this->privateMessageReceived(
            static_cast<Communi::IrcPrivateMessage *>(fakeMessage));
    }
    else
    {
        this->readConnectionMessageReceived(fakeMessage);
    }
}

void TwitchIrcServer::addGlobalSystemMessage(const QString &messageText)
{
    std::lock_guard<std::mutex> lock(this->channelMutex);

    MessageBuilder b(systemMessage, messageText);
    auto message = b.release();

    for (auto *map : {&this->channels, &this->anonymousChannels})
    {
        for (std::weak_ptr<Channel> const &weak : map->values())
        {
            std::shared_ptr<Channel> chan = weak.lock();
            if (!chan)
            {
                continue;
            }

            chan->addMessage(message, MessageContext::Original);
        }
    }
}

void TwitchIrcServer::addGlobalConnectionNotice(const QString &messageText)
{
    MessageBuilder b(systemMessage, messageText);
    b->flags.set(MessageFlag::ConnectionNotice);
    auto message = b.release();
    this->forEachChannel([&message](const auto &channel) {
        channel->addMessage(message, MessageContext::Original);
    });
}

void TwitchIrcServer::forEachChannel(std::function<void(ChannelPtr)> func)
{
    std::scoped_lock lock(this->channelMutex);

    // Covers both read routes; either map may hold an authenticated account
    // depending on the configured read mode.
    for (auto *map : {&this->channels, &this->anonymousChannels})
    {
        for (std::weak_ptr<Channel> const &weak : map->values())
        {
            ChannelPtr chan = weak.lock();
            if (!chan)
            {
                continue;
            }

            func(chan);
        }
    }
}

void TwitchIrcServer::connect()
{
    assertInGuiThread();

    if (auto *provider = getApp()->getMoltorinoSupporterBadges())
    {
        provider->refreshPassive();
    }

    this->disconnect();

    if (getApp()->getAccounts()->twitch.isLoggedIn())
    {
        this->ensureWriteConnection();
    }

    bool hasAuthenticatedReadChannels = false;
    bool hasAnonymousChannels = false;
    {
        std::scoped_lock lock(this->channelMutex);
        for (const auto &weak : this->channels)
        {
            if (!weak.expired())
            {
                hasAuthenticatedReadChannels = true;
                break;
            }
        }
        for (const auto &weak : this->anonymousChannels)
        {
            if (!weak.expired())
            {
                hasAnonymousChannels = true;
                break;
            }
        }
    }
    if (hasAuthenticatedReadChannels)
    {
        this->ensureReadConnection();
    }
    if (hasAnonymousChannels && this->anonymousReadConnection_)
    {
        this->anonymousReadConnectionStarted_ = true;
        this->anonymousReadConnection_->reconnect();
    }

    this->refreshModeratedChannels();
}

void TwitchIrcServer::disconnect()
{
    std::scoped_lock locker(this->connectionMutex_);

    this->writeConnectionStarted_ = false;
    this->readConnectionStarted_ = false;
    this->anonymousReadConnectionStarted_ = false;
    this->readConnection_->close();
    if (this->anonymousReadConnection_)
    {
        this->anonymousReadConnection_->close();
    }
    this->writeConnection_->close();
}

void TwitchIrcServer::sendMessage(const QString &channelName,
                                  const QString &message)
{
    this->sendRawMessage(makePrivmsg(channelName, message, makeIrcTags()));
}

void TwitchIrcServer::sendRawMessage(const QString &rawMessage)
{
    std::lock_guard<std::mutex> locker(this->connectionMutex_);

    this->writeConnection_->sendRaw(rawMessage);
}

void TwitchIrcServer::onChannelDestroyed(const QString &channelName)
{
    qCDebug(chatterinoIrc) << "[TwitchIrcServer::onChannelDestroyed]"
                           << channelName << "was destroyed";

    bool wasAuthed = false;
    bool wasAnonymous = false;
    bool authenticatedReadEmpty = false;
    bool anonymousEmpty = false;
    {
        std::scoped_lock lock(this->channelMutex);
        wasAuthed = this->channels.remove(channelName) > 0;
        wasAnonymous = this->anonymousChannels.remove(channelName) > 0;
        authenticatedReadEmpty = this->channels.isEmpty();
        anonymousEmpty = this->anonymousChannels.isEmpty();
    }

    const bool authenticatedEmpty = !this->hasAuthenticatedChannels();
    if (authenticatedEmpty)
    {
        getApp()->getTwitchPubSub()->clearAuthenticatedTopics();
    }

    std::scoped_lock lock(this->connectionMutex_);
    // HACK(mm2pl): This prevents custom invalid twitch channels used by plugins
    // from being parted.
    if (wasAuthed && this->readConnection_ && !channelName.startsWith("/"))
    {
        this->readConnection_->sendRaw("PART #" + channelName);
    }
    if (authenticatedReadEmpty && this->readConnection_)
    {
        this->readConnectionStarted_ = false;
        this->readConnection_->close();
    }
    if (wasAnonymous && this->anonymousReadConnection_)
    {
        if (anonymousEmpty)
        {
            this->anonymousReadConnectionStarted_ = false;
            this->anonymousReadConnection_->close();
        }
    }
}

ChannelPtr TwitchIrcServer::getOrAddChannel(const QString &dirtyChannelName)
{
    return this->getOrAddChannelImpl(dirtyChannelName, std::nullopt, false);
}

ChannelPtr TwitchIrcServer::getOrAddChannel(
    const QString &dirtyChannelName,
    std::optional<TwitchChannelMode> modeOverride)
{
    return this->getOrAddChannelImpl(dirtyChannelName, modeOverride, true);
}

ChannelPtr TwitchIrcServer::getOrAddChannelImpl(
    const QString &dirtyChannelName,
    std::optional<TwitchChannelMode> modeOverride, bool updateExisting)
{
    auto channelName = cleanChannelName(dirtyChannelName);

    if (auto custom = this->getCustomChannel(channelName))
    {
        return custom;
    }

    // Return an already-open channel if we have one. A channel may live in
    // either map depending on its read route.
    ChannelPtr existing;
    {
        std::scoped_lock lock(this->channelMutex);
        for (auto *map : {&this->channels, &this->anonymousChannels})
        {
            auto it = map->find(channelName);
            if (it != map->end())
            {
                if (auto chan = it.value().lock())
                {
                    existing = chan;
                    break;
                }
            }
        }
    }
    if (existing)
    {
        // Apply the override outside the channelMutex: setModeOverride may
        // re-home the channel, which re-locks channelMutex.
        if (updateExisting)
        {
            if (auto *tc = dynamic_cast<TwitchChannel *>(existing.get()))
            {
                tc->setModeOverride(modeOverride);
            }
        }
        return existing;
    }

    bool anonymous = false;
    ChannelPtr chan;
    TwitchChannel *twitchChannel = nullptr;
    {
        std::scoped_lock lock(this->channelMutex);

        chan = this->createChannel(channelName, modeOverride);
        twitchChannel = dynamic_cast<TwitchChannel *>(chan.get());
        if (!chan || !twitchChannel)
        {
            return Channel::getEmpty();
        }
        anonymous = twitchChannel->usesAnonymousReadConnection();

        // Read-anonymous channels use the pool; the others use the dedicated
        // authenticated read connection.
        if (anonymous)
        {
            this->anonymousChannels.insert(channelName, chan);
        }
        else
        {
            this->channels.insert(channelName, chan);
        }

        this->signalHolder.managedConnect(
            twitchChannel->destroyed, [this, channelName] {
                this->onChannelDestroyed(channelName);
            });
    }

    if (getApp()->getAccounts()->twitch.isLoggedIn())
    {
        this->ensureWriteConnection();
    }

    if (anonymous)
    {
        if (this->anonymousReadConnection_ && !channelName.startsWith("/"))
        {
            this->anonymousReadConnection_->onChannelCreated(*twitchChannel);
            if (!this->anonymousReadConnectionStarted_)
            {
                this->anonymousReadConnectionStarted_ = true;
                this->anonymousReadConnection_->reconnect();
            }
        }
    }
    else
    {
        this->ensureReadConnection();

        std::scoped_lock lock2(this->connectionMutex_);
        if (this->readConnection_ && this->readConnection_->isConnected() &&
            !channelName.startsWith("/"))
        {
            this->joinBucket_->send(channelName);
        }
    }

    return chan;
}

ChannelPtr TwitchIrcServer::getOrAddAnonymousChannel(
    const QString &dirtyChannelName)
{
    return this->getOrAddChannel(dirtyChannelName,
                                 TwitchChannelMode::BajerinoAnonymous);
}

ChannelPtr TwitchIrcServer::getChannelOrEmpty(const QString &dirtyChannelName)
{
    auto channelName = cleanChannelName(dirtyChannelName);

    if (channelName == "/activity")
    {
        return this->getActivityChannel();
    }

    std::lock_guard<std::mutex> lock(this->channelMutex);

    // try get special channel
    ChannelPtr chan = this->getCustomChannel(channelName);
    if (chan)
    {
        return chan;
    }

    if (PREFER_ANONYMOUS_TWITCH_CHANNELS)
    {
        auto anonymous = this->anonymousChannels.find(channelName);
        if (anonymous != this->anonymousChannels.end())
        {
            chan = anonymous.value().lock();

            if (chan)
            {
                return chan;
            }
        }
    }

    // value exists
    auto it = this->channels.find(channelName);
    if (it != this->channels.end())
    {
        chan = it.value().lock();

        if (chan)
        {
            return chan;
        }
    }

    if (!PREFER_ANONYMOUS_TWITCH_CHANNELS)
    {
        auto anonymous = this->anonymousChannels.find(channelName);
        if (anonymous != this->anonymousChannels.end())
        {
            chan = anonymous.value().lock();

            if (chan)
            {
                return chan;
            }
        }
    }

    return Channel::getEmpty();
}

ChannelPtr TwitchIrcServer::getAnonymousChannelOrEmpty(
    const QString &dirtyChannelName)
{
    auto channelName = cleanChannelName(dirtyChannelName);

    std::scoped_lock lock(this->channelMutex);

    auto it = this->anonymousChannels.find(channelName);
    if (it != this->anonymousChannels.end())
    {
        if (auto chan = it.value().lock())
        {
            return chan;
        }
    }

    return Channel::getEmpty();
}

void TwitchIrcServer::reconnectChannel(
    const std::shared_ptr<TwitchChannel> &channel)
{
    assertInGuiThread();
    if (!channel || channel->hasExpectedReconnectPart())
    {
        return;
    }
    const auto name = channel->getName();
    if (name.isEmpty() || name.startsWith('/'))
    {
        return;
    }
    const bool restoringFallback = channel->anonymousReadFallback_;
    if (restoringFallback)
    {
        {
            std::scoped_lock lock(this->channelMutex);
            if (this->anonymousChannels.value(name).lock() != channel)
            {
                return;
            }
            channel->anonymousReadFallback_ = false;
            this->anonymousChannels.remove(name);
            this->channels.insert(name, channel);
        }
        if (this->anonymousReadConnection_)
        {
            const auto generation = channel->expectReconnectPart();
            this->anonymousReadConnection_->removeChannel(name);
            QTimer::singleShot(
                10000, this, [weak = channel->weakFromThis(), generation] {
                    if (auto current = weak.lock())
                    {
                        current->clearExpectedReconnectPart(generation);
                    }
                });
        }
        channel->channelModeChanged.invoke();
    }
    if (channel->usesAnonymousReadConnection())
    {
        if (this->anonymousReadConnection_)
        {
            this->anonymousReadConnection_->reconnectChannel(*channel);
        }
        return;
    }
    {
        std::scoped_lock lock(this->channelMutex);
        if (this->channels.value(name).lock() != channel)
        {
            return;
        }
    }
    if (!this->readConnection_->isConnected())
    {
        this->ensureReadConnection();
        return;
    }
    this->joinBucket_->removePending(name);
    if (restoringFallback)
    {
        this->joinBucket_->send(name);
        return;
    }
    const auto generation = channel->expectReconnectPart();
    this->readConnection_->sendRaw("PART #" + name);
    QTimer::singleShot(250, this, [this, weak = channel->weakFromThis(), name] {
        auto current = weak.lock();
        if (!current || current->usesAnonymousReadConnection())
        {
            return;
        }
        {
            std::scoped_lock lock(this->channelMutex);
            if (this->channels.value(name).lock() != current)
            {
                return;
            }
        }
        // The bucket rechecks channel membership before sending the JOIN.
        this->joinBucket_->send(name);
    });
    QTimer::singleShot(10000, this,
                       [weak = channel->weakFromThis(), generation] {
                           if (auto current = weak.lock())
                           {
                               current->clearExpectedReconnectPart(generation);
                           }
                       });
}

void TwitchIrcServer::reconnectAnonymousChannels()
{
    {
        std::scoped_lock lock(this->channelMutex);
        if (this->anonymousChannels.isEmpty())
        {
            return;
        }
    }

    if (this->anonymousReadConnection_)
    {
        this->anonymousReadConnectionStarted_ = true;
        this->anonymousReadConnection_->reconnect();
    }
}

bool TwitchIrcServer::isModeratorIn(const QString &broadcasterLogin) const
{
    return this->moderatedChannels.contains(broadcasterLogin);
}

void TwitchIrcServer::refreshModeratedChannels()
{
    auto currentUser = getApp()->getAccounts()->twitch.getCurrent();
    if (currentUser->isAnon())
    {
        return;
    }
    CancellationToken token{false};
    this->moderatedChannelFetchToken = token;
    getHelix()->getModeratedChannels(
        currentUser->getUserId(),
        [this](auto &&set) {
            this->moderatedChannels = std::forward<decltype(set)>(set);
            this->applyModeratedChannelInfo();
        },
        [](const auto &message) {
            qCWarning(chatterinoTwitch)
                << "Failed to fetch moderated channels:" << message;
        },
        std::move(token));
}

void TwitchIrcServer::applyModeratedChannelInfo()
{
    if (this->moderatedChannels.empty())
    {
        return;
    }

    auto currentUserName =
        getApp()->getAccounts()->twitch.getCurrent()->getUserName();

    std::vector<std::shared_ptr<TwitchChannel>> activeChannels;
    {
        std::scoped_lock g(this->channelMutex);
        activeChannels.reserve(this->channels.size() +
                               this->anonymousChannels.size());
        for (const auto *map : {&this->channels, &this->anonymousChannels})
        {
            for (const auto &weak : std::as_const(*map))
            {
                if (auto chan =
                        std::dynamic_pointer_cast<TwitchChannel>(weak.lock()))
                {
                    activeChannels.push_back(std::move(chan));
                }
            }
        }
    }

    for (const auto &channel : activeChannels)
    {
        if (channel->getName() != currentUserName)
        {
            channel->setMod(
                this->moderatedChannels.contains(channel->getName()));
        }
    }
}

}  // namespace chatterino
