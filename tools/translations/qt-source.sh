#!/bin/sh -e

# SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

SOURCES=$(find src/lichii src/qt_common -type f \( -name "*.ui" -o -name "*.cpp" -o -name "*.h" -o -name "*.plist" \))

# -I src -I src/lichii: without the include paths lupdate cannot see the namespace of a class
# declared in another file (IiDB::ArtworkDialog, NetworkMessage::ErrorManager) and files its
# strings under the bare class name, which the running app never looks up.
# shellcheck disable=SC2086
lupdate -source-language en_US -target-language en_US -I src -I src/lichii $SOURCES -ts dist/languages/en.ts