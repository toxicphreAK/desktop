/*
 * SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include "owncloudlib.h"

#include "common/result.h"

#include <QByteArray>
#include <QJsonObject>
#include <QList>
#include <QString>

namespace OCC {

/** The socket protocol spoken with the openVFS FUSE process.
 *
 * openVFS connects to a Unix socket we listen on and speaks a line protocol:
 *
 *     <TYPE>:<compact json>\n
 *
 * This is a cross-project contract, so the shapes here are pinned against
 * openVFS's own source and its socketthreadtest, not only its INTEGRATION.md -
 * that document does not mention two details that will hang the FUSE process
 * if we get them wrong. See parseMessage() and hydrateFileResult().
 */
namespace OpenVfsProtocol {

    /// Sent by openVFS right after it connects; we answer with versionReply().
    constexpr auto VersionMessage = "VERSION";
    /// Sent by openVFS when a process opens a dehydrated file.
    constexpr auto HydrateFileMessage = "V2/HYDRATE_FILE";
    /// Our answer to HydrateFileMessage.
    constexpr auto HydrateFileResultMessage = "V2/HYDRATE_FILE_RESULT";

    /** The protocol generation we implement.
     *
     * Matches the "V2/" prefix on the message names.
     */
    constexpr int ApiVersion = 2;

    struct OWNCLOUDSYNC_EXPORT Message
    {
        QByteArray type;
        /** The transfer id.
         *
         * A *string* on the wire even though it holds a number, and echoed back
         * verbatim so we cannot be the ones to change its spelling.
         */
        QString id;
        QJsonObject arguments;
    };

    /** Splits a byte stream into newline-delimited messages.
     *
     * The socket is a SOCK_STREAM and carries no message boundaries: one read
     * may return half a message, several messages, or both. Anything that reads
     * a fixed buffer and parses it directly will desynchronise the moment a
     * message crosses a read boundary - which a hydration error carrying a path
     * and a server message does easily.
     */
    class OWNCLOUDSYNC_EXPORT MessageReassembler
    {
    public:
        /** A peer that never sends a newline must not be able to grow the
         *  buffer without bound. */
        static constexpr int MaxBufferSize = 1024 * 1024;

        /// Returns whatever complete messages @p data completed, without their newline.
        [[nodiscard]] QList<QByteArray> feed(const QByteArray &data);

        void clear();

        /// Whether MaxBufferSize was exceeded and the buffer had to be dropped.
        [[nodiscard]] bool overflowed() const { return _overflowed; }

    private:
        QByteArray _buffer;
        bool _overflowed = false;
    };

    /// Parses one message, without its trailing newline.
    [[nodiscard]] OWNCLOUDSYNC_EXPORT Optional<Message> parseMessage(const QByteArray &line);

    /** The reply to VersionMessage.
     *
     * openVFS splits everything after the first colon on ':' and requires
     * exactly three fields, taking the third as our pid. It uses that pid to
     * recognise our own reads and let them through without asking us to hydrate
     * - so a malformed reply here means the client hydrating in response to its
     * own sync, forever.
     *
     * Colons in @p clientVersion would add a field and break that, so they are
     * stripped.
     */
    [[nodiscard]] OWNCLOUDSYNC_EXPORT QByteArray versionReply(const QString &clientVersion, int apiVersion, qint64 pid);

    /** A successful hydration.
     *
     * openVFS reads `arguments.status` only when `arguments` has no `error`
     * key, and throws - dropping the reply entirely - if neither is present.
     * So exactly one of hydrateFileResult() and hydrateFileError() is a valid
     * answer, and an empty `arguments` is not.
     */
    [[nodiscard]] OWNCLOUDSYNC_EXPORT QByteArray hydrateFileResult(const QString &id);

    /// A failed hydration. @p error reaches openVFS's log, so make it legible.
    [[nodiscard]] OWNCLOUDSYNC_EXPORT QByteArray hydrateFileError(const QString &id, const QString &error);

} // namespace OpenVfsProtocol
} // namespace OCC
