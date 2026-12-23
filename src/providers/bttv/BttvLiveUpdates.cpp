// SPDX-FileCopyrightText: 2023 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "providers/bttv/BttvLiveUpdates.hpp"

#include "common/Env.hpp"
#include "liveupdates/BttvLiveUpdateClient.hpp"
#include "providers/liveupdates/BasicPubSubManager.hpp"
#include "providers/NetworkConfigurationProvider.hpp"

#include <QJsonDocument>

#include <unordered_map>
#include <utility>

namespace chatterino {

using namespace Qt::StringLiterals;

class BttvLiveUpdatesPrivate
    : public BasicPubSubManager<BttvLiveUpdatesPrivate, BttvLiveUpdateClient>
{
public:
    BttvLiveUpdatesPrivate(BttvLiveUpdates &parent, QString host);
    ~BttvLiveUpdatesPrivate() override;
    BttvLiveUpdatesPrivate(const BttvLiveUpdatesPrivate &) = delete;
    BttvLiveUpdatesPrivate(const BttvLiveUpdatesPrivate &&) = delete;
    BttvLiveUpdatesPrivate &operator=(const BttvLiveUpdatesPrivate &) = delete;
    BttvLiveUpdatesPrivate &operator=(const BttvLiveUpdatesPrivate &&) = delete;

    std::shared_ptr<BttvLiveUpdateClient> makeClient();
    std::shared_ptr<BttvLiveUpdateClient> anyClient();

    // Contains all joined Twitch channel-ids and the user-ids used to join
    std::unordered_map<QString, QString> joinedChannels;
    BttvLiveUpdates &parent;

    friend BasicPubSubManager<BttvLiveUpdates, BttvLiveUpdateClient>;
    friend BttvLiveUpdates;
};

BttvLiveUpdatesPrivate::BttvLiveUpdatesPrivate(BttvLiveUpdates &parent,
                                               QString host)
    : BasicPubSubManager(std::move(host), u"BTTV"_s,
                         NetworkConfigurationProvider::webSocketProxyFromEnv(
                             Env::get(), ProxyConnection::ThirdParty))
    , parent(parent)
{
}

BttvLiveUpdatesPrivate::~BttvLiveUpdatesPrivate()
{
    this->stop();
}

std::shared_ptr<BttvLiveUpdateClient> BttvLiveUpdatesPrivate::makeClient()
{
    return std::make_shared<BttvLiveUpdateClient>(this->parent);
}

std::shared_ptr<BttvLiveUpdateClient> BttvLiveUpdatesPrivate::anyClient()
{
    if (this->clients().empty())
    {
        return nullptr;
    }
    return this->clients().begin()->second;
}

BttvLiveUpdates::BttvLiveUpdates(QString host)
    : private_(std::make_unique<BttvLiveUpdatesPrivate>(*this, std::move(host)))
{
}

BttvLiveUpdates::~BttvLiveUpdates() = default;

void BttvLiveUpdates::joinChannel(const QString &channelID,
                                  const QString &userID)
{
    this->subscribeChannel(channelID);
    if (!userID.isEmpty())
    {
        this->private_->joinedChannels.insert_or_assign(channelID, userID);
        this->private_->subscribe({BttvLiveUpdateBroadcastMe{
            .twitchID = channelID, .userID = userID}});
    }
}

void BttvLiveUpdates::subscribeChannel(const QString &channelID)
{
    if (this->private_->joinedChannels.emplace(channelID, QString{}).second)
    {
        this->private_->subscribe(
            {BttvLiveUpdateSubscriptionChannel{channelID}});
    }
}

void BttvLiveUpdates::partChannel(const QString &id)
{
    auto it = this->private_->joinedChannels.find(id);
    if (it != this->private_->joinedChannels.end())
    {
        auto userID = std::move(it->second);
        this->private_->joinedChannels.erase(it);
        if (!userID.isEmpty())
        {
            this->private_->unsubscribe(
                {BttvLiveUpdateBroadcastMe{.twitchID = id, .userID = userID}});
        }
        this->private_->unsubscribe({BttvLiveUpdateSubscriptionChannel{id}});
    }
}

void BttvLiveUpdates::broadcastMe(const QString &channelID,
                                  const QString &userID)
{
    auto client = this->private_->anyClient();
    if (client)
    {
        client->broadcastMe(channelID, userID);
    }
}

void BttvLiveUpdates::stop()
{
    this->private_->stop();
}

const liveupdates::Diag &BttvLiveUpdates::diag() const
{
    return this->private_->diag;
}

}  // namespace chatterino
