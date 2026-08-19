# SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors
# SPDX-License-Identifier: GPL-2.0-or-later

find_package(Qt6 ${REQUIRED_QT_VERSION} COMPONENTS REQUIRED Core Test)

# This directory is added as a sibling of the plugin's, not as a child, so the
# imported target from the plugin's find_package() is not in scope here.
find_package(OpenVFS 0.1.0 QUIET)
if(NOT TARGET OpenVFS::LibOpenVFS)
    message(STATUS "openVFS not found; skipping its placeholder tests")
    return()
endif()

add_executable(OpenVfsPlaceholderTest
    testopenvfsplaceholder.cpp
    ../xattr.cpp
)

set_target_properties(OpenVfsPlaceholderTest PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${BIN_OUTPUT_DIRECTORY}
    AUTOMOC TRUE
    FOLDER Tests
)

target_link_libraries(OpenVfsPlaceholderTest PRIVATE
    Nextcloud::sync
    OpenVFS::LibOpenVFS
    Qt::Core
    Qt::Test
)

target_include_directories(OpenVfsPlaceholderTest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)

add_test(NAME OpenVfsPlaceholderTest
    COMMAND OpenVfsPlaceholderTest
    WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
