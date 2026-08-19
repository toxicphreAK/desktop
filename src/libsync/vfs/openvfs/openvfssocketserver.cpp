/*
 * SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "openvfssocketserver.h"

#include "version.h"

#include <QCoreApplication>
#include <QFileInfo>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QLoggingCategory>

namespace OCC {

Q_LOGGING_CATEGORY(lcOpenVfsSocket, "nextcloud.sync.vfs.openvfs.socket", QtInfoMsg)

using namespace OpenVfsProtocol;

namespace {
/** Write and flush.
 *
 * QLocalSocket buffers until the event loop next runs. The peer here is a FUSE
 * process with a caller blocked in open(), so a reply sitting in our write
 * buffer is indistinguishable from a hang.
 */
void writeTo(QLocalSocket *socket, const QByteArray &data)
{
    socket->write(data);
    socket->flush();
}
}

OpenVfsSocketServer::OpenVfsSocketServer(QObject *parent)
    : QObject(parent)
    , _clientVersion(QStringLiteral(MIRALL_VERSION_STRING))
{
}

OpenVfsSocketServer::~OpenVfsSocketServer()
{
    close();
}

void OpenVfsSocketServer::setClientVersion(const QString &version)
{
    _clientVersion = version;
}

Result<void, QString> OpenVfsSocketServer::listen(const QString &socketPath)
{
    if (socketPath.isEmpty()) {
        return tr("No socket path was configured for the virtual files backend");
    }

    close();

    // A socket file from a previous run - a crash, a kill -9 - is a dead inode
    // that bind() would refuse. Removing it is safe: if a live server were
    // holding it we could not be starting a second backend for the same folder.
    QLocalServer::removeServer(socketPath);

    _server = new QLocalServer(this);
    // The socket carries no authentication, so it must not be reachable by
    // other users on the machine.
    _server->setSocketOptions(QLocalServer::UserAccessOption);

    if (!_server->listen(socketPath)) {
        const auto error = _server->errorString();
        qCWarning(lcOpenVfsSocket) << "Could not listen on" << socketPath << error;
        delete _server;
        _server = nullptr;
        return tr("Could not listen on %1: %2").arg(socketPath, error);
    }

    _socketPath = socketPath;
    connect(_server, &QLocalServer::newConnection, this, &OpenVfsSocketServer::onNewConnection);

    qCInfo(lcOpenVfsSocket) << "Listening for the virtual files backend on" << socketPath;
    return {};
}

void OpenVfsSocketServer::close()
{
    if (!_server) {
        return;
    }

    // Anything still waiting will never get an answer from us, and openVFS
    // times out on its side, so just drop the bookkeeping.
    if (!_waiters.isEmpty()) {
        qCInfo(lcOpenVfsSocket) << "Shutting down with" << _waiters.size() << "hydrations outstanding";
        _waiters.clear();
    }

    const auto sockets = _connections.keys();
    _connections.clear();
    for (const auto socket : sockets) {
        socket->disconnectFromServer();
        socket->deleteLater();
    }

    _server->close();
    delete _server;
    _server = nullptr;

    if (!_socketPath.isEmpty()) {
        QLocalServer::removeServer(_socketPath);
        _socketPath.clear();
    }
}

bool OpenVfsSocketServer::isListening() const
{
    return _server && _server->isListening();
}

QString OpenVfsSocketServer::socketPath() const
{
    return _socketPath;
}

int OpenVfsSocketServer::pendingHydrationCount() const
{
    return static_cast<int>(_waiters.size());
}

int OpenVfsSocketServer::waiterCount(const QByteArray &fileId) const
{
    return static_cast<int>(_waiters.value(fileId).size());
}

void OpenVfsSocketServer::onNewConnection()
{
    while (auto *socket = _server->nextPendingConnection()) {
        _connections.insert(socket, Connection{});

        connect(socket, &QLocalSocket::readyRead, this, [this, socket] { onReadyRead(socket); });
        connect(socket, &QLocalSocket::disconnected, this, [this, socket] { onDisconnected(socket); });

        qCInfo(lcOpenVfsSocket) << "Virtual files backend connected";

        // Whatever arrived before the signal was wired up is already buffered.
        if (socket->bytesAvailable() > 0) {
            onReadyRead(socket);
        }
    }
}

void OpenVfsSocketServer::onReadyRead(QLocalSocket *socket)
{
    const auto connection = _connections.find(socket);
    if (connection == _connections.end()) {
        return;
    }

    const auto messages = connection->reassembler.feed(socket->readAll());
    if (connection->reassembler.overflowed()) {
        qCWarning(lcOpenVfsSocket) << "Dropping the connection: the backend sent an unterminated message";
        socket->disconnectFromServer();
        return;
    }

    for (const auto &line : messages) {
        if (const auto message = parseMessage(line)) {
            handleMessage(socket, *message);
        }
    }
}

