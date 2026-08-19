/*
 * SPDX-FileCopyrightText: 2021 Nextcloud GmbH and Nextcloud contributors
 * SPDX-FileCopyrightText: ownCloud GmbH
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#pragma once

#include "ocsynclib.h"
#include "result.h"

#include <QObject>
#include <QString>

namespace OCC {

class OCSYNC_EXPORT PluginFactory
{
public:
    virtual ~PluginFactory();
    virtual QObject* create(QObject* parent) = 0;

    /**
     * @brief Whether the plugin can actually be used in this session.
     *
     * Loading a plugin only proves its dependencies resolve. A plugin may still
     * need something the running system does not provide - a helper binary, a
     * kernel module, a running service - and that can only be decided here,
     * after the library is loaded.
     *
     * Defaults to true.
     */
    [[nodiscard]] virtual bool checkAvailability() const;

    /**
     * @brief Prepare a local path so the plugin can be started on it.
     *
     * Called before the folder is set up, so that a failure can be reported to
     * the user while they can still pick a different location.
     *
     * @param path The local path the plugin should be prepared for
     * @param accountId Account::id() of the account the path will belong to.
     *                  Empty while an account is still being set up.
     * @return Nothing, or an error message fit to show to the user
     *
     * Defaults to doing nothing and succeeding.
     */
    [[nodiscard]] virtual Result<void, QString> prepare(const QString &path, const QString &accountId) const;
};

template<class PluginClass>
class DefaultPluginFactory : public PluginFactory
{
public:
    QObject* create(QObject *parent) override
    {
        return new PluginClass(parent);
    }
};

/// Return the expected name of a plugin, for use with QPluginLoader
QString pluginFileName(const QString &type, const QString &name);

}

Q_DECLARE_INTERFACE(OCC::PluginFactory, "org.owncloud.PluginFactory")
