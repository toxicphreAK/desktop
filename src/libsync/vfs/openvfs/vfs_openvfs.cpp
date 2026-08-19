/*
 * SPDX-FileCopyrightText: 2021 Nextcloud GmbH and Nextcloud contributors
 * SPDX-FileCopyrightText: 2025 OpenCloud GmbH and OpenCloud contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "vfs_openvfs.h"

#include "account.h"
#include "common/syncjournaldb.h"
#include "filesystem.h"
#include "libsync/theme.h"
#include "xattr.h"
#include "syncfileitem.h"
#include "hydrationjob.h"
#include "openvfssocketserver.h"
#include "pinstateconversion.h"
#include "path.h"

#include <openvfs/openvfs.h>

#include <QDir>
#include <QFile>
#include <QLoggingCategory>
#include <QString>
#include <QUuid>
#include <QCryptographicHash>
#include <QStandardPaths>

using namespace std::chrono_literals;
using namespace Qt::StringLiterals;

Q_LOGGING_CATEGORY(lcOpenVFS, "sync.vfs.openvfs", QtInfoMsg)


namespace {
OCC::FileSystem::Path openVFSExePath()
{
    auto openVFS = OCC::FileSystem::Path(std::filesystem::path(OPENVFS_EXE));
    auto binary = OCC::FileSystem::Path(qApp->applicationDirPath()) / openVFS.get().filename();
    if (binary.exists()) {
        return binary;
    }
    return openVFS;
}


QString xattrOwnerString(const QString &accountId)
{
    // Account::id() rather than a fresh uuid: it is already persisted per
    // account and stable across restarts, and this claim never leaves the
    // machine, so per-installation uniqueness is all it needs.
    return u"%1:%2"_s.arg(OCC::Theme::instance()->appName(), accountId);
}

/** The sync root as a Path.
 *
 * VfsSetupParams::root() hands back a std::filesystem::path; Path converts
 * implicitly, and only Path has the operator/ this file is written against.
 */
OCC::FileSystem::Path rootOf(const OCC::VfsSetupParams &params)
{
    return params.root();
}

OCC::FileSystem::Path openVFSConfigFilePath()
{
    auto systemPath = OCC::FileSystem::Path(QStandardPaths::locate(QStandardPaths::ConfigLocation, u"openvfs/config.json"_s));
    if (!systemPath.get().empty()) {
        return systemPath;
    }
    // if (OCC::Utility::runningInAppImage()) {
    //     auto appimagePath = OCC::FileSystem::Path(qApp->applicationDirPath()) / "../etc/xdg/openvfs/config.json";
    //     if (appimagePath.exists()) {
    //         return appimagePath;
    //     }
    // }
    return {};
}

OpenVFS::PlaceHolderAttributes placeHolderAttributes(const std::filesystem::path &path)
{
    const auto data = OCC::FileSystem::Xattr::getxattr(path, QString::fromUtf8(OpenVFS::Constants::XAttributeNames::Data));
    if (!data) {
        qCWarning(lcOpenVFS) << u"No OpenVFS xattr found for" << path.native();
    }

    try {
        return OpenVFS::PlaceHolderAttributes::fromData(path, data ? std::vector<uint8_t>{data->cbegin(), data->cend()} : std::vector<uint8_t>{});
    } catch (const std::exception &e) {
        // fromData() parses msgpack and indexes the result with at(), both of
        // which throw. A truncated or foreign value under our xattr name would
        // otherwise escape into the event loop and terminate the client, so a
        // damaged attribute has to read as "not a placeholder" instead.
        qCWarning(lcOpenVFS) << u"Ignoring damaged OpenVFS attributes on" << path.native() << e.what();
        return OpenVFS::PlaceHolderAttributes{path};
    }
}

OpenVFS::PlaceHolderAttributes placeHolderAttributes(const QString &path)
{
    return placeHolderAttributes(OCC::FileSystem::toFilesystemPath(path));
}

OCC::Result<void, QString> setPlaceholderAttributes(const OpenVFS::PlaceHolderAttributes &attributes)
{
    Q_ASSERT(attributes.validate());
    const auto data = attributes.toData();
    return OCC::FileSystem::Xattr::setxattr(attributes.absolutePath, QString::fromUtf8(OpenVFS::Constants::XAttributeNames::Data),
        {reinterpret_cast<const char *>(data.data()), static_cast<qsizetype>(data.size())});
}

