/*
 * SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: CC0-1.0
 *
 * This software is in the public domain, furnished "as is", without technical
 * support, and with no warranty, express or implied, as to its usefulness for
 * any purpose.
 */

#include <QtTest>
#include <QLocalSocket>
#include <QTemporaryDir>

#include "vfs/openvfs/openvfsprotocol.h"
#include "vfs/openvfs/openvfssocketserver.h"

using namespace OCC;
using namespace OCC::OpenVfsProtocol;
using namespace Qt::StringLiterals;

namespace {

/// One hydration request exactly as openVFS frames it.
QByteArray hydrateRequest(int id, const QString &path, const QString &fileId, const QString &requester = u"cat"_s)
{
    return u"V2/HYDRATE_FILE:{\"id\":\"%1\",\"arguments\":{\"file\":\"%2\",\"fileId\":\"%3\",\"requester\":\"%4\"}}\n"_s
        .arg(QString::number(id), path, fileId, requester)
        .toUtf8();
}

/// The reply body openVFS would see, or a null object if it never arrived.
QJsonObject replyArguments(const QByteArray &reply, const QByteArray &expectedId)
{
    const auto message = parseMessage(reply.trimmed());
    if (!message || message->type != QByteArray{HydrateFileResultMessage} || message->id.toUtf8() != expectedId) {
        return {};
    }
    return message->arguments;
}

}

class TestOpenVfsSocket : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir _dir;

    /** A socket path of this test's own.
     *
     * Sharing one path across tests lets a previous server's teardown race the
     * next one's listen(), which shows up as an inexplicable failure in the
     * full run and a pass when the test is run alone.
     */
    [[nodiscard]] QString socketPath() const
    {
        return _dir.path() + u"/%1.sock"_s.arg(QString::fromLatin1(QTest::currentTestFunction()));
    }

    /** Connect a client and wait until the server has accepted it.
     *
     * QLocalSocket::waitForConnected() and waitForReadyRead() block on the
     * socket without running an event loop, so QLocalServer never gets to
     * accept and nothing here would ever happen. Every wait below spins the
     * loop instead.
     */
    static std::unique_ptr<QLocalSocket> connectClient(const OpenVfsSocketServer &server)
    {
        auto client = std::make_unique<QLocalSocket>();
        client->connectToServer(server.socketPath());

        QElapsedTimer timer;
        timer.start();
        while (client->state() != QLocalSocket::ConnectedState && timer.elapsed() < 5000) {
            QTest::qWait(10);
        }
        return client;
    }

    static void send(QLocalSocket *client, const QByteArray &data)
    {
        client->write(data);
        client->flush();
        QTest::qWait(10);
    }

    /// Read until a full line is available, or time out.
    static QByteArray readLine(QLocalSocket *client)
    {
        QByteArray data;
        QElapsedTimer timer;
        timer.start();
        while (!data.contains('\n') && timer.elapsed() < 5000) {
            QTest::qWait(10);
            data += client->readAll();
        }
        return data;
    }

