/*
 * SPDX-FileCopyrightText: 2020 Nextcloud GmbH and Nextcloud contributors
 * SPDX-FileCopyrightText: 2018 ownCloud GmbH
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "config.h"
#include "vfs.h"
#include "plugin.h"
#include "version.h"
#include "syncjournaldb.h"

#include "common/filesystembase.h"

#include <QDir>
#include <QMetaEnum>
#include <QPluginLoader>
#include <QLoggingCategory>

using namespace OCC;

Vfs::Vfs(QObject* parent)
    : QObject(parent)
{
}

Vfs::~Vfs() = default;

QString Vfs::modeToString(Mode mode)
{
    // Note: Strings are used for config and must be stable
    switch (mode) {
    case Off:
        return QStringLiteral("off");
    case WithSuffix:
        return QStringLiteral("suffix");
    case WindowsCfApi:
        return QStringLiteral("wincfapi");
    case XAttr:
        return QStringLiteral("xattr");
    case OpenVFS:
        return QStringLiteral("openvfs");
    }
    return QStringLiteral("off");
}

Optional<Vfs::Mode> Vfs::modeFromString(const QString &str)
{
    // Defined as the inverse of modeToString() rather than as a second list of
    // strings, so the two cannot drift apart. They did: "xattr" could be written
    // to the config and never read back, which silently reverted the folder to
    // Off on the next start. Adding a mode here now takes no work at all - the
    // -Wswitch in modeToString() is the only thing that has to be satisfied.
    const auto metaEnum = QMetaEnum::fromType<Vfs::Mode>();
    for (auto i = 0; i < metaEnum.keyCount(); ++i) {
        const auto mode = static_cast<Mode>(metaEnum.value(i));
        if (str == modeToString(mode)) {
            return mode;
        }
    }
    return {};
}

Result<void, QString> Vfs::checkAvailability(const QString &path, Vfs::Mode mode)
{
#ifdef Q_OS_WIN
    if (mode == Mode::WindowsCfApi) {
        const auto info = QFileInfo(path);
        const auto nativePath = QDir::toNativeSeparators(path);
        if (QDir(info.canonicalFilePath()).isRoot()) {
            return tr("Please choose a different location. %1 is a drive. It doesn't support virtual files.").arg(nativePath);
        }
        if (const auto fileSystemForPath = FileSystem::fileSystemForPath(info.absoluteFilePath());
            fileSystemForPath != QLatin1String("NTFS")) {
            return tr("Please choose a different location. %1 isn't a NTFS file system. It doesn't support virtual files.").arg(nativePath);
        }
        const auto type = GetDriveTypeW(reinterpret_cast<const wchar_t *>(QDir::toNativeSeparators(info.absoluteFilePath().mid(0, 3)).utf16()));
        if (type == DRIVE_REMOTE) {
            return tr("Please choose a different location. %1 is a network drive. It doesn't support virtual files.").arg(nativePath);
        }
    }
#else
    Q_UNUSED(mode)
    Q_UNUSED(path)
#endif
    return {};
}

std::filesystem::path VfsSetupParams::root() const
{
    // filesystemPath always carries a trailing slash; std::filesystem::path
    // would read that as "the directory's empty filename" and break comparisons
    // and appends, so drop it here.
    return FileSystem::toFilesystemPath(QDir::cleanPath(filesystemPath));
}

void Vfs::start(const VfsSetupParams &params)
{
    _setupParams = params;
    startImpl(params);
}

bool Vfs::setPinStateInDb(const QString &folderPath, PinState state)
{
    auto path = folderPath.toUtf8();
    _setupParams.journal->internalPinStates().wipeForPathAndBelow(path);
    if (state != PinState::Inherited)
        _setupParams.journal->internalPinStates().setForPath(path, state);
    return true;
}

Optional<PinState> Vfs::pinStateInDb(const QString &folderPath)
{
    auto pin = _setupParams.journal->internalPinStates().effectiveForPath(folderPath.toUtf8());
    return pin;
}

Vfs::AvailabilityResult Vfs::availabilityInDb(const QString &folderPath)
{
    auto path = folderPath.toUtf8();
    auto pin = _setupParams.journal->internalPinStates().effectiveForPathRecursive(path);
    // not being able to retrieve the pin state isn't too bad
    auto hydrationStatus = _setupParams.journal->hasHydratedOrDehydratedFiles(path);
    if (!hydrationStatus)
        return AvailabilityError::DbError;

    if (hydrationStatus->hasDehydrated) {
        if (hydrationStatus->hasHydrated)
            return VfsItemAvailability::Mixed;
        if (pin && *pin == PinState::OnlineOnly)
            return VfsItemAvailability::OnlineOnly;
        else
            return VfsItemAvailability::AllDehydrated;
    } else if (hydrationStatus->hasHydrated) {
        if (pin && *pin == PinState::AlwaysLocal)
            return VfsItemAvailability::AlwaysLocal;
        else
            return VfsItemAvailability::AllHydrated;
    }
    return AvailabilityError::NoSuchItem;
}

VfsOff::VfsOff(QObject *parent)
    : Vfs(parent)
{
}

VfsOff::~VfsOff() = default;

static QString modeToPluginName(Vfs::Mode mode)
{
    if (mode == Vfs::WithSuffix)
        return QStringLiteral("suffix");
    if (mode == Vfs::WindowsCfApi)
        return QStringLiteral("cfapi");
    if (mode == Vfs::XAttr)
        return QStringLiteral("xattr");
    if (mode == Vfs::OpenVFS)
        return QStringLiteral("openvfs");
    return QString();
}

Q_LOGGING_CATEGORY(lcPlugin, "plugins", QtInfoMsg)

bool OCC::isVfsPluginAvailable(Vfs::Mode mode)
{
    // TODO: cache plugins available?
    if (mode == Vfs::Off) {
        return true;
    }

    auto name = modeToPluginName(mode);
    if (name.isEmpty()) {
        return false;
    }

    QPluginLoader loader(pluginFileName(QStringLiteral("vfs"), name));

    const auto baseMetaData = loader.metaData();
    if (baseMetaData.isEmpty() || !baseMetaData.contains(QStringLiteral("IID"))) {
        qCDebug(lcPlugin) << "Plugin doesn't exist" << loader.fileName();
        return false;
    }
    if (baseMetaData[QStringLiteral("IID")].toString() != QStringLiteral("org.owncloud.PluginFactory")) {
        qCWarning(lcPlugin) << "Plugin has wrong IID" << loader.fileName() << baseMetaData[QStringLiteral("IID")];
        return false;
    }

    const auto metadata = baseMetaData[QStringLiteral("MetaData")].toObject();
    if (metadata[QStringLiteral("type")].toString() != QStringLiteral("vfs")) {
        qCWarning(lcPlugin) << "Plugin has wrong type" << loader.fileName() << metadata[QStringLiteral("type")];
        return false;
    }
    if (metadata[QStringLiteral("version")].toString() != QStringLiteral(MIRALL_VERSION_STRING)) {
        qCWarning(lcPlugin) << "Plugin has wrong version" << loader.fileName() << metadata[QStringLiteral("version")];
        return false;
    }

    // Attempting to load the plugin is essential as it could have dependencies that
    // can't be resolved and thus not be available after all.
    if (!loader.load()) {
        qCWarning(lcPlugin) << "Plugin failed to load:" << loader.errorString();
        return false;
    }

    return true;
}

static PluginFactory *vfsPluginFactory(Vfs::Mode mode);

/** Whether a backend is both installed and usable here.
 *
 * isVfsPluginAvailable() only proves the library exists and its metadata is
 * sound. A backend with out-of-process parts - a helper binary, a kernel
 * module - can only answer for itself once loaded, which is what
 * PluginFactory::checkAvailability() is for.
 *
 * The isVfsPluginAvailable() call looks redundant with the one inside
 * vfsPluginFactory(), but it is what keeps the short-circuit: asking for a
 * plugin that is simply not installed is normal here, and going through
 * vfsPluginFactory() for it would log that as a critical.
 */
