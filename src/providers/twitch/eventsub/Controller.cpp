// SPDX-FileCopyrightText: 2025 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "providers/twitch/eventsub/Controller.hpp"

#include "Application.hpp"
#include "common/Args.hpp"
#include "common/Env.hpp"
#include "common/network/NetworkRequest.hpp"
#include "common/network/NetworkResult.hpp"
#include "common/QLogging.hpp"
#include "common/Version.hpp"
#include "controllers/accounts/AccountController.hpp"
#include "providers/NetworkConfigurationProvider.hpp"
#include "providers/twitch/api/Helix.hpp"
#include "providers/twitch/eventsub/Connection.hpp"
#include "providers/twitch/TwitchAccount.hpp"
#include "providers/twitch/TwitchChannel.hpp"
#include "providers/twitch/TwitchIrcServer.hpp"
#include "util/PostToThread.hpp"
#include "util/QMagicEnum.hpp"
#include "util/RenameThread.hpp"

#include <boost/asio/io_context.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/asio/ssl/verify_mode.hpp>
#include <boost/certify/https_verification.hpp>
#include <QNetworkProxy>
#include <QUrlQuery>
#include <twitch-eventsub-ws/session.hpp>

#include <memory>
#include <optional>
#include <utility>

namespace {

using namespace chatterino;

std::tuple<std::string, std::string, std::string> getEventSubHost()
{
#ifndef NDEBUG
    if (getApp()->getArgs().useLocalEventsub)
    {
        return {"localhost", "3012", "/ws"};
    }
#endif

    return {"eventsub.wss.twitch.tv", "443", "/ws"};
}

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
const auto &LOG = chatterinoTwitchEventSub;

std::optional<chatterino::eventsub::lib::ProxyOptions> eventSubProxyOptions(
    const std::string &host)
{
    if (host == "localhost" || host == "127.0.0.1" || host == "::1")
    {
        return std::nullopt;
    }

    // EventSub is authenticated, so it is proxied in every proxy mode. The
    // eventsub lib uses asio sockets that ignore the global Qt application
    // proxy, so the proxy must be passed explicitly.
    const auto &env = Env::get();
    if (!NetworkConfigurationProvider::shouldProxy(
            env, ProxyConnection::AuthedTwitch))
    {
        return std::nullopt;
    }

    const auto proxy = NetworkConfigurationProvider::proxyFromEnv(env);
    if (!proxy)
    {
        return std::nullopt;
    }

    chatterino::eventsub::lib::ProxyOptions options;
    switch (proxy->type())
    {
        case QNetworkProxy::HttpProxy:
            options.type = chatterino::eventsub::lib::ProxyType::Http;
            break;

        case QNetworkProxy::Socks5Proxy:
            options.type = chatterino::eventsub::lib::ProxyType::Socks5;
            break;

        default:
            qCWarning(LOG) << "Unsupported proxy type for Twitch EventSub"
                           << *proxy;
            return std::nullopt;
    }

    options.host = proxy->hostName().toStdString();
    options.port = std::to_string(proxy->port());
    options.user = proxy->user().toStdString();
    options.password = proxy->password().toStdString();
    return options;
}

}  // namespace

namespace chatterino::eventsub {

using namespace std::literals::chrono_literals;

class QLogProxy : public lib::Logger
{
public:
    QLogProxy(const QLoggingCategory &loggingCategory_)
        : loggingCategory(loggingCategory_)
    {
    }

    void debug(std::string_view msg) override
    {
        qCDebug(this->loggingCategory).noquote() << msg;
    }

