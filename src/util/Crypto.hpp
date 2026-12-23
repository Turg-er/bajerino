#pragma once

#include <QString>
#include <QStringView>

namespace chatterino {

QString encryptMessage(QStringView message, QStringView encryptionPassword);

/// The length of the result of `encryptMessage` for `message`.
///
/// All characters in an encrypted message are in the BMP, so this is both the
/// number of UTF-16 code units and codepoints. It grows in steps of 16, and
/// depends on the number of UTF-8 bytes in `message`.
qsizetype encryptedMessageLength(QStringView message);

bool decryptMessage(QString &message, QStringView encryptionPassword);

bool isMaybeEncrypted(QStringView message);

}  // namespace chatterino
