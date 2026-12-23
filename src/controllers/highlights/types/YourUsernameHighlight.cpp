// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "controllers/highlights/types/YourUsernameHighlight.hpp"

#include "Application.hpp"
#include "controllers/accounts/AccountController.hpp"
#include "controllers/highlights/HighlightCheck.hpp"
#include "controllers/highlights/HighlightResult.hpp"
#include "providers/kick/KickAccount.hpp"
#include "providers/tiktok/TikTokAccount.hpp"
#include "providers/twitch/TwitchAccount.hpp"  // IWYU pragma: keep
#include "providers/youtube/YouTubeAccount.hpp"
#include "singletons/Settings.hpp"

#include <QRegularExpression>

#include <algorithm>
#include <utility>
#include <vector>

namespace {

/// Returns true if every match of `re` in `message` is part of a link to
/// `domain` (or one of its subdomains).
bool onlyMatchesInsideDomain(const QRegularExpression &re,
                             const QString &message, const QString &domain)
{
    static const QRegularExpression schemeRegex(R"(^https?://)");

    auto host = domain.trimmed().toLower();
    host.remove(schemeRegex);
    host =
        host.section('/', 0, 0).section('?', 0, 0).section('#', 0, 0).section(
            ':', 0, 0);
    if (host.isEmpty())
    {
        return false;
    }

    const QRegularExpression domainRegex(
        QStringLiteral(
            R"((?i)(?<![A-Z0-9.-])(?:[A-Z0-9-]+\.)*%1(?![A-Z0-9.-]))")
            .arg(QRegularExpression::escape(host)));

    std::vector<std::pair<qsizetype, qsizetype>> domains;
    for (const auto &match : domainRegex.globalMatch(message))
    {
        domains.emplace_back(match.capturedStart(), match.capturedEnd());
    }

    for (const auto &match : re.globalMatch(message))
    {
        const auto inside =
            std::ranges::any_of(domains, [&match](const auto &range) {
                return match.capturedStart() >= range.first &&
                       match.capturedEnd() <= range.second;
            });
        if (!inside)
        {
            return false;
        }
    }

    return true;
}

}  // namespace

namespace chatterino::highlights {

HighlightCheck YourUsernameHighlight::buildCheck() const
{
    using H = std::remove_pointer_t<decltype(this)>;
    using Params = HighlightCheckParams;

    auto twitchRe = [&] -> std::optional<QRegularExpression> {
        auto user = getApp()->getAccounts()->twitch.getCurrent();
        auto name = user->getUserName();
        if (user->isAnon() || name.isEmpty())
        {
            return std::nullopt;
        }

        return QRegularExpression{
            REGEX_START_BOUNDARY % QRegularExpression::escape(name) %
                REGEX_END_BOUNDARY,
            QRegularExpression::UseUnicodePropertiesOption |
                QRegularExpression::CaseInsensitiveOption,
        };
    }();
    auto kickRe = [&] -> std::optional<QRegularExpression> {
        auto user = getApp()->getAccounts()->kick.current();
        auto name = user->username();
        if (user->isAnonymous() || name.isEmpty())
        {
            return std::nullopt;
        }

        return QRegularExpression{
            REGEX_START_BOUNDARY % QRegularExpression::escape(name) %
                REGEX_END_BOUNDARY,
            QRegularExpression::UseUnicodePropertiesOption |
                QRegularExpression::CaseInsensitiveOption,
        };
    }();

    const auto otherPlatformRegex =
        [](const auto &account) -> std::optional<QRegularExpression> {
        if (account->isAnonymous())
        {
            return std::nullopt;
        }
        QStringList names;
        for (const auto &name : {account->handle(), account->displayName()})
        {
            if (!name.isEmpty())
            {
                names.push_back(QRegularExpression::escape(name));
            }
        }
        if (names.isEmpty())
        {
            return std::nullopt;
        }
        return QRegularExpression{
            REGEX_START_BOUNDARY % u"(?:" % names.join(u'|') % u")" %
                REGEX_END_BOUNDARY,
            QRegularExpression::UseUnicodePropertiesOption |
                QRegularExpression::CaseInsensitiveOption,
        };
    };
    const auto youtubeRe =
        otherPlatformRegex(getApp()->getAccounts()->youtube.current());
    const auto tiktokRe =
        otherPlatformRegex(getApp()->getAccounts()->tiktok.current());

    if (!twitchRe && !kickRe && !youtubeRe && !tiktokRe)
    {
        return {};
    }

    const auto ignoredDomain = getSettings()->blockDomainHighlights
                                   ? getSettings()->yourDomain.getValue()
                                   : QString{};

    return {
        [highlight = *this, twitchRe, kickRe, youtubeRe, tiktokRe,
         ignoredDomain](const Params &p) -> std::optional<HighlightResult> {
            if (p.self)
            {
                return std::nullopt;
            }

            switch (p.platform)
            {
                case MessagePlatform::AnyOrTwitch: {
                    if (!twitchRe ||
                        !twitchRe->match(p.originalMessage).hasMatch())
                    {
                        return std::nullopt;
                    }
                    if (!ignoredDomain.isEmpty() &&
                        onlyMatchesInsideDomain(*twitchRe, p.originalMessage,
                                                ignoredDomain))
                    {
                        return std::nullopt;
                    }
                }
                break;
                case MessagePlatform::Kick: {
                    if (!kickRe || !kickRe->match(p.originalMessage).hasMatch())
                    {
                        return std::nullopt;
                    }
                }
                break;
                case MessagePlatform::YouTube:
                    if (!youtubeRe ||
                        !youtubeRe->match(p.originalMessage).hasMatch())
                    {
                        return std::nullopt;
                    }
                    break;
                case MessagePlatform::TikTok:
                    if (!tiktokRe ||
                        !tiktokRe->match(p.originalMessage).hasMatch())
                    {
                        return std::nullopt;
                    }
                    break;
            }

            return highlight.outcome.makeSimpleResult<H>();
        },
    };
}

QDebug operator<<(QDebug dbg, const YourUsernameHighlight &v)
{
    dbg.nospace() << "YourUsernameHighlight("        //
                  << "name:" << v.name               //
                  << ',' << "enabled:" << v.enabled  //
                  << ',' << "outcome:" << v.outcome  //
                  << ')';

    return dbg;
}

}  // namespace chatterino::highlights
