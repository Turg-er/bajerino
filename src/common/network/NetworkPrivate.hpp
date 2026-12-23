// SPDX-FileCopyrightText: 2018 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include "common/Common.hpp"
#include "common/network/NetworkCommon.hpp"

#include <QHttpMultiPart>
#include <QNetworkRequest>
#include <QPointer>
#include <QTimer>

#include <memory>
#include <optional>
#include <stop_token>

class QNetworkReply;
class QVersionNumber;

namespace chatterino {

class NetworkResult;

namespace network::detail {
/// Returns true for Twitch's website and APIs, but not for its image CDNs.
bool isTwitchUrl(const QUrl &url);

/// Returns true if a request must use the proxy in a selective proxy mode.
///
/// BAJERINO_PROXY_TWITCH_AUTHED_ONLY only covers requests to Twitch which
/// include a token. BAJERINO_PROXY_TWITCH covers all requests to Twitch.
bool needsTwitchProxy(const QNetworkRequest &request, bool authedOnly);

bool needsTwitchCdnHttp1(const QUrl &url, const QVersionNumber &qtVersion);
}  // namespace network::detail

class NetworkRequester : public QObject
{
    Q_OBJECT

Q_SIGNALS:
    void requestUrl();
};

class NetworkData
{
public:
    NetworkData();
    ~NetworkData();
    NetworkData(const NetworkData &) = delete;
    NetworkData(NetworkData &&) = delete;
    NetworkData &operator=(const NetworkData &) = delete;
    NetworkData &operator=(NetworkData &&) = delete;

    QNetworkRequest request;
    bool hasCaller{};
    QPointer<QObject> caller;
    bool cache{};
    QString cacheFilePath;
    std::function<bool(const QByteArray &)> cacheValidator;
    bool executeConcurrently{};
    bool useProxy{};
    std::stop_token cancellation;
    /// Hide the request body in logs
    bool hideRequestBody = false;

    NetworkSuccessCallback onSuccess;
    NetworkErrorCallback onError;
    NetworkFinallyCallback finally;

    NetworkRequestType requestType = NetworkRequestType::Get;

    QByteArray payload;
    std::unique_ptr<QHttpMultiPart, DeleteLater> multiPartPayload;

    /// By default, there's no explicit timeout for the request.
    /// To set a timeout, use NetworkRequest's timeout method
    std::optional<std::chrono::milliseconds> timeout{};
    std::optional<qsizetype> maximumResponseSize{};
#ifndef NDEBUG
    bool ignoreSslErrors = false;  // for local eventsub
#endif

    QString getHash();

    void emitSuccess(NetworkResult &&result);
    void emitError(NetworkResult &&result);
    void emitFinally();

    QString typeString() const;

private:
    QString hash_;
};

void load(std::shared_ptr<NetworkData> &&data);

}  // namespace chatterino
