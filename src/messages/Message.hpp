// SPDX-FileCopyrightText: 2017 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include "controllers/highlights/HighlightResult.hpp"
#include "messages/MessageFlag.hpp"
#include "providers/twitch/api/HelixEnums.hpp"
#include "providers/twitch/ChannelPointReward.hpp"
#include "util/QStringHash.hpp"

#include <QColor>
#include <QDateTime>

#include <chrono>
#include <cinttypes>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

class QJsonObject;

namespace chatterino {
class MessageElement;
class MessageThread;
class TwitchBadge;
class ScrollbarHighlight;
namespace automod {
struct ReviewItem;
}

enum class MessagePlatform : uint8_t {
    AnyOrTwitch,
    Kick,
    YouTube,
    TikTok,
};

struct Message;
using MessagePtr = std::shared_ptr<const Message>;
using MessagePtrMut = std::shared_ptr<Message>;
struct Message {
    Message();
    ~Message();

    Message(const Message &) = delete;
    Message &operator=(const Message &) = delete;

    Message(Message &&) = delete;
    Message &operator=(Message &&) = delete;

    // Making this a mutable means that we can update a messages flags,
    // while still keeping Message constant. This means that a message's flag
    // can be updated without the renderer being made aware, which might be bad.
    // This is a temporary effort until we can figure out what the right
    // const-correct way to deal with this is.
    // This might bring race conditions with it
    mutable MessageFlags flags;
    QString id;
    QString searchText;
    QString messageText;
    // TODO: This field is used ambiguously, it could use a comment or a name change to
    // clarify the intent of the field
    QString loginName;
    QString displayName;
    QString localizedName;
    QString userID;
    /// The username of the user being banned, warned, modded, etc.
    /// For chat clears, this is the moderator who cleared chat.
    /// For message deletions, this is "msg:<message ID>" instead of a username.
    QString targetUser;
    QString channelName;
    QColor usernameColor;
    QDateTime timestamp;
    std::chrono::steady_clock::time_point createdAt =
        std::chrono::steady_clock::now();

    /// List of Twitch badges associated with this message
    std::vector<TwitchBadge> twitchBadges;

    /// Authority badges the author only has in the source channel of a shared
    /// chat message. These are also included in `twitchBadges`.
    std::unique_ptr<const std::vector<TwitchBadge>> sharedChatSourceBadges;

    std::unordered_map<QString, QString> twitchBadgeInfos;

    /// List of external badges associated with this message
    /// The badge should follow the following format: "provider:badgename". e.g.:
    ///  - betterttv:pro
    ///  - frankerfacez:mod
    ///  - 7tv:sub
    QStringList externalBadges;

    std::shared_ptr<QColor> highlightColor;
    std::shared_ptr<const std::vector<HighlightMatch>> highlightMatches;
    std::shared_ptr<const automod::ReviewItem> autoModReview;

    std::shared_ptr<MessageThread> replyThread;
    MessagePtr replyParent;
    MessagePtr translatedFrom;
    enum class ReplyStatus : std::uint8_t {
        /// message has no reply thread, and message is not replyable
        ///
        /// e.g. due to message being deleted or too old
        NotReplyable,

        /// message has no reply thread, but message is replyable
        Replyable,

        /// message is part of a reply thread. both message & thread are replyable
        ReplyableWithThread,

        /// message is part of a reply thread. thread is replyable, but message is not replyable
        ///
        /// e.g. due to message being deleted or too old
        NotReplyableWithThread,

        /// message is part of a reply thread. neither reply or message is replyable
        ///
        /// e.g. due to message at the top of the thread being deleted
        NotReplyableDueToThread,
    };
    ReplyStatus isReplyable() const;
    enum class ClientDetectionStatus : std::uint8_t {
        Unknown = 0,
        Web,
        Android,
        IOS,
        Abnormal,
    };
    static QString clientDetectionStatusToString(ClientDetectionStatus status);
    static ClientDetectionStatus classifyClientNonce(const QString &nonce);

    uint32_t count = 1;

    /// Can this message be modified?
    ///
    /// Our rendering and layout code expects messages to be mostly immutable.
    /// Thus, when this flag is set, this message may not be modified.
    /// Only flags and this member can be modified safely (from the GUI thread).
    /// This is only used for plugins right now. This value is only ever set to
    /// true.
    mutable bool frozen = false;

    MessagePlatform platform = MessagePlatform::AnyOrTwitch;

    std::vector<std::unique_ptr<MessageElement>> elements;
    ClientDetectionStatus clientDetection = ClientDetectionStatus::Unknown;

    bool emoteOnly = false;

    ScrollbarHighlight getScrollBarHighlight() const;
    bool isHiddenByClientNonce() const;
    bool usesTwitchGigantifyPresentation() const;

    /// Returns true if the author only has this badge in the source channel of
    /// a shared chat message (i.e. not in the channel showing the message).
    bool isSourceOnlyBadge(const TwitchBadge &badge) const;

    bool isConnectionMessage() const;
    /// Time since this message was created (not when it was sent).
    std::chrono::milliseconds age() const;

    QString getHeaderText() const;

    std::shared_ptr<ChannelPointReward> reward = nullptr;
    QString sharedChatSourceId;
    uint32_t bits{0};
    HelixAnnouncementColor announcementColor{HelixAnnouncementColor::Primary};

    /// Returns an identical, non-frozen message, independent from this one.
    std::shared_ptr<Message> clone() const;

    QJsonObject toJson() const;

    void freeze() const
    {
        this->frozen = true;
    }
};

}  // namespace chatterino