    void warn(std::string_view msg) override
    {
        qCWarning(this->loggingCategory).noquote() << msg;
    }

private:
    const QLoggingCategory &loggingCategory;
};

Controller::Controller()
    : logProxy(std::shared_ptr<lib::Logger>(new QLogProxy(LOG())))
    , userAgent(QStringLiteral("chatterino/%1 (%2)")
                    .arg(Version::instance().version(),
                         Version::instance().commitHash())
                    .toUtf8()
                    .toStdString())
    , ioContext(1)
    , work(boost::asio::make_work_guard(this->ioContext))
{
    std::tie(this->eventSubHost, this->eventSubPort, this->eventSubPath) =
        getEventSubHost();
    this->thread = std::make_unique<std::thread>([this] {
        // make sure we set in any case, even exceptions
        auto guard = qScopeGuard([&] {
            this->stoppedFlag.set();
        });

        this->ioContext.run();
    });
    renameThread(*this->thread, "C2EventSub");

    this->threadGuard = std::make_unique<ThreadGuard>(this->thread->get_id());
}

Controller::~Controller()
{
    assert(this->quitting && "Application should call setQuitting() before "
                             "destroying the controller");

    qCInfo(LOG) << "Controller dtor start";

    for (const auto &weakConnection : this->connections)
    {
        auto connection = weakConnection.lock();
        if (!connection)
        {
            continue;
        }

        connection->close();
    }

    {
        std::lock_guard lock(this->subscriptionsMutex);
        this->subscriptions.clear();
    }

    this->work.reset();

    if (!this->thread->joinable())
    {
        qCInfo(LOG) << "Controller dtor end (not joinable)";
        return;
    }

    if (this->stoppedFlag.waitFor(250ms))
    {
        this->thread->join();
        qCInfo(LOG) << "Controller dtor end (joined)";
        return;
    }

    qCWarning(LOG) << "Controller dtor end (stopped flag didn't stop)";
}

void Controller::removeRef(const SubscriptionRequest &request)
{
    if (this->quitting)
    {
        // We're quitting - we don't care to unsub
        return;
    }

    QString subscriptionID;
    SubscriptionGeneration generation = 0;
    {
        std::lock_guard lock(this->subscriptionsMutex);

        auto it = this->subscriptions.find(request);
        if (it == this->subscriptions.end())
        {
            qCWarning(LOG) << "Tried to remove a missing subscription"
                           << request;
            return;
        }

        auto &subscription = it->second;
        subscription.refCount--;
        assert(subscription.refCount >= 0);
        if (subscription.refCount == 0)
        {
            qCDebug(LOG) << "Removed last ref for" << request;
        }
        else
        {
            qCDebug(LOG) << "Removed ref for" << request << "("
                         << subscription.refCount << "remaining)";
        }

        if (subscription.refCount > 0)
        {
            return;
        }

        // No longer interested in this topic, ensure we don't have a retry in flight
        const bool hadRetryTimer = subscription.retryTimer != nullptr;
        subscription.retryTimer.reset();
        if (subscription.state == Subscription::State::Unsubscribing)
        {
            // A delete request is already in flight. Keep its ID and connection
            // bookkeeping until that request completes.
            return;
        }
        if (subscription.subscriptionID.isEmpty())
        {
            if (subscription.state == Subscription::State::Subscribing ||
                (subscription.state == Subscription::State::Retrying &&
                 !hadRetryTimer))
            {
                // Creation has been queued or is in flight. Retain this entry
                // so a new reference can attach to the same attempt.
                return;
            }

            qCDebug(LOG)
                << "Refcount fell to zero for" << request
                << "but we had no subscription ID attached - a "
                   "successful subscription was never made. From state "
                << qmagicenum::enumName(subscription.state);
            this->subscriptions.erase(it);
            return;
        }

        qCDebug(LOG) << "Unsubscribing from" << request;
        subscription.state = Subscription::State::Unsubscribing;
        subscriptionID = subscription.subscriptionID;
        generation = subscription.generation;
    }

    this->deleteSubscription(request, generation, subscriptionID);
}

void Controller::deleteSubscription(const SubscriptionRequest &request,
                                    SubscriptionGeneration generation,
                                    const QString &subscriptionID)
{
    const auto helix = this->helixFor(request);
    auto *api = helix ? helix.get() : getHelix();
    api->deleteEventSubSubscription(
        subscriptionID,
        [this, request, generation] {
            qCDebug(LOG) << "Successfully unsubscribed from" << request;
            this->markRequestUnsubscribed(request, generation);
        },
        [this, request, generation](const auto &errorMessage) {
            qCWarning(LOG)
                << "An error occurred while attempting to unsubscribe from"
                << request << errorMessage;
            this->markRequestUnsubscribed(request, generation);
        });
}

void Controller::setQuitting()
{
    this->quitting = true;
    *this->alive = false;
}

SubscriptionHandle Controller::subscribe(const SubscriptionRequest &request)
{
    assert(!this->quitting &&
           "Subscribe cannot be called while we are quitting");

    assert(!request.ownerTwitchUserID.isEmpty() &&
           "Subscription requests must include a Twitch User ID");

    bool needToSubscribe = false;
    SubscriptionGeneration generation = 0;

    {
        // TODO: Investigate if this scope can be done in boost::asio::post instead
        // Basically, if the SubscriptionHandle can be built & returned entirely without waiting for the subscriptionsMutex lock
        std::lock_guard lock(this->subscriptionsMutex);

        auto &subscription = this->subscriptions[request];
        subscription.helix = request.helix;

        assert(subscription.refCount >= 0);

        switch (subscription.state)
        {
            case Subscription::State::Unsubscribed:
                needToSubscribe = true;
                assert(subscription.refCount == 0 &&
                       "An unsubscribed subscription should have 0 references");
                break;

            case Subscription::State::Failed:
                qCDebug(LOG)
                    << "New subscription attempt to previously-failed request"
                    << request;
                needToSubscribe = true;
                break;

            case Subscription::State::Subscribing:
            case Subscription::State::Retrying:
            case Subscription::State::Subscribed:
            case Subscription::State::Unsubscribing:
                break;
        }

        if (needToSubscribe)
        {
            qCDebug(LOG) << "Set state to subscribing" << request;
            subscription.state = Subscription::State::Subscribing;
            subscription.generation = ++this->nextSubscriptionGeneration;
            generation = subscription.generation;

            // Ensure retries can work as expected since this is a fresh subscription
            subscription.backoff.reset();

            assert(subscription.retryTimer == nullptr &&
                   "A new subscription should not have a retry timer created");
        }

        subscription.refCount++;
        qCDebug(LOG) << "Added ref for" << request << subscription.refCount
                     << needToSubscribe
                     << "state:" << qmagicenum::enumName(subscription.state);
    }

    auto handle = std::make_unique<RawSubscriptionHandle>(request);

    if (needToSubscribe)
    {
        boost::asio::post(this->ioContext, [this, request, generation] {
            this->subscribe(request, false, generation);
        });
    }

    return handle;
}

void Controller::reconnectConnection(
    std::unique_ptr<lib::Listener> connection,
    const std::optional<std::string> &reconnectURL,
    const std::unordered_set<SubscriptionRequest> &subs)
{
    this->clearConnections();
    if (subs.empty())
    {
        return;
    }

    if (reconnectURL)
    {
        qCDebug(chatterinoTwitchEventSub) << "Using reconnect URL to reconnect";
        // this is epic
        QUrl url(QString::fromStdString(*reconnectURL));
        this->createConnection(url.host(QUrl::FullyEncoded).toStdString(),
                               std::to_string(url.port(443)),
                               url.path(QUrl::FullyEncoded).toStdString(),
                               std::move(connection));
        return;
    }

    // no reconnect URL - something happened
    // but first, clear the subscriptions
    qCDebug(chatterinoTwitchEventSub)
        << "Resubscribing to topics after connection failure";
    std::vector<std::pair<SubscriptionRequest, SubscriptionGeneration>>
        pendingSubscriptions;
    {
        std::lock_guard g(this->subscriptionsMutex);
        for (const auto &sub : subs)
        {
            auto it = this->subscriptions.find(sub);
            if (it == this->subscriptions.end() || it->second.refCount == 0 ||
                it->second.state == Subscription::State::Unsubscribing)
            {
                continue;
            }

            qCDebug(chatterinoTwitchEventSub) << "Resetting" << it->first;
            it->second.connection = {};
            it->second.subscriptionID.clear();
            it->second.retryTimer.reset();
            it->second.backoff.reset();
            it->second.state = Subscription::State::Subscribing;
            it->second.generation = ++this->nextSubscriptionGeneration;
            pendingSubscriptions.emplace_back(it->first, it->second.generation);
        }
    }

    for (const auto &[sub, generation] : pendingSubscriptions)
    {
        this->subscribe(sub, false, generation);
    }
}

void Controller::subscriptionRevoked(const QString &subscriptionID,
                                     const QString &status)
{
    if (this->quitting || subscriptionID.isEmpty())
    {
        return;
    }
    std::lock_guard lock(this->subscriptionsMutex);
    const auto broadcasterID = [](const SubscriptionRequest &request) {
        for (const auto &[key, value] : request.conditions)
        {
            if (key == "broadcaster_user_id")
                return value;
        }
        return QString{};
    };
    for (auto &[request, subscription] : this->subscriptions)
    {
        if (subscription.subscriptionID != subscriptionID)
        {
            continue;
        }
        const auto channelID = broadcasterID(request);
        const bool alreadyWarned =
            std::ranges::any_of(this->subscriptions, [&](const auto &entry) {
                return entry.first.ownerTwitchUserID ==
                           request.ownerTwitchUserID &&
                       entry.first.clientID == request.clientID &&
                       broadcasterID(entry.first) == channelID &&
                       entry.second.revocationStatus == status &&
                       (status != "moderator_removed" ||
                        (entry.second.state == Subscription::State::Failed &&
                         !entry.second.moderatorRecoveryAttempted));
            });
        subscription.revocationStatus = status;
        if (auto connection = subscription.connection.lock())
        {
            if (auto *listener =
                    dynamic_cast<Connection *>(connection->getListener()))
            {
                listener->markRequestUnsubscribed(request);
            }
        }
        subscription.subscriptionID.clear();
        subscription.connection.reset();
        subscription.retryTimer.reset();
        subscription.generation = ++this->nextSubscriptionGeneration;
        subscription.state = Subscription::State::Failed;
        if (subscription.refCount == 0)
        {
            this->subscriptions.erase(request);
            return;
        }
        if (alreadyWarned && status != "authorization_revoked")
            return;
        postToThread([this, alive = this->alive, request,
                      generation = subscription.generation,
                      userID = request.ownerTwitchUserID, channelID, status] {
            if (!*alive)
                return;
            if (auto *app = tryGetApp(); app && !isAppAboutToQuit())
            {
                if (request.helix)
                {
                    return;
                }
                if (status == "moderator_removed")
                {
                    this->checkModeratorAccess(request, generation);
                }
                else if (status == "authorization_revoked")
                {
                    app->getAccounts()->twitch.validateCurrentAccount(userID);
                }
                else
                {
                    const auto account =
                        app->getAccounts()->twitch.getCurrent();
                    if (account->isAnon() || account->getUserId() != userID)
                        return;
                    auto channel =
                        app->getTwitch()->getChannelOrEmptyByID(channelID);
                    const auto message =
                        QStringLiteral(
                            "Twitch stopped sending some live updates "
                            "(%1). Some features may stop working.")
                            .arg(status);
                    if (!channel->isEmpty())
                        channel->addSystemMessage(message);
                    else if (channelID.isEmpty())
                        app->getTwitch()->addGlobalSystemMessage(message);
                }
            }
        });
        return;
    }
}

void Controller::checkModeratorAccess(const SubscriptionRequest &request,
                                      uint64_t generation)
{
    auto *app = tryGetApp();
    if (!app || this->quitting || isAppAboutToQuit())
        return;
    auto account = app->getAccounts()->twitch.getCurrent();
    if (account->isAnon() || account->getUserId() != request.ownerTwitchUserID)
        return;
    QString channelID;
    for (const auto &[key, value] : request.conditions)
        if (key == "broadcaster_user_id")
            channelID = value;
    auto channel = std::dynamic_pointer_cast<TwitchChannel>(
        app->getTwitch()->getChannelOrEmptyByID(channelID));
    if (!channel || channelID.isEmpty())
        return;
    const auto token = account->getOAuthToken();
    const auto checkedAt = QDateTime::currentDateTimeUtc();
    const auto roleRevision = channel->moderatorStatusRevision();
    auto isCurrent = [this, alive = this->alive, account, token, request,
                      generation, weak = channel->weakFromThis()] {
        if (!*alive || !tryGetApp() || isAppAboutToQuit() ||
            getApp()->getAccounts()->twitch.getCurrent() != account ||
            account->getOAuthToken() != token)
            return std::shared_ptr<TwitchChannel>{};
        auto channel = weak.lock();
        if (!channel)
            return channel;
        std::lock_guard lock(this->subscriptionsMutex);
        const auto it = this->subscriptions.find(request);
        return it != this->subscriptions.end() &&
                       it->second.generation == generation &&
                       it->second.refCount != 0 &&
                       it->second.state == Subscription::State::Failed
                   ? channel
                   : std::shared_ptr<TwitchChannel>{};
    };
    auto apply = [this, account, channelID, checkedAt, roleRevision,
                  clientID = request.clientID, isCurrent](bool moderator) {
        auto channel = isCurrent();
        if (!channel || (channel->moderatorStatusRevision() != roleRevision &&
                         channel->isMod() != moderator))
            return;
        if (moderator)
        {
            std::lock_guard lock(this->subscriptionsMutex);
            for (auto &[candidate, subscription] : this->subscriptions)
            {
                if (candidate.clientID != clientID ||
                    candidate.ownerTwitchUserID != account->getUserId() ||
                    subscription.state != Subscription::State::Failed ||
                    subscription.refCount == 0 ||
                    subscription.revocationStatus != "moderator_removed" ||
                    subscription.moderatorRecoveryAttempted ||
                    !std::ranges::any_of(
                        candidate.conditions, [&](const auto &condition) {
                            return condition.first == "broadcaster_user_id" &&
                                   condition.second == channelID;
                        }))
                    continue;
                subscription.moderatorRecoveryAttempted = true;
                subscription.state = Subscription::State::Subscribing;
                subscription.backoff.reset();
                subscription.generation = ++this->nextSubscriptionGeneration;
                boost::asio::post(
                    this->ioContext,
                    [this, candidate, generation = subscription.generation] {
                        this->subscribe(candidate, false, generation);
                    });
            }
        }
        channel->setKnownModeratorStatus(account->getUserName(), moderator,
                                         checkedAt);
    };
    QUrl url(QStringLiteral("https://api.twitch.tv/helix/chat/chatters"));
    QUrlQuery query;
    query.addQueryItem("broadcaster_id", channelID);
    query.addQueryItem("moderator_id", account->getUserId());
    query.addQueryItem("first", "1");
    url.setQuery(query);
    NetworkRequest(url, NetworkRequestType::Get)
        .useProxy()
        .timeout(5000)
        .maximumResponseSize(64 * 1024)
        .followRedirects(false)
        .header("Client-ID", account->getOAuthClient())
        .header("Authorization", "Bearer " + token)
        .onSuccess([apply](const auto &result) {
            if (result.status() == 200 && result.parseJson()["data"].isArray())
                apply(true);
        })
        .onError([apply, isCurrent](const auto &result) {
            if (result.status() == 403)
                apply(false);
            else if (result.status() == 401 && isCurrent())
                getApp()->getAccounts()->twitch.validateCurrentAccount();
        })
        .execute();
}

void DummyController::reconnectConnection(
    std::unique_ptr<lib::Listener> /* connection */,
    const std::optional<std::string> & /* reconnectURL */,
    const std::unordered_set<SubscriptionRequest> & /* subs */)
{
}

void Controller::debug()
{
    std::lock_guard g(this->subscriptionsMutex);
    for (const auto &[request, subscription] : this->subscriptions)
    {
        QString sessionID;
        auto connection = subscription.connection.lock();
        if (connection)
        {
            auto *connection2 =
                dynamic_cast<Connection *>(connection->getListener());
            if (connection2)
            {
                sessionID = connection2->getSessionID();
            }
            else
            {
                sessionID = "BAD";
            }
        }
        else
        {
            sessionID = "DEAD";
        }

        qCInfo(LOG).noquote().nospace()
            << request << " (" << qmagicenum::enumName(subscription.state)
            << ") -> " << sessionID;
    }

    boost::asio::post(this->ioContext, [this] {
        for (const auto &weakConnection : this->connections)
        {
            auto connection = weakConnection.lock();
            if (connection)
            {
                auto *connection2 =
                    dynamic_cast<Connection *>(connection->getListener());
                if (connection2)
                {
                    // qCInfo(LOG)
                    //     << "Connected to" << connection2->getSessionID();
                    connection2->debug();
                }
            }
            else
            {
                qCInfo(LOG) << "Dead connection";
            }
        }
    });
}

void Controller::subscribe(const SubscriptionRequest &request, bool isRetry,
                           SubscriptionGeneration generation)
{
    if (this->quitting)
    {
        return;
    }

    // 1. Flush dead connections (maybe this should not be done here)
    // TODO: implement

    {
        std::lock_guard lock(this->subscriptionsMutex);
        auto it = this->subscriptions.find(request);
        if (it == this->subscriptions.end() ||
            it->second.generation != generation)
        {
            qCDebug(LOG) << "Ignoring stale subscribe request for" << request;
            return;
        }

        if (it->second.refCount == 0)
        {
            if (it->second.state == Subscription::State::Subscribing ||
                it->second.state == Subscription::State::Retrying)
            {
                this->subscriptions.erase(it);
            }
            return;
        }

        auto &subscription = it->second;
        if (isRetry)
        {
            if (subscription.state != Subscription::State::Retrying ||
                subscription.retryTimer == nullptr)
            {
                qCDebug(LOG) << "Ignoring stale retry request for" << request;
                return;
            }

            qCDebug(LOG) << "Retry subscribe request for" << request;
            subscription.retryTimer.reset();
        }
        else
        {
            if (subscription.state != Subscription::State::Subscribing)
            {
                qCDebug(LOG)
                    << "Ignoring stale new subscribe request for" << request;
                return;
            }
            qCDebug(LOG) << "New subscribe request for" << request;
        }

        assert(subscription.retryTimer == nullptr);
    }

    uint32_t openButNotReadyConnections = 0;

    // 2. Check if any currently open connection can handle this subscription
    auto viableConnection = this->getViableConnection(
        request.sessionKey(), openButNotReadyConnections);

    if (viableConnection.has_value())
    {
        const auto &connection = *viableConnection;
        auto *listener = dynamic_cast<Connection *>(connection->getListener());

        assert(listener != nullptr && "Something goofy has gone wrong, Session "
                                      "listener must be our Connection type");

        qCDebug(LOG) << "Make helix request for" << request;
        const auto helix = this->helixFor(request);
        auto *api = helix ? helix.get() : getHelix();
        api->createEventSubSubscription(
            request, listener->getSessionID(),
            [this, request, generation,
             weakConnection{std::weak_ptr<lib::Session>(connection)}](
                const auto &res) {
                qCDebug(LOG) << "Subscription success" << request;
                this->markRequestSubscribed(request, generation, weakConnection,
                                            res.subscriptionID);
            },
            [this, request, generation](const auto &error,
                                        const auto &errorString) {
                using Error = HelixCreateEventSubSubscriptionError;

                bool retry = false;
                switch (error)
                {
                    case Error::BadRequest:
                        qCDebug(LOG) << "Bad request" << errorString << request;
                        break;

                    case Error::Unauthorized:
                        qCDebug(LOG)
                            << "Unauthorized" << errorString << request;
                        break;

                    case Error::Forbidden:
                        qCDebug(LOG) << "Forbidden" << errorString << request;
                        break;

                    case Error::Conflict:
                        // This session ID is already subscribed to this request, some logic of ours is wrong
                        qCWarning(LOG) << "Conflict" << errorString << request;
                        break;

                    case Error::Ratelimited:
                        qCDebug(LOG) << "Ratelimited" << errorString << request;
                        break;

                    case Error::NoSession:
                        qCDebug(LOG) << "Session expired, retrying"
                                     << errorString << request;
                        retry = true;
                        break;

                    case Error::Forwarded:
                    default:
                        qCWarning(LOG) << "Unhandled error, retrying "
                                          "subscription"
                                       << errorString << request;
                        retry = true;
                        break;
                }

                if (retry)
                {
                    boost::asio::post(
                        this->ioContext, [this, request, generation] {
                            this->retrySubscription(request, generation);
                        });
                }
                else
                {
                    this->markRequestFailed(request, generation);
                }
            });

        return;
    }

    if (openButNotReadyConnections == 0)
    {
        // No connection was available to handle this subscription request, create a new connection
        this->createConnection();
    }
    else if (openButNotReadyConnections > 1)
    {
        // There should only ever be 0 or 1
        qCWarning(LOG) << "We have" << openButNotReadyConnections
                       << "open but no ready connections";
    }

    this->retrySubscription(request, generation);
}

std::shared_ptr<IHelix> Controller::helixFor(const SubscriptionRequest &request)
{
    std::lock_guard lock(this->subscriptionsMutex);
    auto it = this->subscriptions.find(request);
    if (it != this->subscriptions.end() && it->second.helix)
    {
        return it->second.helix;
    }
    return request.helix;
}

std::optional<std::shared_ptr<lib::Session>> Controller::getViableConnection(
    const QString &ownerTwitchUserID, uint32_t &openButNotReadyConnections)
{
    for (const auto &weakConnection : this->connections)
    {
        auto connection = weakConnection.lock();
        if (!connection)
        {
            // TODO: remove it here?
            continue;
        }

        auto *listener = dynamic_cast<Connection *>(connection->getListener());

        if (!listener)
        {
            continue;  // dead connection
        }

        if (listener->getSessionID().isEmpty())
        {
            // This connection is open but it's not ready (i.e. no welcome has been posted yet)
            ++openButNotReadyConnections;
            continue;
        }

        if (!listener->canHandleSubscriptionFrom(ownerTwitchUserID))
        {
            continue;  // Connection is active with another Twitch User's subscriptions
        }

        // TODO: Check if this listener has room for another subscription

        return connection;
    }

    return {};
}

void Controller::createConnection()
{
    this->createConnection(this->eventSubHost, this->eventSubPort,
                           this->eventSubPath, std::make_unique<Connection>());
}

void Controller::createConnection(std::string host, std::string port,
                                  std::string path,
                                  std::unique_ptr<lib::Listener> listener)
{
    qCDebug(LOG) << "Create EventSub connection";

    try
    {
        boost::asio::ssl::context sslContext{
            boost::asio::ssl::context::tlsv12_client};

#ifndef NDEBUG
        if (!getApp()->getArgs().useLocalEventsub)
#endif
        {
            sslContext.set_verify_mode(
                boost::asio::ssl::verify_peer |
                boost::asio::ssl::verify_fail_if_no_peer_cert);
            sslContext.set_default_verify_paths();

            boost::certify::enable_native_https_server_verification(sslContext);
        }

        auto connection = std::make_shared<lib::Session>(
            this->ioContext, sslContext, std::move(listener), this->logProxy);

        this->registerConnection(connection);

        auto proxy = eventSubProxyOptions(host);
        connection->run(std::move(host), std::move(port), std::move(path),
                        this->userAgent, std::move(proxy));
    }
    catch (std::exception &e)
    {
        qCWarning(LOG) << "Error in EventSub run thread" << e.what();
    }
}

void Controller::registerConnection(std::weak_ptr<lib::Session> &&connection)
{
    this->threadGuard->guard();

    this->connections.emplace_back(std::move(connection));
}

void Controller::retrySubscription(const SubscriptionRequest &request,
                                   SubscriptionGeneration generation)
{
    if (this->quitting || isAppAboutToQuit())
    {
        qCDebug(LOG) << "retrySubscription, but app is quitting" << request;
        return;
    }

    std::lock_guard lock(this->subscriptionsMutex);

    auto it = this->subscriptions.find(request);
    if (it == this->subscriptions.end() || it->second.generation != generation)
    {
        qCDebug(LOG) << "Ignoring stale subscription retry for" << request;
        return;
    }

    auto &subscription = it->second;

    if (subscription.refCount == 0)
    {
        qCDebug(LOG) << "No one is interested in this subscription anymore, "
                        "stop trying"
                     << request << "from state"
                     << qmagicenum::enumName(subscription.state);
        qCDebug(LOG) << "Set state to unsubscribed" << request;
        subscription.state = Subscription::State::Unsubscribed;

        this->subscriptions.erase(it);

        return;
    }

    if (subscription.state != Subscription::State::Subscribing &&
        subscription.state != Subscription::State::Retrying)
    {
        qCDebug(LOG) << "Ignoring subscription retry for" << request
                     << "from state"
                     << qmagicenum::enumName(subscription.state);
        return;
    }

    if (subscription.retryTimer != nullptr)
    {
        qCDebug(LOG) << "Subscription retry already scheduled for" << request;
        return;
    }

    if (subscription.state != Subscription::State::Retrying)
    {
        qCDebug(LOG) << "Set state to retrying" << request;
        subscription.state = Subscription::State::Retrying;
    }

    // we don't need a strong RNG here
    // NOLINTNEXTLINE(cert-*)
    std::chrono::milliseconds jitter{std::rand() % 256};

    auto retryTimer =
        std::make_unique<boost::asio::system_timer>(this->ioContext);
    retryTimer->expires_after(subscription.backoff.next() + jitter);
    retryTimer->async_wait([this, request, generation](const auto &ec) {
        if (this->quitting || isAppAboutToQuit())
        {
            qCDebug(LOG)
                << "Retry was going to fire, but app is quitting so we won't."
                << request;
            return;
        }

        if (!ec)
        {
            qCDebug(LOG) << "Firing retry" << request;
            // The timer passed naturally
            this->subscribe(request, true, generation);
        }
        else
        {
            qCDebug(LOG) << "Retry timer for" << request << "was cancelled";
            // If we mark the request as unsubscribed here, and we had to actually unsubscribe,
            // if an actual unsubscribe happens then it'll go from Unsubscribed -> ACTUALLY unsubscribed
            //
            // We might still need to update the state here, but we might want some new state for that
            // e.g. RetryCancelled or something
            // this->markRequestUnsubscribed(request);
        }
    });

    assert(subscription.retryTimer == nullptr &&
           "Timer should not already be set");

    subscription.retryTimer = std::move(retryTimer);
}

void Controller::markRequestSubscribed(const SubscriptionRequest &request,
                                       SubscriptionGeneration generation,
                                       std::weak_ptr<lib::Session> connection,
                                       const QString &subscriptionID)
{
    if (this->quitting)
    {
        return;
    }

    bool shouldRetry = false;
    bool shouldUnsubscribe = false;
    {
        std::lock_guard lock(this->subscriptionsMutex);

        auto it = this->subscriptions.find(request);
        if (it != this->subscriptions.end() &&
            it->second.generation == generation &&
            (it->second.state == Subscription::State::Subscribing ||
             it->second.state == Subscription::State::Retrying))
        {
            auto strong = connection.lock();
            auto *listener =
                strong ? dynamic_cast<Connection *>(strong->getListener())
                       : nullptr;
            auto &subscription = it->second;
            if (subscription.refCount == 0)
            {
                if (subscriptionID.isEmpty())
                {
                    this->subscriptions.erase(it);
                    return;
                }

                if (listener)
                {
                    listener->markRequestSubscribed(request);
                }
                subscription.connection = std::move(connection);
                subscription.subscriptionID = subscriptionID;
                subscription.state = Subscription::State::Unsubscribing;
                shouldUnsubscribe = true;
            }
            else if (listener)
            {
                listener->markRequestSubscribed(request);

                subscription.connection = std::move(connection);
                subscription.subscriptionID = subscriptionID;
                qCDebug(LOG) << "Set state to subscribed" << request;
                subscription.state = Subscription::State::Subscribed;
                subscription.backoff.reset();
                return;
            }
            else
            {
                shouldRetry = true;
            }
        }
    }

    if (shouldUnsubscribe)
    {
        this->deleteSubscription(request, generation, subscriptionID);
        return;
    }

    qCDebug(LOG) << "Cleaning up stale EventSub subscription" << request;
    if (!subscriptionID.isEmpty())
    {
        auto *api = request.helix ? request.helix.get() : getHelix();
        api->deleteEventSubSubscription(
            subscriptionID, [] {},
            [subscriptionID](const auto &errorMessage) {
                qCWarning(LOG) << "Failed to delete stale EventSub subscription"
                               << subscriptionID << errorMessage;
            });
    }

    if (shouldRetry)
    {
        boost::asio::post(this->ioContext, [this, request, generation] {
            this->retrySubscription(request, generation);
        });
    }
}

void Controller::markRequestFailed(const SubscriptionRequest &request,
                                   SubscriptionGeneration generation)
{
    if (this->quitting)
    {
        return;
    }

    qCWarning(LOG) << "Request" << request << "marked as failed";

    std::lock_guard lock(this->subscriptionsMutex);

    auto it = this->subscriptions.find(request);
    if (it == this->subscriptions.end() ||
        it->second.generation != generation ||
        (it->second.state != Subscription::State::Subscribing &&
         it->second.state != Subscription::State::Retrying))
    {
        qCDebug(LOG) << "Ignoring stale failed request" << request;
        return;
    }

    if (it->second.refCount == 0)
    {
        this->subscriptions.erase(it);
        return;
    }

    qCDebug(LOG) << "Set state to failed" << request;
    it->second.state = Subscription::State::Failed;
}

void Controller::markRequestUnsubscribed(const SubscriptionRequest &request,
                                         SubscriptionGeneration generation)
{
    if (this->quitting)
    {
        return;
    }

    SubscriptionGeneration nextGeneration = 0;
    {
        std::lock_guard lock(this->subscriptionsMutex);

        auto it = this->subscriptions.find(request);
        if (it == this->subscriptions.end() ||
            it->second.generation != generation ||
            it->second.state != Subscription::State::Unsubscribing)
        {
            qCDebug(LOG) << "Ignoring stale unsubscribe completion for"
                         << request;
            return;
        }

        auto &subscription = it->second;
        assert(subscription.retryTimer == nullptr);
        qCDebug(LOG) << "Request" << request
                     << "marked as unsubscribed from state"
                     << qmagicenum::enumName(subscription.state);

        qCDebug(LOG) << "Set state to unsubscribed" << request;
        subscription.state = Subscription::State::Unsubscribed;
        subscription.subscriptionID.clear();
        subscription.backoff.reset();
        auto conn = subscription.connection.lock();
        if (conn)
        {
            auto *listener = dynamic_cast<Connection *>(conn->getListener());
            if (listener)
            {
                listener->markRequestUnsubscribed(request);
            }
        }
        subscription.connection = {};

        if (subscription.refCount == 0)
        {
            this->subscriptions.erase(it);
            return;
        }

        // Someone subscribed in the meantime.
        subscription.state = Subscription::State::Subscribing;
        subscription.generation = ++this->nextSubscriptionGeneration;
        nextGeneration = subscription.generation;
    }

    boost::asio::post(this->ioContext, [this, request, nextGeneration] {
        this->subscribe(request, false, nextGeneration);
    });
}

void Controller::clearConnections()
{
    std::erase_if(this->connections, [](const auto &it) {
        auto conn = it.lock();
        return !conn || !conn->getListener();
    });
}

}  // namespace chatterino::eventsub