void OpenVfsSocketServer::onDisconnected(QLocalSocket *socket)
{
    _connections.remove(socket);

    // Drop what this connection was waiting on; there is nobody to answer.
    for (auto it = _waiters.begin(); it != _waiters.end();) {
        it->removeIf([socket](const Waiter &waiter) { return waiter.socket == socket; });
        if (it->isEmpty()) {
            it = _waiters.erase(it);
        } else {
            ++it;
        }
    }

    socket->deleteLater();
    qCInfo(lcOpenVfsSocket) << "Virtual files backend disconnected";

    if (_connections.isEmpty()) {
        Q_EMIT disconnected();
    }
}

void OpenVfsSocketServer::handleMessage(QLocalSocket *socket, const Message &message)
{
    if (message.type == VersionMessage) {
        const auto reply = versionReply(_clientVersion, ApiVersion, QCoreApplication::applicationPid());
        writeTo(socket, reply);
        qCInfo(lcOpenVfsSocket) << "Answered the version handshake with" << reply.trimmed();
        Q_EMIT connected();
        return;
    }

    if (message.type == HydrateFileMessage) {
        handleHydrateFile(socket, message);
        return;
    }

    qCWarning(lcOpenVfsSocket) << "Ignoring unknown message type" << message.type;
}

void OpenVfsSocketServer::handleHydrateFile(QLocalSocket *socket, const Message &message)
{
    const auto path = message.arguments.value(QStringLiteral("file")).toString();
    const auto fileId = message.arguments.value(QStringLiteral("fileId")).toString().toUtf8();
    const auto requester = message.arguments.value(QStringLiteral("requester")).toString();

    // openVFS only applies a result whose id parses as a number above zero, so
    // a request without a usable id can never be answered. Say so rather than
    // starting a download whose outcome goes nowhere.
    auto idIsUsable = false;
    const auto numericId = message.id.toLongLong(&idIsUsable);
    if (!idIsUsable || numericId <= 0) {
        qCWarning(lcOpenVfsSocket) << "Hydration request with an unusable id" << message.id << "for" << path;
        return;
    }

    if (fileId.isEmpty()) {
        qCWarning(lcOpenVfsSocket) << "Hydration request without a fileId for" << path;
        writeTo(socket, hydrateFileError(message.id, tr("The request did not identify a file")));
        return;
    }

    auto &waiters = _waiters[fileId];
    const auto alreadyRunning = !waiters.isEmpty();
    waiters.append(Waiter{socket, message.id});

    if (alreadyRunning) {
        // A file manager stats and opens in quick succession, and several
        // processes can open the same file at once. One download serves them
        // all - but every one of them gets its own reply, or the ones we did
        // not answer sit in uninterruptible I/O until openVFS times them out.
        qCInfo(lcOpenVfsSocket) << "Hydration of" << path << "already running for"
                                << waiters.size() - 1 << "other request(s), requested by" << requester;
        return;
    }

    qCInfo(lcOpenVfsSocket) << "Hydration requested for" << path << "by" << requester;
    Q_EMIT hydrationRequested(fileId, path, requester);
}

void OpenVfsSocketServer::replyToWaiters(const QByteArray &fileId, const std::function<QByteArray(const QString &)> &makeReply)
{
    const auto waiters = _waiters.take(fileId);
    if (waiters.isEmpty()) {
        qCWarning(lcOpenVfsSocket) << "Hydration result for" << fileId << "which nothing was waiting on";
        return;
    }

    for (const auto &waiter : waiters) {
        if (!waiter.socket) {
            // The caller went away while the download was running.
            continue;
        }
        writeTo(waiter.socket, makeReply(waiter.id));
    }
}

void OpenVfsSocketServer::hydrationSucceeded(const QByteArray &fileId)
{
    qCInfo(lcOpenVfsSocket) << "Hydration of" << fileId << "succeeded for" << waiterCount(fileId) << "request(s)";
    replyToWaiters(fileId, [](const QString &id) { return hydrateFileResult(id); });
}

void OpenVfsSocketServer::hydrationFailed(const QByteArray &fileId, const QString &error)
{
    qCWarning(lcOpenVfsSocket) << "Hydration of" << fileId << "failed:" << error;
    replyToWaiters(fileId, [&error](const QString &id) { return hydrateFileError(id, error); });
}

} // namespace OCC
