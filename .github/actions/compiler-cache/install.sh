#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
# Copyright (c) 2026 Sam Aaron
#
# Install ccache and have CMake compile through it, for the later steps of a
# CI job (action.yml). Without ccache the job still builds, only slower, so a
# failed install is a warning and not an error.
set -uo pipefail

mkdir -p "$RUNNER_TEMP/ccache"

install_ccache() {
    if [ "$RUNNER_OS" = Linux ]; then
        sudo apt-get update && sudo apt-get install -y ccache
        return
    fi
    # ccache's own build, for both kinds of Mac. Homebrew may have to compile
    # it on an Intel one.
    local dir="ccache-$VERSION-darwin" tgz="$RUNNER_TEMP/ccache.tar.gz"
    curl -sSfL --retry 3 -o "$tgz" \
        "https://github.com/ccache/ccache/releases/download/v$VERSION/$dir.tar.gz" &&
        echo "$DARWIN_SHA256  $tgz" | shasum -a 256 -c - &&
        tar -xzf "$tgz" -C "$RUNNER_TEMP" &&
        echo "$RUNNER_TEMP/$dir" >> "$GITHUB_PATH"
}

if ! install_ccache; then
    echo "::warning::ccache could not be installed: building without it"
    exit 0
fi

# COMPILERCHECK: a new compiler must miss the cache. ccache looks at the
# compiler's date and size by default, and on a Mac /usr/bin/c++ is a stub
# that stays the same when Xcode changes.
cat >> "$GITHUB_ENV" <<EOF
CCACHE_DIR=$RUNNER_TEMP/ccache
CCACHE_MAXSIZE=400M
CCACHE_COMPILERCHECK=%compiler% -v
CMAKE_C_COMPILER_LAUNCHER=ccache
CMAKE_CXX_COMPILER_LAUNCHER=ccache
CMAKE_OBJCXX_COMPILER_LAUNCHER=ccache
EOF
