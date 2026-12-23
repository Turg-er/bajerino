// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include <QDateTime>

namespace chatterino {

/// Converts `time` to the time zone from the settings, or to the system's if
/// none is set or it's unknown. Only use this for times shown to the user.
QDateTime toDisplayTime(const QDateTime &time);

}  // namespace chatterino
