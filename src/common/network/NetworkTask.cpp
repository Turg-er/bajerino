// SPDX-FileCopyrightText: 2024 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "common/network/NetworkTask.hpp"

#include "Application.hpp"
#include "common/DiagnosticPrivacy.hpp"
#include "common/Env.hpp"
#include "common/network/NetworkManager.hpp"
#include "common/network/NetworkPrivate.hpp"
#include "common/network/NetworkResult.hpp"
#include "common/QLogging.hpp"
#include "util/AbandonObject.hpp"
#include "util/DebugCount.hpp"

#include <QDeadlineTimer>
#include <QNetworkReply>
#include <QSaveFile>
#include <QtConcurrent>

#ifndef signals
#    define signals public  // the file uses signals: but we build without that
#endif
#include <private/qnetworkreplyhttpimpl_p.h>  // for QNetworkReplyHttpImplPrivate
#undef signals

namespace {

const char *seventvHttp1Key(const QUrl &url)
{
    if (url.scheme() != u"https" || url.port(443) != 443)
    {
        return nullptr;
    }

    if (url.host() == u"7tv.io")
    {
        const auto path = url.path();
        if (path.startsWith(u"/v3/users/twitch/") ||
            path.startsWith(u"/v3/users/kick/") ||
            path.startsWith(u"/v3/emote-sets/"))
        {
            return "seventvApiHttp1Until";
        }
    }
    if (url.host() == u"cdn.7tv.app" && url.path().startsWith(u"/emote/"))
    {
        return "seventvCdnHttp1Until";
    }
    return nullptr;
}

/// For DELETE requests, Qt remaps the operation to `DeleteOperation`:
/// https://github.com/qt/qtbase/blob/bc60fa052b6163bcf444dab027bd6c1e717c9845/src/network/access/qnetworkreplyhttpimpl.cpp#L141-L161
/// If we specified a body on the request. That will get dropped, because
/// `DeleteOperation` has a special handler that won't use the body.
void forceCustomOperation(QNetworkReply *reply)
{
    // We can't use dynamic_cast here, since some Qt builds are without RTTI.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
    auto *d = static_cast<QNetworkReplyPrivate *>(QObjectPrivate::get(reply));
    if (!d)
    {
        return;  // not an HTTP request?
    }
    d->operation = QNetworkAccessManager::CustomOperation;
}

}  // namespace

