/*
 * SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include "common/pinstate.h"

#include <openvfs/openvfconstants.h>

#include <QtGlobal>

namespace OCC::OpenVfsPinState {

/** PinState -> openVFS.
 *
 * Header-only and free of dependencies on purpose: a mapping between two
 * enumerations is exactly the kind of thing that gets a case wrong and stays
 * wrong, so it is kept where a test can reach it. openVFS itself shipped this
 * bug - its name(PinStates) returned the strings for a different enum - which
 * is what suggested testing ours.
 */
inline ::OpenVFS::Constants::PinStates fromPinState(PinState state)
{
    switch (state) {
    case PinState::AlwaysLocal:
        return ::OpenVFS::Constants::PinStates::AlwaysLocal;
    case PinState::Inherited:
        return ::OpenVFS::Constants::PinStates::Inherited;
    case PinState::OnlineOnly:
        return ::OpenVFS::Constants::PinStates::OnlineOnly;
    case PinState::Excluded:
        return ::OpenVFS::Constants::PinStates::Excluded;
    case PinState::Unspecified:
        return ::OpenVFS::Constants::PinStates::Unspecified;
    }
    Q_UNREACHABLE();
}

/// openVFS -> PinState.
inline PinState toPinState(::OpenVFS::Constants::PinStates state)
{
    switch (state) {
    case ::OpenVFS::Constants::PinStates::AlwaysLocal:
        return PinState::AlwaysLocal;
    case ::OpenVFS::Constants::PinStates::Inherited:
        return PinState::Inherited;
    case ::OpenVFS::Constants::PinStates::OnlineOnly:
        return PinState::OnlineOnly;
    case ::OpenVFS::Constants::PinStates::Unspecified:
        return PinState::Unspecified;
    case ::OpenVFS::Constants::PinStates::Excluded:
        return PinState::Excluded;
    }
    Q_UNREACHABLE();
}

} // namespace OCC::OpenVfsPinState