OCC::Result<void, QString> setPlaceholderAttributes(const OpenVFS::PlaceHolderAttributes &attributes, time_t modtime)
{
    if (const auto result = setPlaceholderAttributes(attributes); !result) {
        return result;
    }
    OCC::FileSystem::setModTime(OCC::FileSystem::Path(attributes.absolutePath).toString(), modtime);
    return {};
}


#ifdef Q_OS_LINUX

// Helper function to parse paths that the kernel inserts escape sequences
// for.
// https://github.com/qt/qtbase/blob/f47d9bcb45c77183c23e406df415ec2d9f4acbc4/src/corelib/io/qstorageinfo_linux.cpp#L72
QByteArray parseMangledPath(QByteArrayView path)
{
    // The kernel escapes with octal the following characters:
    //  space ' ', tab '\t', backslash '\\', and newline '\n'
    // See:
    // https://codebrowser.dev/linux/linux/fs/proc_namespace.c.html#show_mountinfo
    // https://codebrowser.dev/linux/linux/fs/seq_file.c.html#mangle_path

    QByteArray ret(path.size(), '\0');
    char *dst = ret.data();
    const char *src = path.data();
    const char *srcEnd = path.data() + path.size();
    while (src != srcEnd) {
        switch (*src) {
        case ' ': // Shouldn't happen
            return {};

        case '\\': {
            // It always uses exactly three octal characters.
            ++src;
            char c = (*src++ - '0') << 6;
            c |= (*src++ - '0') << 3;
            c |= (*src++ - '0');
            *dst++ = c;
            break;
        }

        default:
            *dst++ = *src++;
            break;
        }
    }
    // If "path" contains any of the characters this method is demangling,
    // "ret" would be oversized with extra '\0' characters at the end.
    ret.resize(dst - ret.data());
    return ret;
}
#endif
}