static bool isVfsPluginUsable(Vfs::Mode mode)
{
    return isVfsPluginAvailable(mode) && vfsPluginFactory(mode) != nullptr;
}

Vfs::Mode OCC::bestAvailableVfsMode()
{
    if (isVfsPluginAvailable(Vfs::WindowsCfApi)) {
        return Vfs::WindowsCfApi;
    }

    // Ahead of the suffix backend: openVFS hydrates on open() like CfAPI does,
    // where the suffix backend needs the user to run a placeholder by hand.
    // Gated on being usable rather than merely installed, so a machine without
    // FUSE falls through to suffix instead of ending up with a backend that
    // cannot mount.
    if (isVfsPluginUsable(Vfs::OpenVFS)) {
        return Vfs::OpenVFS;
    }

    if (isVfsPluginAvailable(Vfs::WithSuffix)) {
        return Vfs::WithSuffix;
    }

    // For now the "suffix" backend has still precedence over the "xattr" backend.
    // Ultimately the order of those ifs will change when xattr will be more mature.
    // But what does "more mature" means here?
    //
    //  * On Mac when it properly reads and writes com.apple.LaunchServices.OpenWith
    // This will require reverse engineering to see what they stuff in there. Maybe a good
    // starting point:
    // https://eclecticlight.co/2017/12/20/xattr-com-apple-launchservices-openwith-sets-a-custom-app-to-open-a-file/
    //
    //  * On Linux when our user.nextcloud.hydrate_exec is adopted by at least KDE and Gnome
    // the "user.nextcloud" prefix might turn into "user.xdg" in the process since it would
    // be best to have a freedesktop.org spec for it.
    // When that time comes, it might still require detecting at runtime if that's indeed
    // supported in the user session or even per sync folder (in case user would pick a folder
    // which wouldn't support xattr for some reason)

    if (isVfsPluginAvailable(Vfs::XAttr)) {
        return Vfs::XAttr;
    }

    return Vfs::Off;
}

