#!/usr/bin/env bash
# Rebuild runtime/sysroot/armeabi-v7a from the official Android system images.
# Android 7.0 supplies the real 32-bit bionic userspace (linker, libc, libm,
# libdl, libstdc++, libz, libc++ and libcutils), Android 5.1 its OpenSSL
# (libcrypto and libssl); no binary is copied from an unofficial source.
#
# The F-Droid recipe runs this before Gradle. A local build runs it once, or
# after a pinned image changes. Existing files are verified and kept, so the
# second run costs nothing.
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
REPO=$(cd "$ROOT/../.." && pwd)
DEST="$ROOT/armeabi-v7a"

# Path inside system.img -> path inside the sysroot directory. The image is an
# ext4 filesystem whose root is /system, so the device path /system/bin/linker
# is /bin/linker here.
FILES=(
    '/bin/linker:bin/linker'
    '/lib/libc.so:lib/libc.so'
    '/lib/libm.so:lib/libm.so'
    '/lib/libdl.so:lib/libdl.so'
    '/lib/libstdc++.so:lib/libstdc++.so'
    '/lib/libz.so:lib/libz.so'
    '/lib/libc++.so:lib/libc++.so'
    '/lib/libcutils.so:lib/libcutils.so'
    '/lib/libsonivox.so:lib/libsonivox.so'
)
# Android 6 replaced OpenSSL with BoringSSL, which lacks functions that games
# from before it import (SSLv2_client_method).
OPENSSL_FILES=(
    '/lib/libcrypto.so:lib/libcrypto.so'
    '/lib/libssl.so:lib/libssl.so'
)

die() {
    echo "fetch-sysroot: $*" >&2
    exit 1
}

find_sdk() {
    if [ -n "${ANDROID_SDK_ROOT:-}" ]; then
        echo "$ANDROID_SDK_ROOT"
    elif [ -n "${ANDROID_HOME:-}" ]; then
        echo "$ANDROID_HOME"
    elif [ -f "$REPO/local.properties" ]; then
        sed -n 's/^[[:space:]]*sdk\.dir[[:space:]]*=[[:space:]]*//p' \
            "$REPO/local.properties" | tail -n 1 | sed 's/\\\\/\\/g'
    fi
}

find_sdkmanager() {
    if command -v sdkmanager >/dev/null 2>&1; then
        command -v sdkmanager
        return
    fi
    local candidate
    for candidate in \
        "$SDK/cmdline-tools/latest/bin/sdkmanager" \
        "$SDK/cmdline-tools/bin/sdkmanager" \
        "$SDK/tools/bin/sdkmanager"; do
        if [ -x "$candidate" ]; then
            echo "$candidate"
            return
        fi
    done
}

verify_sysroot() {
    [ -f "$ROOT/CHECKSUMS.txt" ] || return 1
    local hash _size path target actual
    while read -r hash _size path; do
        [ -n "${hash:-}" ] || continue
        target="$DEST/$path"
        [ -f "$target" ] || return 1
        actual=$(sha1sum "$target" | awk '{print $1}')
        [ "$actual" = "$hash" ] || return 1
    done < <(tr -d '\r' < "$ROOT/CHECKSUMS.txt")
}

find_debugfs() {
    if command -v debugfs >/dev/null 2>&1; then
        command -v debugfs
        return
    fi
    local candidate
    for candidate in /usr/sbin/debugfs /sbin/debugfs /usr/bin/debugfs; do
        if [ -x "$candidate" ]; then
            echo "$candidate"
            return
        fi
    done
}

if verify_sysroot; then
    echo "fetch-sysroot: $DEST is already present and verified"
    exit 0
fi

SDK=$(find_sdk)
[ -n "$SDK" ] || die "Android SDK not found; set ANDROID_SDK_ROOT or sdk.dir"

DEBUGFS=$(find_debugfs)
[ -n "$DEBUGFS" ] || die "debugfs not found; install e2fsprogs"

WORK=()
trap 'rm -rf "${WORK[@]}"' EXIT

# extract_image API REVISION ZIP_SHA1 FILE...
extract_image() {
    local work entry guest relative target revision
    IMAGE_PACKAGE="system-images;android-$1;default;armeabi-v7a"
    IMAGE_REVISION=$2
    IMAGE_SHA1=$3
    IMAGE_DIR="$SDK/system-images/android-$1/default/armeabi-v7a"
    IMAGE="$IMAGE_DIR/system.img"
    ARCHIVE="$IMAGE_DIR/armeabi-v7a-$1_r0$2.zip"
    shift 3

    if [ ! -f "$IMAGE" ]; then
        if [ -f "$ARCHIVE" ]; then
            echo "fetch-sysroot: verifying $ARCHIVE"
            printf '%s  %s\n' "$IMAGE_SHA1" "$ARCHIVE" | sha1sum -c - >/dev/null
            work=$(mktemp -d)
            WORK+=("$work")
            unzip -q "$ARCHIVE" -d "$work"
            IMAGE=$(find "$work" -name system.img -type f | head -n 1)
            [ -n "$IMAGE" ] || die "system.img not found inside $ARCHIVE"
        else
            SDKMANAGER=$(find_sdkmanager)
            [ -n "$SDKMANAGER" ] || die "sdkmanager not found; install Android cmdline tools"
            echo "fetch-sysroot: installing $IMAGE_PACKAGE"
            # The build server pre-accepts the SDK licence. Local sdkmanager may
            # ask once; feeding "y" keeps an unattended build from hanging. The
            # subshell turns pipefail off because yes exits on SIGPIPE.
            if ! (set +o pipefail; yes | "$SDKMANAGER" --install "$IMAGE_PACKAGE" >/dev/null); then
                die "sdkmanager failed to install $IMAGE_PACKAGE"
            fi
            [ -f "$IMAGE" ] || die "sdkmanager did not create $IMAGE"
        fi
    fi

    if [ -f "$IMAGE_DIR/source.properties" ]; then
        revision=$(sed -n 's/^Pkg\.Revision=//p' "$IMAGE_DIR/source.properties" | tr -d '\r')
        [ "$revision" = "$IMAGE_REVISION" ] ||
            die "unexpected $IMAGE_PACKAGE revision '$revision'; expected $IMAGE_REVISION"
    fi

    mkdir -p "$DEST/bin" "$DEST/lib"
    for entry in "$@"; do
        guest=${entry%%:*}
        relative=${entry#*:}
        target="$DEST/$relative"
        mkdir -p "$(dirname "$target")"
        rm -f "$target"
        echo "fetch-sysroot: $guest -> $relative"
        # debugfs prints prompts on stderr and can exit 0 after a failed dump;
        # the non-empty file is the actual success check.
        "$DEBUGFS" -R "dump $guest $target" "$IMAGE" >/dev/null 2>&1 || true
        [ -s "$target" ] || die "failed to extract $guest from $IMAGE"
    done
}

extract_image 24 7 3454546b4eed2d6c3dd06d47757d6da9f4176033 "${FILES[@]}"
extract_image 22 2 2114ec015dbf3a16cbcb4f63e8a84a1b206a07a1 "${OPENSSL_FILES[@]}"

verify_sysroot || die "extracted files do not match CHECKSUMS.txt"
echo "fetch-sysroot: wrote verified $DEST"