namespace OCC {

OpenVFS::OpenVFS(QObject *parent)
    : Vfs(parent)
{
}

OpenVFS::~OpenVFS() = default;

Vfs::Mode OpenVFS::mode() const
{
    return Mode::OpenVFS;
}

void OpenVFS::startImpl(const VfsSetupParams &params)
{
    qCDebug(lcOpenVFS, "Start OpenVFS VFS");

    // Stand the socket up before the FUSE process, which connects immediately.
    auto setupParams = params;
    setupParams.socketPath = socketPathFor(params);
    _setupParams.socketPath = setupParams.socketPath;

    _socketServer = new OpenVfsSocketServer(this);
    connect(_socketServer, &OpenVfsSocketServer::hydrationRequested, this, &OpenVFS::onHydrationRequested);
    if (const auto listening = _socketServer->listen(setupParams.socketPath); !listening) {
        Q_EMIT error(tr("Could not start the virtual files service: %1").arg(listening.error()));
        return;
    }

    // Lets claim the sync root directory for us
    // set the owner to opencloud to claim it
    const auto owner = xattrOwnerString(params.account->id()).toStdString();
    const auto registration = [&]() -> Result<::OpenVFS::Registration, QString> {
        try {
            return ::OpenVFS::Registration::registerFilesystem(params.root(), owner);
        } catch (const std::exception &e) {
            // Same parsing path as placeHolderAttributes(): a damaged
            // registration attribute on the sync root would otherwise take the
            // client down as the folder starts.
            return tr("The folder's files-on-demand registration is unreadable: %1").arg(QString::fromUtf8(e.what()));
        }
    }();
    if (!registration) {
        Q_EMIT error(registration.error());
        return;
    }

    if (const auto &info = *registration; !info) {
        if (info.owner() != owner) {
            Q_EMIT error(tr("Unable to claim the sync root for files on demand, the folder is already claimed by %1").arg(info.owner()));
            return;
        }
        Q_EMIT error(tr("Unable to retrieve registration info. Error: %1").arg(info.error()));
        return;
    }

    qCDebug(lcOpenVFS) << "Mounting" << openVFSExePath().toString() << rootOf(params).toString();
    _openVfsProcess = new QProcess(this);
    // merging the channels and piping the output to our log lead to deadlocks
    _openVfsProcess->setProcessChannelMode(QProcess::ForwardedChannels);
    const auto logPrefix = [path = rootOf(params).toString(), this] { return u"[%1 %2] "_s.arg(QString::number(_openVfsProcess->processId()), path); };
    connect(_openVfsProcess, &QProcess::finished, this, [logPrefix, this](int exitCode, QProcess::ExitStatus exitStatus) {
        // This used to be qCFatal, which aborts. The helper exiting is not our
        // process's problem to die over: it happens when the user runs
        // `fusermount -u`, when the helper is OOM-killed, or when it crashes.
        // Report it as a folder error and let the client keep running.
        qCWarning(lcOpenVFS) << logPrefix() << "exited with" << exitCode << exitStatus;
        if (_socketServer) {
            _socketServer->close();
        }
        Q_EMIT error(tr("The virtual files service stopped unexpectedly (exit code %1). "
                        "Files in this folder are not available on demand until the folder is restarted.")
                         .arg(exitCode));
    });
    connect(_openVfsProcess, &QProcess::started, this, [logPrefix, this] {
        qCInfo(lcOpenVFS) << logPrefix() << u"started";
        // TODO:
        // give it time to mount
        QTimer::singleShot(1s, this, &Vfs::started);
    });
    connect(_openVfsProcess, &QProcess::errorOccurred, this, [logPrefix, this] { qCWarning(lcOpenVFS) << logPrefix() << _openVfsProcess->errorString(); });

    QStringList pparams{u"-f"_s, u"-i"_s, openVFSConfigFilePath().toString(), u"-o"_s, xattrOwnerString(params.account->id()), u"-s"_s, setupParams.socketPath,
        rootOf(params).toString()};

    // Enable _lots_ of logging for fuse layer
    if (qEnvironmentVariableIntValue("OPENCLOUD_OPENVFS_LOG_FUSE") == 1) {
        pparams.prepend(u"-d"_s);
    }

    qCDebug(lcOpenVFS) << "Starting openvfs" << openVFSExePath().toString() << pparams;
    _openVfsProcess->start(openVFSExePath().toString(), pparams, QIODevice::ReadOnly);
}

void OpenVFS::stop()
{
    if (_socketServer) {
        _socketServer->close();
        _socketServer->deleteLater();
        _socketServer = nullptr;
    }

    if (_openVfsProcess) {
        // disconnect qFatal on subprocess exit
        disconnect(_openVfsProcess, &QProcess::finished, nullptr, nullptr);
        _openVfsProcess->terminate();
        _openVfsProcess->waitForFinished();
        _openVfsProcess->deleteLater();
    }
}

void OpenVFS::unregisterFolder()
{
    ::OpenVFS::Registration::unregisterFilesystem(
        ::OpenVFS::Registration(params().root(), xattrOwnerString(params().account->id()).toStdString()));
}

bool OpenVFS::socketApiPinStateActionsShown() const
{
    return true;
}


bool OpenVfsPluginFactory::checkAvailability() const
{
#ifdef Q_OS_LINUX
    if (!FileSystem::Path("/dev/fuse").exists()) {
        qCWarning(lcOpenVFS) << u"Fuse is not installed or available on the system";
        return false;
    }
    if (QStandardPaths::findExecutable(u"fusermount3"_s).isEmpty()) {
        qCWarning(lcOpenVFS) << u"fusermount3 is not installed on the system";
        return false;
    }
#endif
    // The plugin is only half of the backend; without the helper binary it can
    // load but never mount anything. Saying so here is what lets
    // bestAvailableVfsMode() fall back to the suffix backend instead of
    // selecting a mode that cannot work.
    if (!openVFSExePath().exists()) {
        qCWarning(lcOpenVFS) << u"The openvfs executable was not found at" << openVFSExePath().toString();
        return false;
    }
    return true;
}

Result<void, QString> OpenVfsPluginFactory::prepare(const QString &path, const QString &accountId) const
{
#ifdef Q_OS_LINUX
    // we can't use QStorageInfo as it does not list fuse mounts
    // 30s, matching how long a mount is likely to stay interesting; refreshed
    // below so the cache actually ages, which the original never did.
    if (!_cacheTimer.isValid() || _cacheTimer.hasExpired(30 * 1000)) {
        _fuseMountCache.clear();
        QFile file(u"/proc/self/mountinfo"_s);
        if (file.open(QIODevice::ReadOnly)) {
            const auto lines = file.readAll().split('\n');
            file.close();
            for (auto &line : lines) {
                auto fields = line.split(' ');
                if (fields.size() >= 9 && fields[8] == "fuse.openvfs") {
                    _fuseMountCache << QString::fromUtf8(parseMangledPath(fields[4]));
                }
            }
        } else {
            qCWarning(lcOpenVFS) << "Failed to read /proc/self/mountinfo" << file.errorString();
            return tr("Failed to read /proc/self/mountinfo");
        }
        _cacheTimer.restart();
    }
    if (std::ranges::find_if(_fuseMountCache,
            [&](const QString &mount) { return FileSystem::comparePaths(path, mount).testFlag(FileSystem::PathRelation::IsEqual); })
        != _fuseMountCache.cend()) {
        QProcess process;
        process.setProcessChannelMode(QProcess::MergedChannels);
        process.start(u"fusermount"_s, {u"-zu"_s, path});
        // TODO: don't block?
        process.waitForFinished();
        if (process.exitCode() != 0) {
            const auto output = process.readAll();
            qCWarning(lcOpenVFS) << "Failed to unmount the OpenVFS mount" << path << output;
            return tr("Failed to unmount the OpenVFS mount %1 Error:%2").arg(path, output);
        } else {
            qCDebug(lcOpenVFS) << "Unmounted OpenVFS mount" << path;
        }
    }
#endif
    const auto fsPath = FileSystem::toFilesystemPath(path);
    if (!FileSystem::Xattr::supportsxattr(fsPath)) {
        qCDebug(lcOpenVFS) << path << "does not support xattributes";
        return tr("The filesystem for %1 does not support xattributes.").arg(path);
    }
    if (const auto info = ::OpenVFS::Registration::fromAttributes(fsPath); info && info.owner() != xattrOwnerString(accountId).toStdString()) {
        return tr("The sync path is already claimed by %1").arg(info.owner());
    }
    if (!openVFSExePath().exists()) {
        qCDebug(lcOpenVFS) << "OpenVFS executable not found at" << openVFSExePath().toString();
        return tr("OpenVFS executable not found, please install it");
    }
    const auto vfsConfig = openVFSConfigFilePath();
    if (!vfsConfig.get().empty()) {
        qCDebug(lcOpenVFS) << "Using config file" << vfsConfig.toString();
    } else {
        return tr("Failed to find the OpenVFS config file, please check your installation.");
    }
    return {};
}

OCC::Result<OCC::Vfs::ConvertToPlaceholderResult, QString> OpenVFS::updateMetadata(
    const SyncFileItem &syncItem, const QString &filePath, const QString &replacesFile)
{
    if (syncItem._type == ItemTypeVirtualFileDehydration) {
        // replace the file with a placeholder
        if (const auto result = createPlaceholder(syncItem); !result) {
            qCCritical(lcOpenVFS) << "Failed to create placeholder for" << filePath << result.error();
            return result.error();
        }
        return ConvertToPlaceholderResult::Ok;
    } else {
        ::OpenVFS::PlaceHolderAttributes attributes = [&] {
            // load the previous attributes
            if (!replacesFile.isEmpty()) {
                if (const auto attr = placeHolderAttributes(replacesFile)) {
                    return attr;
                }
            }
            if (const auto attr = placeHolderAttributes(filePath)) {
                return attr;
            }
            Q_ASSERT(QFileInfo::exists(filePath));
            // generate new meta data for an existing file
            auto attr = ::OpenVFS::PlaceHolderAttributes::create(
                FileSystem::toFilesystemPath(filePath), syncItem._etag.toStdString(), syncItem._fileId.toStdString(), syncItem._size);
            attr.state = ::OpenVFS::Constants::States::Hydrated;
            return attr;
        }();
        Q_ASSERT(attributes);

        attributes.size = syncItem._size;
        attributes.fileId = syncItem._fileId.toStdString();
        attributes.etag = syncItem._etag.toStdString();

        qCDebug(lcOpenVFS) << attributes.absolutePath.native() << syncItem._type;

        switch (syncItem._type) {
        case ItemTypeVirtualFileDownload:
            attributes.state = ::OpenVFS::Constants::States::Hydrating;
            break;
        case ItemTypeVirtualFile:
            [[fallthrough]];
        case ItemTypeVirtualFileDehydration:
            qCDebug(lcOpenVFS) << "updateMetadata for virtual file " << syncItem._type;
            attributes.state = ::OpenVFS::Constants::States::DeHydrated;
            break;
        case ItemTypeFile:
            [[fallthrough]];
        case ItemTypeDirectory:
            qCDebug(lcOpenVFS) << "updateMetadata for" << syncItem._type;
            // A hydrated entry must carry size 0, or PlaceHolderAttributes::validate()
            // rejects it and setPlaceholderAttributes() trips its Q_ASSERT. The
            // original set this for files only, so any directory with a non-zero
            // size aborted a debug build.
            attributes.size = 0;
            attributes.state = ::OpenVFS::Constants::States::Hydrated;
            break;
        case ItemTypeSoftLink:
            [[fallthrough]];
        case ItemTypeSkip:
            [[fallthrough]];
        case ItemTypeVirtualDirectory:
            // Nothing openVFS can represent as a placeholder; leave it alone
            // rather than writing attributes that describe something else.
            qCDebug(lcOpenVFS) << "updateMetadata: nothing to do for" << syncItem._type << filePath;
            return ConvertToPlaceholderResult::Ok;
        }

        if (const auto result = setPlaceholderAttributes(attributes, syncItem._modtime); !result) {
            qCCritical(lcOpenVFS) << "Failed to update placeholder for" << filePath << result.error();
            return result.error();
        }
        return ConvertToPlaceholderResult::Ok;
    }
}

void OpenVFS::slotHydrateJobFinished()
{
    HydrationJob *hydration = qobject_cast<HydrationJob *>(sender());

    const auto targetPath = FileSystem::toFilesystemPath(hydration->targetFileName());
    Q_ASSERT(!targetPath.empty());

    qCInfo(lcOpenVFS) << u"Hydration Job finished for" << targetPath.native();

    if (std::filesystem::exists(targetPath)) {
        auto item = OCC::SyncFileItem::fromSyncJournalFileRecord(hydration->record());
        // the file is now downloaded
        item->_type = ItemTypeFile;

        const auto localPath = hydration->targetFileName();
        // Update the client sync journal database if the file modifications have been successful.
        // toSyncJournalFileRecordWithInode() stats the file for us, which is what
        // makes the record usable for the next local discovery.
        const auto result = this->params().journal->setFileRecord(item->toSyncJournalFileRecordWithInode(localPath));
        if (!result) {
            qCWarning(lcOpenVFS) << u"Error when setting the file record to the database" << result.error();
        } else {
            qCInfo(lcOpenVFS) << u"Hydration succeeded" << targetPath.native();
        }
    } else {
        qCWarning(lcOpenVFS) << u"Hydration succeeded but the file appears to be moved" << targetPath.native();
    }

    hydration->deleteLater();
    this->_hydrationJobs.remove(hydration->fileId());
    Q_EMIT doneHydrating();
}

Result<void, QString> OpenVFS::createPlaceholder(const SyncFileItem &item)
{
    const auto path = rootOf(params()) / item._file;
    if (path.exists()) {
        Q_ASSERT(item._type == ItemTypeVirtualFileDehydration);
        if (item._type == ItemTypeVirtualFileDehydration && FileSystem::fileChanged(path.toString(), item._size, item._modtime)) {
            return tr("Cannot dehydrate a placeholder because the file changed");
        }
    }
    QFile file(path.toString());
    if (!file.open(QFile::ReadWrite | QFile::Truncate)) {
        return file.errorString();
    }
    file.close();

    const auto attributes = ::OpenVFS::PlaceHolderAttributes::create(path, item._etag.toStdString(), item._fileId.toStdString(), item._size);
    return setPlaceholderAttributes(attributes, item._modtime);
}

HydrationJob *OpenVFS::hydrateFile(const QByteArray &fileId, const QString &targetPath)
{
    qCInfo(lcOpenVFS) << u"Requesting hydration for" << fileId;
    if (_hydrationJobs.contains(fileId)) {
        qCWarning(lcOpenVFS) << u"Ignoring hydration request for running hydration for fileId" << fileId;
        return {};
    }

    if (auto attr = placeHolderAttributes(targetPath)) {
        attr.state = ::OpenVFS::Constants::States::Hydrating;
        if (auto res = setPlaceholderAttributes(attr); !res) {
            qCWarning(lcOpenVFS) << u"Failed to set attributes for" << targetPath << res.error();
            return nullptr;
        }
    } else {
        qCWarning(lcOpenVFS) << u"Failed to get attributes for" << targetPath;
        return nullptr;
    }
    HydrationJob *hydration = new HydrationJob(this, fileId, std::make_unique<QFile>(targetPath), nullptr);
    hydration->setTargetFile(targetPath);
    _hydrationJobs.insert(fileId, hydration);

    connect(hydration, &HydrationJob::finished, this, &OpenVFS::slotHydrateJobFinished);
    connect(hydration, &HydrationJob::error, this, [this, hydration](const QString &error) {
        qCWarning(lcOpenVFS) << u"Hydration failed" << error;
        this->_hydrationJobs.remove(hydration->fileId());
        hydration->deleteLater();
    });

    return hydration;
}

QString OpenVFS::fileSuffix() const
{
    return {};
}

QString OpenVFS::socketPathFor(const VfsSetupParams &params) const
{
    // Per folder, and under the runtime dir so it disappears with the session.
    // The alias alone is not unique across accounts, so the journal path - which
    // already identifies the folder uniquely - provides the discriminator.
    const auto runtimeDir = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    const auto base = runtimeDir.isEmpty() ? QDir::tempPath() : runtimeDir;

    const auto folderKey = QString::fromLatin1(
        QCryptographicHash::hash((params.filesystemPath + params.account->id()).toUtf8(), QCryptographicHash::Sha1).toHex().left(16));

    QDir().mkpath(base + u"/"_s + Theme::instance()->appName());
    return u"%1/%2/openvfs-%3.sock"_s.arg(base, Theme::instance()->appName(), folderKey);
}

void OpenVFS::onHydrationRequested(const QByteArray &fileId, const QString &path, const QString &requester)
{
    qCInfo(lcOpenVFS) << "Hydration requested by" << requester << "for" << path;

    auto *job = hydrateFile(fileId, path);
    if (!job) {
        // Never leave the caller unanswered: it is blocked in open() and only
        // openVFS's timeout would release it.
        _socketServer->hydrationFailed(fileId, tr("Could not start downloading %1").arg(path));
        return;
    }

    connect(job, &HydrationJob::finished, this, [this, fileId] {
        if (_socketServer) {
            _socketServer->hydrationSucceeded(fileId);
        }
    });
    connect(job, &HydrationJob::error, this, [this, fileId](const QString &error) {
        if (_socketServer) {
            _socketServer->hydrationFailed(fileId, error);
        }
    });
}

bool OpenVFS::isHydrating() const
{
    return !_hydrationJobs.isEmpty();
}

Result<Vfs::ConvertToPlaceholderResult, QString> OpenVFS::updatePlaceholderMarkInSync(const QString &filePath, const SyncFileItem &item)
{
    auto attributes = placeHolderAttributes(filePath);
    if (!attributes) {
        // Not one of ours yet. convertToPlaceholder() is the call that adopts a
        // file; doing it here as a side effect would hide that from the caller.
        qCDebug(lcOpenVFS) << "Not a placeholder, nothing to mark in sync" << filePath;
        return ConvertToPlaceholderResult::Ok;
    }

    attributes.etag = item._etag.toStdString();
    attributes.fileId = item._fileId.toStdString();

    if (const auto result = setPlaceholderAttributes(attributes, item._modtime); !result) {
        qCWarning(lcOpenVFS) << "Failed to mark placeholder in sync" << filePath << result.error();
        return result.error();
    }
    return ConvertToPlaceholderResult::Ok;
}

bool OpenVFS::isPlaceHolderInSync(const QString &filePath) const
{
    const auto attributes = placeHolderAttributes(filePath);
    if (!attributes) {
        // Nothing of ours to keep in sync. Saying "false" here would put every
        // ordinary file through an UPDATE_VFS_METADATA job on every sync.
        return true;
    }

    if (attributes.state == ::OpenVFS::Constants::States::Hydrating) {
        // A download is writing to it; rewriting the metadata underneath would
        // clobber what hydrateFile() set.
        return true;
    }

    // Discovery reads this to decide whether to schedule an
    // UPDATE_VFS_METADATA job, which then calls updatePlaceholderMarkInSync().
    // So the question is "does the stored metadata still need filling in".
    return !attributes.etag.empty() && !attributes.fileId.empty();
}

Result<void, QString> OpenVFS::createPlaceholders(const QList<SyncFileItemPtr> &items)
{
    for (const auto &item : items) {
        if (const auto result = createPlaceholder(*item); !result) {
            return result;
        }
    }
    return {};
}

Result<void, QString> OpenVFS::dehydratePlaceholder(const SyncFileItem &item)
{
    // "Free up local space": keep the name, the size and the mtime, drop the
    // contents. openVFS reports st_size from the xattr, so the file still looks
    // exactly as it did in a file manager.
    const auto path = rootOf(params()) / item._file;
    const auto localPath = path.toString();

    if (!QFileInfo::exists(localPath)) {
        return tr("Cannot free up space for %1 because it does not exist").arg(localPath);
    }

    if (FileSystem::fileChanged(localPath, item._size, item._modtime)) {
        // Truncating now would destroy a local edit that has not been uploaded.
        return tr("Cannot free up space for %1 because it changed").arg(localPath);
    }

    QFile file(localPath);
    if (!file.open(QFile::ReadWrite)) {
        return file.errorString();
    }
    if (!file.resize(0)) {
        const auto error = file.errorString();
        file.close();
        return error;
    }
    file.close();

    // create() gives DeHydrated with the real size recorded, which is what
    // validate() requires now that the file itself is empty.
    const auto attributes =
        ::OpenVFS::PlaceHolderAttributes::create(path.get(), item._etag.toStdString(), item._fileId.toStdString(), item._size);
    if (const auto result = setPlaceholderAttributes(attributes, item._modtime); !result) {
        return result.error();
    }

    // Keep the pin state from contradicting what just happened.
    if (const auto pin = pinState(item._file); pin && *pin == PinState::AlwaysLocal) {
        setPinState(item._file, PinState::Unspecified);
    }
    return {};
}

Result<Vfs::ConvertToPlaceholderResult, QString> OpenVFS::convertToPlaceholder(
    const QString &filename, const SyncFileItem &item, const QString &replacesFile, UpdateMetadataTypes updateType)
{
    Q_UNUSED(replacesFile)
    Q_UNUSED(updateType)

    // Adopt a file that already has its contents - after a download, or after a
    // rename moved it out from under its attributes. The contents stay; only
    // the attributes are (re)written, so this must never truncate.
    if (!QFileInfo::exists(filename)) {
        return tr("Cannot convert %1 to a placeholder because it does not exist").arg(filename);
    }

    if (item._type == ItemTypeDirectory) {
        // Directories carry attributes too, so that pin state can be inherited.
        auto attributes = ::OpenVFS::PlaceHolderAttributes(FileSystem::toFilesystemPath(filename));
        attributes.etag = item._etag.toStdString();
        attributes.fileId = item._fileId.toStdString();
        attributes.size = 0;
        attributes.state = ::OpenVFS::Constants::States::Hydrated;
        if (const auto result = setPlaceholderAttributes(attributes); !result) {
            return result.error();
        }
        return ConvertToPlaceholderResult::Ok;
    }

    auto attributes = placeHolderAttributes(filename);
    if (!attributes) {
        attributes = ::OpenVFS::PlaceHolderAttributes(FileSystem::toFilesystemPath(filename));
    }
    attributes.etag = item._etag.toStdString();
    attributes.fileId = item._fileId.toStdString();
    // The file has its contents, so it is hydrated - and a hydrated entry must
    // record size 0 or validate() rejects it.
    attributes.size = 0;
    attributes.state = ::OpenVFS::Constants::States::Hydrated;

    if (const auto result = setPlaceholderAttributes(attributes, item._modtime); !result) {
        qCWarning(lcOpenVFS) << "Failed to convert" << filename << "to a placeholder" << result.error();
        return result.error();
    }
    return ConvertToPlaceholderResult::Ok;
}

bool OpenVFS::needsMetadataUpdate(const SyncFileItem &item)
{
    const auto path = rootOf(params()) / item._file;
    // if the attributes do not exist we need to add them
    return QFileInfo::exists(path.toString()) && !placeHolderAttributes(path.get());
}

bool OpenVFS::isDehydratedPlaceholder(const QString &filePath)
{
    if (QFileInfo::exists(filePath)) {
        return placeHolderAttributes(filePath).state == ::OpenVFS::Constants::States::DeHydrated;
    }
    return false;
}

bool OpenVFS::statTypeVirtualFile(csync_file_stat_t *stat, void *statData)
{
    if (stat->type == ItemTypeDirectory) {
        return false;
    }

    const auto parentPath = static_cast<QByteArray *>(statData);
    Q_ASSERT(!parentPath->endsWith('/'));
    Q_ASSERT(!stat->path.startsWith('/'));

    const auto localPath = QString::fromUtf8(*parentPath + '/' + stat->path);
    const auto attributes = placeHolderAttributes(localPath);
    if (!attributes) {
        return false;
    }

    if (attributes.state == ::OpenVFS::Constants::States::DeHydrated) {
        stat->type = attributes.pinState == OpenVfsPinState::fromPinState(PinState::AlwaysLocal) ? ItemTypeVirtualFileDownload : ItemTypeVirtualFile;
        return true;
    }

    if (attributes.pinState == OpenVfsPinState::fromPinState(PinState::OnlineOnly)) {
        stat->type = ItemTypeVirtualFileDehydration;
        return true;
    }

    return false;
}

bool OpenVFS::setPinState(const QString &folderPath, PinState state)
{
    const auto localPath = rootOf(params()) / folderPath;
    qCDebug(lcOpenVFS) << localPath.toString() << state;
    auto attribs = placeHolderAttributes(localPath.get());
    if (!attribs) {
        // the file is not yet converted
        return false;
    }
    attribs.pinState = OpenVfsPinState::fromPinState(state);
    if (!setPlaceholderAttributes(attribs)) {
        return false;
    }
    return true;
}

Optional<PinState> OpenVFS::pinState(const QString &folderPath)
{
    for (auto relativePath = FileSystem::Path::relative(folderPath).get();; relativePath = relativePath.parent_path()) {
        const auto attributes = placeHolderAttributes((rootOf(params()) / relativePath).get());
        if (!attributes) {
            qCDebug(lcOpenVFS) << "Couldn't find pin state for placeholder file" << folderPath;
            return {};
        }
        // if the state is inherited and we still have a parent path, retreive that instead.
        if (attributes.pinState != ::OpenVFS::Constants::PinStates::Inherited || !relativePath.has_relative_path()) {
            return OpenVfsPinState::toPinState(attributes.pinState);
        }
    }
}

Vfs::AvailabilityResult OpenVFS::availability(const QString &folderPath, const AvailabilityRecursivity recursiveCheck)
{
    Q_UNUSED(recursiveCheck)
    const auto attribs = placeHolderAttributes((rootOf(params()) / folderPath).get());
    if (attribs) {
        switch (OpenVfsPinState::toPinState(attribs.pinState)) {
        case OCC::PinState::AlwaysLocal:
            return VfsItemAvailability::AlwaysLocal;
        case OCC::PinState::OnlineOnly:
            return VfsItemAvailability::OnlineOnly;
        case OCC::PinState::Inherited: {
            switch (attribs.state) {
            case ::OpenVFS::Constants::States::Hydrated:
                return VfsItemAvailability::AllHydrated;
            case ::OpenVFS::Constants::States::DeHydrated:
                return VfsItemAvailability::AllDehydrated;
            case ::OpenVFS::Constants::States::Hydrating:
                return VfsItemAvailability::Mixed;
            }
        }
            Q_UNREACHABLE();
        case OCC::PinState::Unspecified:
            [[fallthrough]];
        case OCC::PinState::Excluded:
            return VfsItemAvailability::Mixed;
        };
    } else {
        return AvailabilityError::NoSuchItem;
    }
    return VfsItemAvailability::Mixed;
}

void OpenVFS::fileStatusChanged(const QString &systemFileName, SyncFileStatus fileStatus)
{
    if (fileStatus.tag() == SyncFileStatus::StatusExcluded) {
        const FileSystem::Path relative = FileSystem::Path(systemFileName)->lexically_relative(params().root());
        setPinState(relative.toString(), PinState::Excluded);
        return;
    }
    qCDebug(lcOpenVFS) << systemFileName << fileStatus.toSocketAPIString();
}


} // namespace OCC
