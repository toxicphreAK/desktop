/*
 * SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: CC0-1.0
 *
 * This software is in the public domain, furnished "as is", without technical
 * support, and with no warranty, express or implied, as to its usefulness for
 * any purpose.
 */

#include <QtTest>
#include <QTemporaryDir>

#include "pinstateconversion.h"
#include "xattr.h"

#include <openvfs/openvfs.h>

using namespace OCC;
using namespace Qt::StringLiterals;

namespace {
/// Every enumerator of PinState, so a new one shows up as a compile error here.
constexpr std::array allPinStates{
    PinState::AlwaysLocal,
    PinState::Inherited,
    PinState::OnlineOnly,
    PinState::Excluded,
    PinState::Unspecified,
};

constexpr std::array allOpenVfsPinStates{
    ::OpenVFS::Constants::PinStates::AlwaysLocal,
    ::OpenVFS::Constants::PinStates::Inherited,
    ::OpenVFS::Constants::PinStates::OnlineOnly,
    ::OpenVFS::Constants::PinStates::Excluded,
    ::OpenVFS::Constants::PinStates::Unspecified,
};
}

class TestOpenVfsPlaceholder : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir _dir;

private Q_SLOTS:

    // ---- pin state mapping ----------------------------------------------

    /** Both directions, over every enumerator.
     *
     * openVFS shipped exactly this bug on its own side - `name(PinStates)`
     * returned the strings belonging to a different enum, so a hydrated file
     * reported itself as dehydrated. A mapping between two enumerations is the
     * kind of thing that gets one case wrong and stays wrong.
     */
    void testPinStateRoundTripFromNextcloud()
    {
        for (const auto state : allPinStates) {
            QCOMPARE(OpenVfsPinState::toPinState(OpenVfsPinState::fromPinState(state)), state);
        }
    }

    void testPinStateRoundTripFromOpenVfs()
    {
        for (const auto state : allOpenVfsPinStates) {
            QCOMPARE(OpenVfsPinState::fromPinState(OpenVfsPinState::toPinState(state)), state);
        }
    }

    /// A mapping that collapses two states onto one would still round-trip one way.
    void testPinStateMappingIsInjective()
    {
        QSet<int> seen;
        for (const auto state : allPinStates) {
            const auto mapped = static_cast<int>(OpenVfsPinState::fromPinState(state));
            QVERIFY2(!seen.contains(mapped), "two PinStates map onto the same openVFS state");
            seen.insert(mapped);
        }
        QCOMPARE(seen.size(), static_cast<qsizetype>(allPinStates.size()));
    }

    /** The states that drive behaviour, spelled out.
     *
     * The round-trip tests above pass just as happily if the whole mapping is
     * rotated by one. These pin the two that decide whether a file is kept
     * local or pushed online-only.
     */
    void testPinStateMappingIsNotMerelyConsistent()
    {
        QCOMPARE(OpenVfsPinState::fromPinState(PinState::AlwaysLocal), ::OpenVFS::Constants::PinStates::AlwaysLocal);
        QCOMPARE(OpenVfsPinState::fromPinState(PinState::OnlineOnly), ::OpenVFS::Constants::PinStates::OnlineOnly);
        QCOMPARE(OpenVfsPinState::toPinState(::OpenVFS::Constants::PinStates::AlwaysLocal), PinState::AlwaysLocal);
        QCOMPARE(OpenVfsPinState::toPinState(::OpenVFS::Constants::PinStates::OnlineOnly), PinState::OnlineOnly);
    }

    // ---- placeholder attributes -----------------------------------------

    /** validate() is what setPlaceholderAttributes() asserts on.
     *
     * Getting these wrong aborts a debug build rather than misbehaving, so the
     * rules are worth stating in a test rather than rediscovering.
     */
    void testValidateRules()
    {
        const std::filesystem::path path = "/nonexistent/file";

        // Dehydrated: the file on disk is empty, the real size lives in the
        // attributes. realSize() reads the file, which is absent here, so this
        // only checks the branch that does not touch the disk.
        auto hydrated = ::OpenVFS::PlaceHolderAttributes::create(path, "etag", "id", 0);
        hydrated.state = ::OpenVFS::Constants::States::Hydrated;
        hydrated.size = 0;
        QVERIFY2(hydrated.validate(), "a hydrated entry with size 0 must validate");

        hydrated.size = 1234;
        QVERIFY2(!hydrated.validate(), "a hydrated entry must carry size 0 - this is the directory bug");

        auto hydrating = ::OpenVFS::PlaceHolderAttributes::create(path, "etag", "id", 4096);
        hydrating.state = ::OpenVFS::Constants::States::Hydrating;
        QVERIFY2(hydrating.validate(), "mid-hydration is always valid, whatever the size says");
    }

    /// The blob written to the xattr has to survive the trip back.
    void testAttributesSurviveEncoding()
    {
        const std::filesystem::path path = "/nonexistent/file";
        const auto original = ::OpenVFS::PlaceHolderAttributes::create(path, "\"abc123\"", "00042ocxyz", 987654321);

        const auto decoded = ::OpenVFS::PlaceHolderAttributes::fromData(path, original.toData());

        QVERIFY(decoded);
        QCOMPARE(decoded.etag, original.etag);
        QCOMPARE(decoded.fileId, original.fileId);
        QCOMPARE(decoded.size, original.size);
        QCOMPARE(decoded.state, original.state);
        QCOMPARE(decoded.pinState, original.pinState);
    }

    /** fromData() is not total: it throws on anything it cannot parse.
     *
     * It runs msgpack decoding and then at() on the result, and both throw. The
     * plugin therefore has to catch around every call - an unhandled exception
     * reaching Qt's event loop terminates the client, and the trigger would be
     * nothing more than a truncated or foreign value sitting under our xattr
     * name. Asserted here so that a later openVFS release which makes it total
     * is noticed rather than silently relied upon.
     */
    void testFromDataThrowsOnGarbage()
    {
        const std::filesystem::path path = "/nonexistent/file";

        auto threw = false;
        try {
            const auto decoded = ::OpenVFS::PlaceHolderAttributes::fromData(path, {0x00, 0x01, 0x02, 0x03});
            QVERIFY2(!decoded, "garbage decoded as a valid placeholder");
        } catch (const std::exception &) {
            threw = true;
        }
        QVERIFY2(threw, "fromData() no longer throws - the try/catch in the plugin can be revisited");

        // Empty input is handled without throwing, and must not look valid.
        QVERIFY(!::OpenVFS::PlaceHolderAttributes::fromData(path, {}));
    }

    // ---- the xattr layer -------------------------------------------------

    /** Written to a real file and read back.
     *
     * Skipped rather than failed where the filesystem has no user xattrs -
     * that is a property of the machine, and openVFS refuses such a folder up
     * front through PluginFactory::prepare().
     */
    void testXattrRoundTripOnDisk()
    {
        QVERIFY(_dir.isValid());
        const auto file = _dir.filePath(u"placeholder.bin"_s);
        {
            QFile f(file);
            QVERIFY(f.open(QIODevice::WriteOnly));
        }

        const auto path = std::filesystem::path(file.toStdString());
        if (!FileSystem::Xattr::supportsxattr(path)) {
            QSKIP("the filesystem behind QTemporaryDir has no user xattrs");
        }

        const auto attributes = ::OpenVFS::PlaceHolderAttributes::create(path, "\"etag\"", "fileid", 4096);
        const auto data = attributes.toData();
        const auto name = QString::fromUtf8(::OpenVFS::Constants::XAttributeNames::Data);

        const auto written = FileSystem::Xattr::setxattr(
            path, name, QByteArray{reinterpret_cast<const char *>(data.data()), static_cast<qsizetype>(data.size())});
        QVERIFY2(written, qPrintable(written ? QString{} : written.error()));

        const auto read = FileSystem::Xattr::getxattr(path, name);
        QVERIFY(read);

        const auto decoded = ::OpenVFS::PlaceHolderAttributes::fromData(
            path, std::vector<uint8_t>{read->cbegin(), read->cend()});
        QVERIFY(decoded);
        QCOMPARE(decoded.fileId, attributes.fileId);
        QCOMPARE(decoded.size, attributes.size);
        QCOMPARE(decoded.state, ::OpenVFS::Constants::States::DeHydrated);

        // A file with no attributes must not look like a placeholder.
        const auto plain = _dir.filePath(u"plain.txt"_s);
        {
            QFile f(plain);
            QVERIFY(f.open(QIODevice::WriteOnly));
        }
        QVERIFY(!FileSystem::Xattr::getxattr(std::filesystem::path(plain.toStdString()), name));
    }
};

QTEST_GUILESS_MAIN(TestOpenVfsPlaceholder)
#include "testopenvfsplaceholder.moc"
