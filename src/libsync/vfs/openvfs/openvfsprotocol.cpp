/*
 * SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "openvfsprotocol.h"

#include <QJsonDocument>
#include <QLoggingCategory>

namespace OCC {

Q_LOGGING_CATEGORY(lcOpenVfsProtocol, "nextcloud.sync.vfs.openvfs.protocol", QtInfoMsg)

namespace {
    QByteArray encode(const QByteArray &type, const QString &id, const QJsonObject &arguments)
    {
        const QJsonObject message{
            // A string, not a number: openVFS reads it with get<string>() and
            // drops the whole reply on a type mismatch.
            {QStringLiteral("id"), id},
            {QStringLiteral("arguments"), arguments},
        };

        // Compact: a pretty-printed body contains newlines, which are the
        // message terminator.
        return type + ':' + QJsonDocument{message}.toJson(QJsonDocument::Compact) + '\n';
    }
}

QList<QByteArray> OpenVfsProtocol::MessageReassembler::feed(const QByteArray &data)
{
    QList<QByteArray> messages;

    _buffer += data;

    for (auto newline = _buffer.indexOf('\n'); newline != -1; newline = _buffer.indexOf('\n')) {
        messages.append(_buffer.left(newline));
        _buffer.remove(0, newline + 1);
    }

    if (_buffer.size() > MaxBufferSize) {
        qCWarning(lcOpenVfsProtocol) << "Discarding" << _buffer.size()
                                     << "bytes of unterminated message from the openVFS socket";
        _buffer.clear();
        _overflowed = true;
    }

    return messages;
}

void OpenVfsProtocol::MessageReassembler::clear()
{
    _buffer.clear();
    _overflowed = false;
}

Optional<OpenVfsProtocol::Message> OpenVfsProtocol::parseMessage(const QByteArray &line)
{
    if (line.isEmpty()) {
        return {};
    }

    const auto separator = line.indexOf(':');
    if (separator <= 0) {
        qCWarning(lcOpenVfsProtocol) << "Message without a type separator, ignoring";
        return {};
    }

    QJsonParseError parseError;
    const auto document = QJsonDocument::fromJson(line.mid(separator + 1), &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        qCWarning(lcOpenVfsProtocol) << "Message body is not a JSON object:" << parseError.errorString();
        return {};
    }

    const auto object = document.object();

    Message message;
    message.type = line.left(separator);
    message.id = object.value(QStringLiteral("id")).toString();
    message.arguments = object.value(QStringLiteral("arguments")).toObject();
    return message;
}

QByteArray OpenVfsProtocol::versionReply(const QString &clientVersion, int apiVersion, qint64 pid)
{
    auto version = clientVersion;
    version.remove(QLatin1Char(':'));
    version.remove(QLatin1Char('\n'));
    if (version.isEmpty()) {
        version = QStringLiteral("unknown");
    }

    return QStringLiteral("%1:%2:%3:%4\n")
        .arg(QString::fromLatin1(VersionMessage), version, QString::number(apiVersion), QString::number(pid))
        .toUtf8();
}

QByteArray OpenVfsProtocol::hydrateFileResult(const QString &id)
{
    return encode(HydrateFileResultMessage, id, {{QStringLiteral("status"), QStringLiteral("OK")}});
}

QByteArray OpenVfsProtocol::hydrateFileError(const QString &id, const QString &error)
{
    // No "status" alongside it: openVFS looks for "error" first and treats its
    // presence as the failure, so sending both only makes the log confusing.
    return encode(HydrateFileResultMessage, id,
        {{QStringLiteral("error"), error.isEmpty() ? QStringLiteral("Hydration failed") : error}});
}

} // namespace OCC