namespace chatterino::network::detail {

NetworkTask::NetworkTask(std::shared_ptr<NetworkData> &&data)
    : data_(std::move(data))
{
}

NetworkTask::~NetworkTask()
{
    this->cancellation_.reset();
    if (this->reply_)
    {
        this->reply_->deleteLater();
    }
}

void NetworkTask::run()
{
    if (this->data_->cancellation.stop_requested())
    {
        this->deleteLater();
        return;
    }
    this->reply_ = this->createReply();
    if (!this->reply_)
    {
        this->deleteLater();
        return;
    }

    const auto &timeout = this->data_->timeout;
    if (timeout.has_value())
    {
        this->timer_ = new QTimer(this);
        this->timer_->setSingleShot(true);
        this->timer_->start(timeout.value());
        QObject::connect(this->timer_, &QTimer::timeout, this,
                         &NetworkTask::timeout);
        QObject::connect(this->reply_, &QNetworkReply::requestSent, this,
                         [this]() {
                             this->timer_->start(*this->data_->timeout);
                         });
    }

    QObject::connect(this->reply_, &QNetworkReply::finished, this,
                     &NetworkTask::finished);
    QObject::connect(this->reply_, &QObject::destroyed, this,
                     &QObject::deleteLater);

    if (this->data_->cancellation.stop_possible())
    {
        this->cancellation_.emplace(this->data_->cancellation, [this] {
            QMetaObject::invokeMethod(
                this,
                [this] {
                    if (this->reply_ && !this->reply_->isFinished())
                    {
                        this->reply_->abort();
                    }
                },
                Qt::QueuedConnection);
        });
    }

    if (this->data_->maximumResponseSize.has_value())
    {
        QObject::connect(this->reply_, &QNetworkReply::readyRead, this, [this] {
            if (this->reply_->bytesAvailable() >
                *this->data_->maximumResponseSize)
            {
                this->responseTooLarge();
            }
        });
    }

#ifndef NDEBUG
    if (this->data_->ignoreSslErrors)
    {
        QObject::connect(this->reply_, &QNetworkReply::sslErrors, this,
                         [this](const auto &errors) {
                             this->reply_->ignoreSslErrors(errors);
                         });
    }
#endif
}

QNetworkReply *NetworkTask::createReply()
{
    const auto &data = this->data_;
    auto &request = data->request;
    auto *accessManager = NetworkManager::accessManager;
    // Proxy requests to Twitch according to the proxy mode, even if they didn't
    // opt in. Otherwise, a forgotten `useProxy()` leaks the user's IP.
    if (NetworkManager::proxiedAccessManager &&
        (data->useProxy || network::detail::needsTwitchProxy(
                               request, Env::get().proxyTwitchAuthedOnly)))
    {
        accessManager = NetworkManager::proxiedAccessManager;
    }

    assert(accessManager != nullptr);

    switch (this->data_->requestType)
    {
        case NetworkRequestType::Get: {
            if (request.attribute(QNetworkRequest::Http2AllowedAttribute, true)
                    .toBool())
            {
                this->http1Key_ = seventvHttp1Key(request.url());
            }
            if (this->http1Key_)
            {
                const auto until = accessManager->property(this->http1Key_);
                if (!until.value<QDeadlineTimer>().hasExpired())
                {
                    this->http1Key_ = nullptr;
                    request.setAttribute(QNetworkRequest::Http2AllowedAttribute,
                                         false);
                }
            }
            return accessManager->get(request);
        }

        case NetworkRequestType::Head:
            return accessManager->head(request);

        case NetworkRequestType::Delete: {
            if (data->payload.isEmpty())
            {
                return accessManager->deleteResource(request);
            }

            auto *reply = accessManager->sendCustomRequest(request, "DELETE",
                                                           data->payload);
            if (!reply)
            {
                return reply;
            }
            forceCustomOperation(reply);
            return reply;
        }

        case NetworkRequestType::Put:
            if (data->multiPartPayload)
            {
                assert(data->payload.isNull());

                return accessManager->put(request,
                                          data->multiPartPayload.get());
            }
            else
            {
                assert(data->multiPartPayload == nullptr);

                return accessManager->put(request, data->payload);
            }

        case NetworkRequestType::Post:
            if (data->multiPartPayload)
            {
                assert(data->payload.isNull());

                return accessManager->post(request,
                                           data->multiPartPayload.get());
            }
            else
            {
                assert(data->multiPartPayload == nullptr);

                return accessManager->post(request, data->payload);
            }

        case NetworkRequestType::Patch:
            if (data->multiPartPayload)
            {
                assert(data->payload.isNull());

                return accessManager->sendCustomRequest(
                    request, "PATCH", data->multiPartPayload.get());
            }
            else
            {
                assert(data->multiPartPayload == nullptr);

                return accessManager->sendCustomRequest(request, "PATCH",
                                                        data->payload);
            }
    }
    return nullptr;
}

void NetworkTask::logReply()
{
    if (!diagnostics::mayLogUrl(this->data_->request.url()))
    {
        return;
    }
    auto status =
        this->reply_->attribute(QNetworkRequest::HttpStatusCodeAttribute)
            .toInt();
    if (this->data_->requestType == NetworkRequestType::Get ||
        this->data_->requestType == NetworkRequestType::Head)
    {
        qCDebug(chatterinoHTTP).noquote()
            << this->data_->typeString() << status
            << this->data_->request.url().toString();
    }
    else
    {
        QUtf8StringView payload = this->data_->payload;
#if defined(NDEBUG) || QT_VERSION < QT_VERSION_CHECK(6, 10, 0)
        if (this->data_->hideRequestBody)
#else
        static bool alwaysShowRequestBodies =
            qEnvironmentVariableIntegerValue(
                "CHATTERINO_HTTP_ALWAYS_SHOW_REQUEST_BODY")
                .value_or(0) != 0;
        if (this->data_->hideRequestBody && !alwaysShowRequestBodies)
#endif
        {
            payload = "(redacted)";
        }
        qCDebug(chatterinoHTTP).noquote()
            << this->data_->typeString()
            << this->data_->request.url().toString() << status << payload;
    }
}

void NetworkTask::writeToCache(const QByteArray &bytes) const
{
    std::ignore = QtConcurrent::run([data = this->data_, bytes] {
        if (isAppAboutToQuit())
        {
            if (diagnostics::mayLogUrl(data->request.url()))
            {
                qCDebug(chatterinoHTTP)
                    << "Skipping cache write for" << data->request.url()
                    << "because app is about to quit";
            }
            return;
        }

        if (data->cacheValidator && !data->cacheValidator(bytes))
        {
            return;
        }

        QSaveFile cachedFile(data->cacheFilePath);

        if (cachedFile.open(QIODevice::WriteOnly) &&
            cachedFile.write(bytes) == bytes.size())
        {
            cachedFile.commit();
        }
    });
}

bool NetworkTask::tryHttp1Fallback()
{
    if (!this->http1Key_ || this->data_->cancellation.stop_requested() ||
        this->reply_->attribute(QNetworkRequest::HttpStatusCodeAttribute)
            .isValid() ||
        this->reply_->bytesAvailable() > 0 ||
        this->reply_->url() != this->reply_->request().url())
    {
        return false;
    }

    this->reply_->manager()->setProperty(
        this->http1Key_, QVariant::fromValue(QDeadlineTimer(30000)));
    return true;
}

void NetworkTask::timeout()
{
    AbandonObject guard(this);

    if (!this->reply_)
    {
        return;
    }

    const bool retryWithHttp1 = this->tryHttp1Fallback();
    // prevent abort() from calling finished()
    QObject::disconnect(this->reply_, &QNetworkReply::finished, this,
                        &NetworkTask::finished);
    this->reply_->abort();

    if (diagnostics::mayLogUrl(this->data_->request.url()))
    {
        qCDebug(chatterinoHTTP).noquote()
            << this->data_->typeString() << "[timed out]"
            << this->data_->request.url().toString();
    }

    // If we have a stuck connection, QNetworkAccessManager does not have
    // any means to detect it as stuck and may try to keep using it to issue
    // HTTP requests. This will cause all issued requests to fail with
    // a timeout and no indication that they were probably never delivered
    // to the remote server.
    //
    // Calling clearConnectionCache() removes all connections from cache,
    // forcing QNetworkAccessManager internals to open up a new healthy
    // connection.
    //
    // Since we have no good way of detecting if the request timed out because
    // of a stuck connection, clearing the connection cache on every timeout
    // seems like the only way how to reliably recover from such a situation.
    this->reply_->manager()->clearConnectionCache();

    this->data_->emitError(
        {QNetworkReply::TimeoutError, {}, {}, {}, {}, retryWithHttp1});
    this->data_->emitFinally();
}

void NetworkTask::responseTooLarge()
{
    AbandonObject guard(this);

    if (this->timer_)
    {
        this->timer_->stop();
    }

    QObject::disconnect(this->reply_, &QNetworkReply::finished, this,
                        &NetworkTask::finished);
    this->reply_->abort();

    if (diagnostics::mayLogUrl(this->data_->request.url()))
    {
        qCDebug(chatterinoHTTP).noquote()
            << this->data_->typeString() << "[response too large]"
            << this->data_->request.url().toString();
    }

    const auto status =
        this->reply_->attribute(QNetworkRequest::HttpStatusCodeAttribute);
    this->data_->emitError(
        {NetworkResult::NetworkError::ProtocolFailure, status, {}});
    this->data_->emitFinally();
}

void NetworkTask::finished()
{
    if (this->data_->maximumResponseSize &&
        this->reply_->bytesAvailable() > *this->data_->maximumResponseSize)
    {
        this->responseTooLarge();
        return;
    }

    AbandonObject guard(this);

    if (this->timer_)
    {
        this->timer_->stop();
    }

    auto *reply = this->reply_.data();
    auto status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute);
    auto etag = reply->rawHeader("ETag");

    if (reply->error() == QNetworkReply::OperationCanceledError)
    {
        if (diagnostics::mayLogUrl(this->data_->request.url()))
        {
            qCDebug(chatterinoHTTP).noquote()
                << this->data_->typeString() << "[cancelled]"
                << this->data_->request.url().toString();
        }
        return;
    }

    if (reply->error() != QNetworkReply::NoError)
    {
        this->logReply();
        const bool retryWithHttp1 =
            (reply->error() == QNetworkReply::RemoteHostClosedError ||
             reply->error() == QNetworkReply::TimeoutError) &&
            this->tryHttp1Fallback();
        this->data_->emitError({reply->error(), status, reply->readAll(),
                                std::move(etag), reply->url(), retryWithHttp1});
        this->data_->emitFinally();

        return;
    }

    QByteArray bytes = reply->readAll();

    if (this->data_->cache)
    {
        this->writeToCache(bytes);
    }

    DebugCount::increase(DebugObject::HTTPRequestSuccess);
    this->logReply();
    this->data_->emitSuccess(
        {reply->error(), status, bytes, std::move(etag), reply->url()});
    this->data_->emitFinally();
}

}  // namespace chatterino::network::detail
