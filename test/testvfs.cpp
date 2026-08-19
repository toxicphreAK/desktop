/*
 * SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: CC0-1.0
 *
 * This software is in the public domain, furnished "as is", without technical
 * support, and with no warranty, express or implied, as to its usefulness for
 * any purpose.
 */

#include <QtTest>
#include <QSet>

#include "common/plugin.h"
#include "common/vfs.h"

using namespace OCC;
using namespace Qt::StringLiterals;

class TestVfs : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    /** Every mode must survive a trip through the config file.
     *
     * modeToString() is used by FolderDefinition::save() and modeFromString()
     * by FolderDefinition::load(). A mode that serialises but does not parse
     * makes the folder silently fall back to Off on the next start, with only
     * a log line to show for it - which is exactly what happened to "xattr".
     */
    void testModeStringRoundTrip()
    {
        const auto metaEnum = QMetaEnum::fromType<Vfs::Mode>();
        QVERIFY(metaEnum.isValid());
        QVERIFY(metaEnum.keyCount() > 0);

        for (auto i = 0; i < metaEnum.keyCount(); ++i) {
            const auto mode = static_cast<Vfs::Mode>(metaEnum.value(i));
            const auto name = QByteArray{metaEnum.key(i)};

            const auto asString = Vfs::modeToString(mode);
            QVERIFY2(!asString.isEmpty(), name.constData());

            const auto parsed = Vfs::modeFromString(asString);
            QVERIFY2(parsed, qPrintable(u"%1 serialises to '%2' but does not parse back"_s
                                            .arg(QString::fromUtf8(name), asString)));
            QCOMPARE(*parsed, mode);
        }
    }

    /// Two modes sharing a string would round-trip to the wrong one.
    void testModeStringsAreDistinct()
    {
        const auto metaEnum = QMetaEnum::fromType<Vfs::Mode>();
        QSet<QString> seen;

        for (auto i = 0; i < metaEnum.keyCount(); ++i) {
            const auto asString = Vfs::modeToString(static_cast<Vfs::Mode>(metaEnum.value(i)));
            QVERIFY2(!seen.contains(asString),
                qPrintable(u"'%1' is produced by more than one Vfs::Mode"_s.arg(asString)));
            seen.insert(asString);
        }
    }

    /** These strings are written to nextcloud.cfg, so they are a stored format.
     *
     * Changing one silently resets every existing folder that uses it. If this
     * test fails, the fix is almost certainly to restore the string, not to
     * update the test.
     */
    void testModeStringsAreStable()
    {
        QCOMPARE(Vfs::modeToString(Vfs::Off), u"off"_s);
        QCOMPARE(Vfs::modeToString(Vfs::WithSuffix), u"suffix"_s);
        QCOMPARE(Vfs::modeToString(Vfs::WindowsCfApi), u"wincfapi"_s);
        QCOMPARE(Vfs::modeToString(Vfs::XAttr), u"xattr"_s);

        // Optional has no operator==, so each one has to be checked then unwrapped.
        const auto parses = [](const QString &str, Vfs::Mode expected) {
            const auto mode = Vfs::modeFromString(str);
            QVERIFY2(mode, qPrintable(u"'%1' no longer parses"_s.arg(str)));
            QCOMPARE(*mode, expected);
        };

        parses(u"off"_s, Vfs::Off);
        parses(u"suffix"_s, Vfs::WithSuffix);
        parses(u"wincfapi"_s, Vfs::WindowsCfApi);
        parses(u"xattr"_s, Vfs::XAttr);
    }

    void testModeFromStringRejectsUnknown_data()
    {
        QTest::addColumn<QString>("input");
        QTest::newRow("empty") << QString{};
        QTest::newRow("nonsense") << u"definitely-not-a-mode"_s;
        QTest::newRow("wrong case") << u"Off"_s;
        QTest::newRow("enumerator name, not the config string") << u"WithSuffix"_s;
    }

    void testModeFromStringRejectsUnknown()
    {
        QFETCH(QString, input);
        QVERIFY(!Vfs::modeFromString(input));
    }

    /** What each backend claims it can do.
     *
     * The sync engine branches on these, and the branches are ones where being
     * wrong loses data or loops rather than merely misbehaving. Pinning them
     * here means a later edit to a default has to be deliberate.
     */
    void testBackendCapabilities()
    {
        const auto suffix = createVfsFromPlugin(Vfs::WithSuffix);
        QVERIFY2(suffix, "the suffix backend is always built");

        // A suffix placeholder is a separate, differently named, tiny file.
        QVERIFY(!suffix->keepsPlaceholderNameAndSize());
        QVERIFY(!suffix->supportsVirtualDirectories());
        QVERIFY(!suffix->supportsBulkPlaceholderCreation());
        QVERIFY(!suffix->supportsMoveToTrash());

        const auto off = createVfsFromPlugin(Vfs::Off);
        QVERIFY(off);
        QVERIFY(!off->keepsPlaceholderNameAndSize());
        QVERIFY(!off->supportsVirtualDirectories());
        QVERIFY(!off->supportsBulkPlaceholderCreation());
        QVERIFY(!off->supportsMoveToTrash());
    }

    /** The openVFS plugin must be loadable by the client, not merely built.
     *
     * isVfsPluginAvailable() is what the client itself calls: it checks the
     * plugin's IID, that its declared type is "vfs", that its version matches
     * this build exactly, and then dlopens it to prove its dependencies
     * resolve. A plugin that compiles but fails any of those is invisible at
     * runtime and says nothing about why.
     *
     * Deliberately not createVfsFromPlugin(): that also runs
     * PluginFactory::checkAvailability(), which needs /dev/fuse, fusermount3
     * and the openvfs binary. Those are properties of the machine, not of the
     * build, and a test that fails on a host without FUSE is a nuisance rather
     * than a signal.
     */
    void testOpenVfsPluginIsLoadable()
    {
#ifdef Q_OS_WIN
        QSKIP("The openVFS backend is not built on Windows");
#else
        if (QFileInfo::exists(QCoreApplication::applicationDirPath() + u"/"_s
                + pluginFileName(u"vfs"_s, u"openvfs"_s) + u".so"_s)) {
            QVERIFY2(isVfsPluginAvailable(Vfs::OpenVFS),
                "the openVFS plugin is present but the client will not load it - check its metadata version");
        } else {
            QSKIP("built without the openVFS plugin");
        }
#endif
    }
};

QTEST_GUILESS_MAIN(TestVfs)
#include "testvfs.moc"