/** Load the plugin for a mode and hand back its factory, or nullptr.
 *
 * QPluginLoader does not unload on destruction, so the returned factory stays
 * valid and repeated calls reuse the already loaded library.
 */
static PluginFactory *vfsPluginFactory(Vfs::Mode mode)
{
    const auto name = modeToPluginName(mode);
    if (name.isEmpty()) {
        return nullptr;
    }

    const auto pluginPath = pluginFileName(QStringLiteral("vfs"), name);

    if (!isVfsPluginAvailable(mode)) {
        qCCritical(lcPlugin) << "Could not load plugin: not existent or bad metadata" << pluginPath;
        return nullptr;
    }

    QPluginLoader loader(pluginPath);
    auto plugin = loader.instance();
    if (!plugin) {
        qCCritical(lcPlugin) << "Could not load plugin" << pluginPath << loader.errorString();
        return nullptr;
    }

    auto factory = qobject_cast<PluginFactory *>(plugin);
    if (!factory) {
        qCCritical(lcPlugin) << "Plugin" << loader.fileName() << "does not implement PluginFactory";
        return nullptr;
    }

    if (!factory->checkAvailability()) {
        // Expected on a machine that simply lacks what the backend needs, so
        // this is not an error - bestAvailableVfsMode() asks exactly this
        // question of every backend on every start.
        qCInfo(lcPlugin) << "Plugin" << loader.fileName() << "loaded but reports it cannot be used on this system";
        return nullptr;
    }

    return factory;
}

std::unique_ptr<Vfs> OCC::createVfsFromPlugin(Vfs::Mode mode)
{
    if (mode == Vfs::Off)
        return std::unique_ptr<Vfs>(new VfsOff);

    auto factory = vfsPluginFactory(mode);
    if (!factory) {
        return nullptr;
    }

    auto vfs = std::unique_ptr<Vfs>(qobject_cast<Vfs *>(factory->create(nullptr)));
    if (!vfs) {
        qCCritical(lcPlugin) << "Plugin for mode" << Vfs::modeToString(mode) << "does not create a Vfs instance";
        return nullptr;
    }

    qCInfo(lcPlugin) << "Created VFS instance from plugin for mode" << Vfs::modeToString(mode);
    return vfs;
}

Result<void, QString> OCC::prepareVfsPlugin(Vfs::Mode mode, const QString &path, const QString &accountId)
{
    if (mode == Vfs::Off) {
        return {};
    }

    auto factory = vfsPluginFactory(mode);
    if (!factory) {
        // Not an error here: whoever is about to use this mode has already
        // established the plugin exists, and createVfsFromPlugin() reports it
        // properly if it does not.
        return {};
    }

    return factory->prepare(path, accountId);
}