private Q_SLOTS:

    // ---- the codec -------------------------------------------------------

    /** A stream carries no message boundaries.
     *
     * This is the failure that made openVFS's own reader desynchronise: a fixed
     * buffer, parsed directly. Ours has to survive the same three cases.
     */
    void testReassemblerSplitsAndJoins()
    {
        MessageReassembler reassembler;

        QVERIFY(reassembler.feed("VERSION:{\"id\":\"0\"").isEmpty());
        QCOMPARE(reassembler.feed(",\"arguments\":{}}\n").size(), 1);

        // Two messages arriving in one read must both come out.
        QCOMPARE(reassembler.feed("A:{}\nB:{}\n").size(), 2);

        // ... and a trailing fragment stays buffered rather than being parsed.
        const auto mixed = reassembler.feed("C:{}\nD:{");
        QCOMPARE(mixed.size(), 1);
        QCOMPARE(mixed.first(), QByteArray{"C:{}"});
        QCOMPARE(reassembler.feed("}\n").size(), 1);
    }

    /// A peer that never sends a newline must not grow the buffer forever.
    void testReassemblerBoundsTheBuffer()
    {
        MessageReassembler reassembler;
        QVERIFY(reassembler.feed(QByteArray(MessageReassembler::MaxBufferSize + 1, 'x')).isEmpty());
        QVERIFY(reassembler.overflowed());
    }

    void testParseMessageRejectsGarbage_data()
    {
        QTest::addColumn<QByteArray>("line");
        QTest::newRow("empty") << QByteArray{};
        QTest::newRow("no separator") << QByteArray{"VERSION"};
        QTest::newRow("no type") << QByteArray{":{}"};
        QTest::newRow("body is not json") << QByteArray{"VERSION:not json"};
        QTest::newRow("body is an array") << QByteArray{"VERSION:[]"};
    }

    void testParseMessageRejectsGarbage()
    {
        QFETCH(QByteArray, line);
        QVERIFY(!parseMessage(line));
    }

    /** openVFS splits our version reply on ':' and requires exactly three
     *  fields, taking the third as our pid - which it uses to let our own reads
     *  through without asking us to hydrate them.
     */
    void testVersionReplyHasExactlyThreeFields()
    {
        const auto reply = versionReply(u"34.0.1"_s, ApiVersion, 4242);
        QVERIFY(reply.endsWith('\n'));

        const auto line = QString::fromUtf8(reply.trimmed());
        QVERIFY(line.startsWith(u"VERSION:"_s));

        const auto fields = line.mid(QStringLiteral("VERSION:").size()).split(u':');
        QCOMPARE(fields.size(), 3);
        QCOMPARE(fields.at(2), u"4242"_s);
    }

    /// A colon in the version would add a field and break that split.
    void testVersionReplySurvivesAColonInTheVersion()
    {
        const auto reply = versionReply(u"34.0:beta"_s, ApiVersion, 7);
        const auto fields = QString::fromUtf8(reply.trimmed()).mid(QStringLiteral("VERSION:").size()).split(u':');
        QCOMPARE(fields.size(), 3);
        QCOMPARE(fields.at(2), u"7"_s);
    }

    /** openVFS reads arguments.status only when there is no "error" key, and
     *  drops the reply entirely if neither is present.
     */
    void testResultCarriesExactlyOneOutcome()
    {
        const auto ok = replyArguments(hydrateFileResult(u"17"_s), "17");
        QCOMPARE(ok.value(u"status"_s).toString(), u"OK"_s);
        QVERIFY(!ok.contains(u"error"_s));

        const auto failed = replyArguments(hydrateFileError(u"17"_s, u"no network"_s), "17");
        QCOMPARE(failed.value(u"error"_s).toString(), u"no network"_s);
        QVERIFY(!failed.contains(u"status"_s));
    }

    /// An empty error would leave openVFS logging nothing useful.
    void testErrorIsNeverEmpty()
    {
        QVERIFY(!replyArguments(hydrateFileError(u"1"_s, {}), "1").value(u"error"_s).toString().isEmpty());
    }

    /** The id is a JSON string on the wire even though it holds a number.
     *  openVFS reads it with get<string>() and drops the reply on a mismatch.
     */
    void testIdIsEncodedAsAString()
    {
        const auto reply = hydrateFileResult(u"42"_s);
        QVERIFY2(reply.contains("\"id\":\"42\""), reply.constData());
    }

    /// A server message with a newline in it would otherwise split the reply.
    void testErrorWithNewlinesStaysOneMessage()
    {
        const auto reply = hydrateFileError(u"3"_s, u"line one\nline two"_s);
        QCOMPARE(reply.count('\n'), 1);
        QVERIFY(reply.endsWith('\n'));
        QCOMPARE(replyArguments(reply, "3").value(u"error"_s).toString(), u"line one\nline two"_s);
    }

    // ---- the server ------------------------------------------------------

    void testListenAndClose()
    {
        OpenVfsSocketServer server;
        QVERIFY(server.listen(socketPath()));
        QVERIFY(server.isListening());
        QVERIFY(QFileInfo::exists(socketPath()));

        server.close();
        QVERIFY(!server.isListening());
    }

    /// A socket file left by a crashed run must not block the next start.
    void testStaleSocketFileIsReplaced()
    {
        {
            OpenVfsSocketServer first;
            QVERIFY(first.listen(socketPath()));
        } // destroyed without a clean shutdown of the peer

        QFile stale(socketPath());
        QVERIFY(stale.open(QIODevice::WriteOnly));
        stale.close();

        OpenVfsSocketServer second;
        QVERIFY2(second.listen(socketPath()), "a leftover socket file must not be fatal");
    }

    void testListenRejectsAnEmptyPath()
    {
        OpenVfsSocketServer server;
        const auto result = server.listen({});
        QVERIFY(!result);
        QVERIFY(!result.error().isEmpty());
    }

    void testVersionHandshake()
    {
        OpenVfsSocketServer server;
        server.setClientVersion(u"34.0.1"_s);
        QVERIFY(server.listen(socketPath()));

        auto client = connectClient(server);
        send(client.get(), "VERSION:{\"id\":\"0\",\"arguments\":{}}\n");

        const auto reply = QString::fromUtf8(readLine(client.get()).trimmed());
        QCOMPARE(reply, u"VERSION:34.0.1:2:%1"_s.arg(QCoreApplication::applicationPid()));
    }

    void testHydrationRequestIsAnnouncedAndAnswered()
    {
        OpenVfsSocketServer server;
        QVERIFY(server.listen(socketPath()));
        QSignalSpy requested(&server, &OpenVfsSocketServer::hydrationRequested);

        auto client = connectClient(server);
        send(client.get(), hydrateRequest(1, u"/sync/holiday.jpg"_s, u"abc123"_s, u"nautilus"_s));
        QTRY_COMPARE(requested.size(), 1);

        QCOMPARE(requested.size(), 1);
        QCOMPARE(requested.first().at(0).toByteArray(), QByteArray{"abc123"});
        QCOMPARE(requested.first().at(1).toString(), u"/sync/holiday.jpg"_s);
        QCOMPARE(requested.first().at(2).toString(), u"nautilus"_s);

        server.hydrationSucceeded("abc123");
        QCOMPARE(replyArguments(readLine(client.get()), "1").value(u"status"_s).toString(), u"OK"_s);
        QCOMPARE(server.pendingHydrationCount(), 0);
    }

    /** Two processes opening the same file must both be answered.
     *
     * One download serves both, so only one request is announced - but a waiter
     * that never gets a reply sits in uninterruptible I/O until openVFS times
     * it out, which is exactly the hang this has to prevent.
     */
    void testConcurrentOpensOfOneFileBothGetAReply()
    {
        OpenVfsSocketServer server;
        QVERIFY(server.listen(socketPath()));
        QSignalSpy requested(&server, &OpenVfsSocketServer::hydrationRequested);

        auto first = connectClient(server);
        auto second = connectClient(server);

        send(first.get(), hydrateRequest(11, u"/sync/big.iso"_s, u"same-id"_s, u"cat"_s));
        QTRY_COMPARE(requested.size(), 1);

        send(second.get(), hydrateRequest(12, u"/sync/big.iso"_s, u"same-id"_s, u"grep"_s));
        QTRY_COMPARE(server.waiterCount("same-id"), 2);

        QCOMPARE(requested.size(), 1);

        server.hydrationSucceeded("same-id");
        QCOMPARE(replyArguments(readLine(first.get()), "11").value(u"status"_s).toString(), u"OK"_s);
        QCOMPARE(replyArguments(readLine(second.get()), "12").value(u"status"_s).toString(), u"OK"_s);
    }

    /** Hydrating with no network must fail promptly and legibly.
     *
     * This is the scenario behind the standing "FUSE cannot cope with network
     * errors" objection, so the failure has to reach the caller as an error
     * rather than as silence.
     */
    void testFailureReachesEveryWaiter()
    {
        OpenVfsSocketServer server;
        QVERIFY(server.listen(socketPath()));
        QSignalSpy requested(&server, &OpenVfsSocketServer::hydrationRequested);

        auto first = connectClient(server);
        auto second = connectClient(server);
        send(first.get(), hydrateRequest(21, u"/sync/a.bin"_s, u"offline"_s));
        QTRY_COMPARE(requested.size(), 1);
        send(second.get(), hydrateRequest(22, u"/sync/a.bin"_s, u"offline"_s));
        QTRY_COMPARE(server.waiterCount("offline"), 2);

        server.hydrationFailed("offline", u"Host nextcloud.example.com not found"_s);

        for (const auto &[client, id] : {std::pair{first.get(), QByteArray{"21"}}, std::pair{second.get(), QByteArray{"22"}}}) {
            const auto arguments = replyArguments(readLine(client), id);
            QCOMPARE(arguments.value(u"error"_s).toString(), u"Host nextcloud.example.com not found"_s);
            QVERIFY(!arguments.contains(u"status"_s));
        }
    }

    /// Requests batched into a single write must all be seen.
    void testBatchedRequestsAreAllDispatched()
    {
        OpenVfsSocketServer server;
        QVERIFY(server.listen(socketPath()));
        QSignalSpy requested(&server, &OpenVfsSocketServer::hydrationRequested);

        auto client = connectClient(server);
        send(client.get(), hydrateRequest(31, u"/sync/a"_s, u"id-a"_s) + hydrateRequest(32, u"/sync/b"_s, u"id-b"_s));

        QTRY_COMPARE(requested.size(), 2);
        QCOMPARE(server.pendingHydrationCount(), 2);
    }

    /// A request openVFS could never act on should not start a download.
    void testRequestWithUnusableIdIsIgnored_data()
    {
        QTest::addColumn<QByteArray>("request");
        QTest::newRow("zero") << hydrateRequest(0, u"/sync/a"_s, u"id"_s);
        QTest::newRow("negative") << hydrateRequest(-1, u"/sync/a"_s, u"id"_s);
        QTest::newRow("not a number")
            << QByteArray{"V2/HYDRATE_FILE:{\"id\":\"x\",\"arguments\":{\"file\":\"/a\",\"fileId\":\"id\"}}\n"};
    }

    void testRequestWithUnusableIdIsIgnored()
    {
        QFETCH(QByteArray, request);

        OpenVfsSocketServer server;
        QVERIFY(server.listen(socketPath()));
        QSignalSpy requested(&server, &OpenVfsSocketServer::hydrationRequested);

        auto client = connectClient(server);
        send(client.get(), request);

        QTest::qWait(300);
        QCOMPARE(requested.size(), 0);
        QCOMPARE(server.pendingHydrationCount(), 0);
    }

    /// A caller that goes away mid-download must not take the server with it.
    void testDisconnectDuringHydrationDropsTheWaiter()
    {
        OpenVfsSocketServer server;
        QVERIFY(server.listen(socketPath()));
        QSignalSpy requested(&server, &OpenVfsSocketServer::hydrationRequested);

        auto client = connectClient(server);
        send(client.get(), hydrateRequest(41, u"/sync/gone.bin"_s, u"gone"_s));
        QTRY_COMPARE(requested.size(), 1);

        client->disconnectFromServer();
        QTRY_COMPARE(server.pendingHydrationCount(), 0);

        // Reporting a result nobody is waiting for is survivable, not fatal.
        server.hydrationSucceeded("gone");
    }
};

QTEST_GUILESS_MAIN(TestOpenVfsSocket)
#include "testopenvfssocket.moc"
