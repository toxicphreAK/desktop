/*
 * SPDX-FileCopyrightText: 2021 Nextcloud GmbH and Nextcloud contributors
 * SPDX-FileCopyrightText: 2025 OpenCloud GmbH and OpenCloud contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#pragma once

#include "common/vfs.h"
#include "common/plugin.h"
#include "common/result.h"
#include "discoveryphase.h"

#include <QElapsedTimer>
#include <QObject>
#include <QScopedPointer>
#include <QProcess>
#include <QPointer>

#include <filesystem>

namespace OCC {
class HydrationJob;
class OpenVfsSocketServer;

class OpenVFS : public Vfs
{
    Q_OBJECT

public:
    explicit OpenVFS(QObject *parent = nullptr);
    ~OpenVFS() override;

    [[nodiscard]] Mode mode() const override;

    void stop() override;
    void unregisterFolder() override;

    [[nodiscard]] bool socketApiPinStateActionsShown() const override;

    /** A dehydrated file keeps its name, and openVFS reports the real size from
     *  the stored attributes, so stat() through the mount matches the server.
     */
    [[nodiscard]] bool keepsPlaceholderNameAndSize() const override { return true; }

    // The others stay at their conservative defaults:
    //  - virtual directories: openVFS is a passthrough over a real directory
    //    and cannot serve a listing on demand.
    //  - bulk placeholder creation: createPlaceholders() here is a loop, so the
    //    bulk download path would buy nothing.
    //  - move to trash: a dehydrated file in the trash is an empty file with no
    //    backend behind it, which looks restorable and is not.

    Result<ConvertToPlaceholderResult, QString> updateMetadata(const SyncFileItem &syncItem, const QString &filePath, const QString &replacesFile) override;
    // [[nodiscard]] bool isPlaceHolderInSync(const QString &filePath) const override { Q_UNUSED(filePath) return true; }

    Result<void, QString> createPlaceholder(const SyncFileItem &item) override;

    bool needsMetadataUpdate(const SyncFileItem &item) override;
    bool isDehydratedPlaceholder(const QString &filePath) override;
    [[nodiscard]] bool statTypeVirtualFile(csync_file_stat_t *stat, void *stat_data) override;
    // LocalInfo statTypeVirtualFile(const std::filesystem::directory_entry &path, ItemType type) override;

    bool setPinState(const QString &folderPath, PinState state) override;
    Optional<PinState> pinState(const QString &folderPath) override;
    [[nodiscard]] AvailabilityResult availability(const QString &folderPath, const AvailabilityRecursivity recursiveCheck) override;

    HydrationJob *hydrateFile(const QByteArray &fileId, const QString &targetPath);

    [[nodiscard]] QString fileSuffix() const override;

    [[nodiscard]] bool isHydrating() const override;

    [[nodiscard]] Result<Vfs::ConvertToPlaceholderResult, QString> updatePlaceholderMarkInSync(const QString &filePath, const SyncFileItem &item) override;

    [[nodiscard]] bool isPlaceHolderInSync(const QString &filePath) const override;

    [[nodiscard]] Result<void, QString> createPlaceholders(const QList<SyncFileItemPtr> &items) override;

    [[nodiscard]] Result<void, QString> dehydratePlaceholder(const SyncFileItem &item) override;

    [[nodiscard]] Result<Vfs::ConvertToPlaceholderResult, QString> convertToPlaceholder(
        const QString &filename, const OCC::SyncFileItem &item, const QString &replacesFile, UpdateMetadataTypes updateType) override;

Q_SIGNALS:
    void finished(OCC::Result<void, QString>);

public Q_SLOTS:
    void fileStatusChanged(const QString &systemFileName, OCC::SyncFileStatus fileStatus) override;

    void slotHydrateJobFinished();

protected:
    void startImpl(const VfsSetupParams &params) override;

private:
    /// Where openVFS should call back; derived from the folder, not configured.
    [[nodiscard]] QString socketPathFor(const VfsSetupParams &params) const;

    void onHydrationRequested(const QByteArray &fileId, const QString &path, const QString &requester);

    QMap<QByteArray, HydrationJob *> _hydrationJobs;
    QPointer<QProcess> _openVfsProcess;
    OpenVfsSocketServer *_socketServer = nullptr;
};

class OpenVfsPluginFactory : public QObject, public DefaultPluginFactory<OpenVFS>
{
    Q_OBJECT
    Q_PLUGIN_METADATA(IID "org.owncloud.PluginFactory" FILE "vfspluginmetadata.json")
    Q_INTERFACES(OCC::PluginFactory)

public:
    [[nodiscard]] bool checkAvailability() const override;
    Result<void, QString> prepare(const QString &path, const QString &accountId) const override;

private:
    mutable QElapsedTimer _cacheTimer;
    mutable QStringList _fuseMountCache;
};

} // namespace OCC
