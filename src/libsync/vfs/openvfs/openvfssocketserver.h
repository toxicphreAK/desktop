/*
 * SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include "owncloudlib.h"

#include "openvfsprotocol.h"

#include <QHash>
#include <QList>
#include <QObject>
#include <QPointer>

#include <functional>

class QLocalServer;
class QLocalSocket;

namespace OCC {

/** Listens for the openVFS FUSE process and answers its hydration requests.
 *
 * openVFS is started with `-s <socketPath>` and connects to us, so we are the
 * server. This is deliberately not part of SocketApi: different protocol,
 * different trust boundary - openVFS documents its socket as local and
 * unauthenticated - and SocketApi's socket is shared across every folder and
 * every shell extension.
 *
 * The server owns the protocol and the bookkeeping, not the downloading. It
 * emits hydrationRequested() and waits to be told the outcome through
 * hydrationSucceeded() / hydrationFailed().
 */
class OWNCLOUDSYNC_EXPORT OpenVfsSocketServer : public QObject
{
    Q_OBJECT

public:
    explicit OpenVfsSocketServer(QObject *parent = nullptr);
    ~OpenVfsSocketServer() override;

    /** Start listening on @p socketPath.
     *
     * A socket file left behind by a previous run is removed first: it is a
     * dead inode that would otherwise make every future start fail.
     */
    Result<void, QString> listen(const QString &socketPath);

    /// Stop listening and drop every connection. Safe to call when not listening.
    void close();

    [[nodiscard]] bool isListening() const;
    [[nodiscard]] QString socketPath() const;

    /// Number of distinct files with a hydration outstanding.
    [[nodiscard]] int pendingHydrationCount() const;

    /// Number of requests waiting on @p fileId, across all connections.
    [[nodiscard]] int waiterCount(const QByteArray &fileId) const;

    /// The version string reported in the handshake. Defaults to the client version.
    void setClientVersion(const QString &version);

public Q_SLOTS:
    /// Tell every request waiting on @p fileId that the file is now hydrated.
    void hydrationSucceeded(const QByteArray &fileId);

    /// Tell every request waiting on @p fileId that hydration failed.
    void hydrationFailed(const QByteArray &fileId, const QString &error);

Q_SIGNALS:
    /** A dehydrated file was opened and needs its contents.
     *
     * Emitted once per file while a hydration is outstanding. Several processes
     * opening the same file - which is normal, a file manager will stat and
     * open in quick succession - produce one signal and one reply each, so the
     * receiver never needs to deduplicate and no caller is left unanswered.
     *
     * @param requester the application openVFS saw doing the open, for logging
     */
    void hydrationRequested(const QByteArray &fileId, const QString &path, const QString &requester);

    /// The FUSE process connected and completed the version handshake.
    void connected();

    /// The last connection went away.
    void disconnected();

private:
    struct Waiter
    {
        QPointer<QLocalSocket> socket;
        QString id;
    };

    struct Connection
    {
        OpenVfsProtocol::MessageReassembler reassembler;
    };

    void onNewConnection();
    void onReadyRead(QLocalSocket *socket);
    void onDisconnected(QLocalSocket *socket);
    void handleMessage(QLocalSocket *socket, const OpenVfsProtocol::Message &message);
    void handleHydrateFile(QLocalSocket *socket, const OpenVfsProtocol::Message &message);
    void replyToWaiters(const QByteArray &fileId, const std::function<QByteArray(const QString &)> &makeReply);

    QLocalServer *_server = nullptr;
    QString _socketPath;
    QString _clientVersion;
    QHash<QLocalSocket *, Connection> _connections;
    QHash<QByteArray, QList<Waiter>> _waiters;
};

} // namespace OCC
