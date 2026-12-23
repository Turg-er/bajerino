// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "util/DisplayTime.hpp"

#include "Application.hpp"
#include "singletons/Settings.hpp"

#include <QTimeZone>

namespace chatterino {

QDateTime toDisplayTime(const QDateTime &time)
{
    const auto id = getSettings()->timeZone.getValue().toUtf8();
    // An empty ID isn't always an invalid time zone
    if (const QTimeZone zone(id); !id.isEmpty() && zone.isValid())
    {
        return time.toTimeZone(zone);
    }

#ifdef CHATTERINO_WITH_TESTS
    if (const auto *app = tryGetApp(); app != nullptr && app->isTest())
    {
        return time.toUTC();
    }
#endif

    return time.toLocalTime();
}

}  // namespace chatterino
