#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Build and install Darling's standalone mode (mozilla/darling#standalone) for S2Arm.
#
#   bash launchers/linux/build_darling_standalone.sh [--source <dir>] [--prefix <dir>] [--destdir <dir>] [--jobs N]
#
# --prefix is the install prefix compiled into darling-run/darlingserver.  For an AppImage build
# with `--prefix /opt/s2arm-darling --destdir <stage>` the binaries look for /opt/s2arm-darling at
# run time; bundle_linux.py then binds <stage>/opt/s2arm-darling to /opt/s2arm-darling with proot.
#
# The standalone branch adds `darling-run`: no setuid, no namespaces, no mounts, no launchd and
# no prefix. S2Arm uses it to run Apple's Metal compiler without Wine:
#
#   <prefix>/bin/darling-run --root <prefix>/libexec/darling <metal> ...
#
# Notes learned on the first build (EndeavourOS, 2026-12):
#  - The fork keeps upstream's relative submodule URLs (`../darling-foo.git`), which resolve to
#    github.com/mozilla/darling-foo for most submodules that do not exist there. Rewrite them to
#    github.com/darlinghq/* before `git submodule update`, otherwise git asks for credentials.
#  - Only libcxx and darlingserver are real mozilla forks in .gitmodules; keep their URLs.
#  - `-DCOMPONENTS=system` is enough: metal links CoreFoundation + libSystem + libbz2 + libc++.
#  - `-DTARGET_i386=OFF` avoids the 32-bit multilib requirement.
set -euo pipefail

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
SOURCE=${S2A_DARLING_SRC:-$ROOT/build/linux/darling-src}
PREFIX=${S2A_DARLING_PREFIX_INSTALL:-$HOME/.local/share/S2Arm/darling}
DESTDIR=
JOBS=${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}
BRANCH=standalone
REPO=https://github.com/mozilla/darling.git

while [ $# -gt 0 ]; do
    case $1 in
        --source) SOURCE=$2; shift 2 ;;
        --prefix) PREFIX=$2; shift 2 ;;
        --destdir) DESTDIR=$2; shift 2 ;;
        --jobs) JOBS=$2; shift 2 ;;
        -h|--help) sed -n '2,24p' "$0"; exit 0 ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
done

say() { echo "[darling] $*"; }

if ! command -v git-lfs >/dev/null 2>&1; then
    say "warning: git-lfs is not installed; submodules that use LFS may be checked out as pointers"
fi
if [ -x "${DESTDIR}${PREFIX}/bin/darling-run" ] && [ -d "${DESTDIR}${PREFIX}/libexec/darling/usr/libexec/darling" ]; then
    say "already installed: ${DESTDIR}${PREFIX}/bin/darling-run"
    exit 0
fi

if [ ! -d "$SOURCE/.git" ]; then
    say "clone $REPO ($BRANCH) -> $SOURCE"
    mkdir -p "$(dirname "$SOURCE")"
    GIT_CLONE_PROTECTION_ACTIVE=false git clone --depth 1 -b "$BRANCH" "$REPO" "$SOURCE"
fi

say "rewrite relative submodule URLs to github.com/darlinghq"
python3 - "$SOURCE" <<'PY'
import re
import sys
from pathlib import Path

source = Path(sys.argv[1])
modules = source / ".gitmodules"
text = modules.read_text(encoding="utf-8")
# Relative URLs resolve against mozilla/darling; most of those repos only exist under darlinghq.
text = re.sub(r"(url = )\.\./(\S+)", r"\1https://github.com/darlinghq/\2", text)
modules.write_text(text, encoding="utf-8")
print("relative urls left:", text.count("url = ../"))
PY

say "fetch submodules (this is the long part)"
git -C "$SOURCE" submodule sync --recursive >/dev/null
GIT_TERMINAL_PROMPT=0 GIT_ASKPASS=/bin/true \
    git -C "$SOURCE" submodule update --init --recursive --depth 1 --jobs "$JOBS"

# An interrupted checkout leaves the index populated but the working tree empty (seen on libcxx).
for directory in "$SOURCE"/src/external/*/; do
    if [ -d "$directory/.git" ] && [ ! -e "$directory/CMakeLists.txt" ]; then
        name=$(basename "$directory")
        if git -C "$SOURCE" ls-tree HEAD "src/external/$name" | grep -q 160000; then
            say "restore empty submodule: $name"
            git -C "$directory" checkout -f HEAD
        fi
    fi
done

# S2Arm patches on Darling (launchers/linux/darling-patches/<file>.patch, applied in the repository or submodule
# named by PATCHES below; "." is Darling itself).  Re-runs keep an applied patch.
#  - libtrace-os-crash-msg, dyld-preflight-loaded: what Apple's Metal pipeline translator (metal-tt → air-nt →
#    wrapper-nt.dylib → lib/libapplegpu*-nt.dylib) needs to run; metal / metallib alone run without them.
#  - mldr-commpage-fixed: map the commpage at its fixed address or re-exec (named error after 3 tries).  When the
#    randomized initial stack sat over it, the commpage silently went elsewhere and the guest read 0 CPUs there
#    (integer divide-by-zero in libsystem_malloc; a few pipeline pairs per thousands failed at random).
#  - sigexc-fatal-self: a fatal signal's default action kills only the guest itself, right away.  It used to be
#    sent to the whole process group (darlingserver and the parent tool) and the guest then hung as an orphan.
#  tests/darling_guard_test.py checks the last two on a built install.
PATCHES="src/external/libtrace:libtrace-os-crash-msg src/external/dyld:dyld-preflight-loaded .:mldr-commpage-fixed src/external/xnu:sigexc-fatal-self"
for entry in $PATCHES; do
    module=${entry%%:*}; patch=$ROOT/launchers/linux/darling-patches/${entry#*:}.patch
    if git -C "$SOURCE/$module" apply --reverse --check "$patch" 2>/dev/null; then
        say "patch already applied: ${entry#*:}"
    else
        say "apply patch: ${entry#*:}"
        git -C "$SOURCE/$module" apply "$patch"
    fi
done

say "configure (components=system, no i386, no Swift/Metal)"
mkdir -p "$SOURCE/build"
(
    cd "$SOURCE/build"
    cmake .. -GNinja \
        -DTARGET_i386=OFF \
        -DCOMPONENTS=system \
        -DCMAKE_INSTALL_PREFIX="$PREFIX" \
        -DSWIFT_TOOLCHAIN=OFF \
        -DCOMPILE_PY2_BYTECODE=OFF \
        -DENABLE_METAL=OFF
)

say "build -j$JOBS"
ninja -C "$SOURCE/build" -j"$JOBS"
# DESTDIR 转绝对路径：ninja -C 在构建目录里装，相对路径会落到 darling-src/build 底下
[ -n "$DESTDIR" ] && DESTDIR=$(realpath -m "$DESTDIR")
say "install -> ${DESTDIR}${PREFIX}"
if [ -n "$DESTDIR" ]; then
    DESTDIR="$DESTDIR" ninja -C "$SOURCE/build" install
    INSTALLED="$DESTDIR$PREFIX"
    say "staged at $INSTALLED (the binaries hardcode $PREFIX; use proot or bind it there to run)"
else
    ninja -C "$SOURCE/build" install
    INSTALLED="$PREFIX"
    say "verify"
    "$INSTALLED/bin/darling-run" --root "$INSTALLED/libexec/darling" /bin/bash -c 'echo darling-run-ok'
fi
say "done: $INSTALLED"