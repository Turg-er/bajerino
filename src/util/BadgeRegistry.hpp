// SPDX-FileCopyrightText: 2025 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include "common/Aliases.hpp"

#include <QCache>
#include <QJsonObject>

#include <cstdint>
#include <optional>
#include <shared_mutex>
#include <span>
#include <variant>

namespace chatterino {

namespace seventv::eventapi {
struct TwitchUser;
struct KickUser;
using User = std::variant<TwitchUser, KickUser>;
}  // namespace seventv::eventapi

struct Emote;
using EmotePtr = std::shared_ptr<const Emote>;

class BadgeRegistry
{
public:
    virtual ~BadgeRegistry() = default;

    /// Return the badge, if any, that is assigned to the user
    std::optional<EmotePtr> getBadge(const UserId &id) const;

    std::optional<EmotePtr> getKickBadge(uint64_t id) const;
    std::optional<EmotePtr> getBadgeByID(const QString &id) const;

    /// Assign the given badge to the user
    void assignBadgeToUser(const QString &badgeID, const UserId &userID,
                           std::optional<std::uint64_t> lookup = {});
    std::uint64_t beginAssignmentLookup(const UserId &userID);

    void assignBadgeToUsers(const QString &badgeID,
                            std::span<const seventv::eventapi::User> users);

    /// Remove the given badge from the user
    void clearBadgeFromUser(const QString &badgeID, const UserId &userID);

    void clearBadgeFromUsers(const QString &badgeID,
                             std::span<const seventv::eventapi::User> users);

    /// Register a new known badge
    /// The json object will contain all information about the badge, like its ID & its images
    /// @returns The badge's ID
    QString registerBadge(const QJsonObject &badgeJson,
                          bool updateExisting = true);

protected:
    BadgeRegistry() = default;
    bool isBadgeAssigned(const QString &id) const;

    virtual QString idForBadge(const QJsonObject &badgeJson) const = 0;
    virtual EmotePtr createBadge(const QString &id,
                                 const QJsonObject &badgeJson) const = 0;

private:
    /// Mutex for both `badgeMap_` and `knownBadges_`
    mutable std::shared_mutex mutex_;

    /// user-id => badge-id
    std::unordered_map<QString, QString> badgeMap_;
    QCache<QString, std::uint64_t> assignmentLookups_{2048};
    std::uint64_t nextAssignmentLookup_ = 0;
    /// user-id => badge-id
    std::unordered_map<uint64_t, QString> kickBadgeMap_;
    /// badge-id => badge
    std::unordered_map<QString, EmotePtr> knownBadges_;
};

}  // namespace chatterino
