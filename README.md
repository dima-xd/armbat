English · [中文](README.zh.md) · [Website](https://armbat.dev/) · [Discord](https://discord.gg/dSpQ7XamWT)

[![Latest release](https://img.shields.io/github/v/release/dima-xd/armbat?sort=semver&label=release)](https://github.com/dima-xd/armbat/releases/latest)
[![Downloads](https://img.shields.io/github/downloads/dima-xd/armbat/total?label=downloads)](https://github.com/dima-xd/armbat/releases)
[![F-Droid](https://img.shields.io/f-droid/v/dev.armbat?label=F-Droid)](https://f-droid.org/packages/dev.armbat/)
[![License](https://img.shields.io/badge/license-GPL--3.0-blue)](LICENSE)
[![Android](https://img.shields.io/badge/Android-12%2B%20%C2%B7%20arm64--v8a-3DDC84?logo=android&logoColor=white)](#requirements)
[![Stars](https://img.shields.io/github/stars/dima-xd/armbat?label=stars)](https://github.com/dima-xd/armbat/stargazers)

# Armbat
<img width="128" height="128" alt="image" src="fastlane/metadata/android/en-US/images/icon.png" />

Armbat runs 32-bit ARM Android games on phones that no longer support them.
Import an APK, tap it, play. No root, no repackaging, no second Android inside.

Plenty of phones sold in the last few years have dropped the 32-bit ABI
completely: an `armeabi-v7a` APK refuses to install, and Play says the game is not
compatible with your device. Armbat gives those archives somewhere to run. A game
that goes through it stays a file in a folder you can open from any file manager;
nothing is patched and nothing is installed.

## Download

| Build | Where |
|---|---|
| F-Droid | [f-droid.org/packages/dev.armbat](https://f-droid.org/packages/dev.armbat/) |
| Stable | [releases/latest](https://github.com/dima-xd/armbat/releases/latest) |
| Nightly | [releases/tag/nightly](https://github.com/dima-xd/armbat/releases/tag/nightly) |
| Every build and changelog | [armbat.dev/builds](https://armbat.dev/builds) |

## What it does

- Runs unmodified 32-bit ARM archives, `armeabi-v7a` and the older `armeabi`
  (ARMv6). 64-bit packages are not translated.
- Resolution, refresh rate, display scaling, widescreen mode and own-window mode
  can be adjusted globally or per app.
- Display scaling includes Sharpen (FidelityFX CAS), SMAA and xBRZ on ES 2.0+.
- Touch reaches the guest as the platform delivered it: pointer ids, action index,
  pressure and timing are preserved, so multitouch in a game behaves as it does on
  a device that still has 32-bit support.
- Motion sensors work.
- Audio goes through OpenSLES.
- Saves, settings and expansion files live in `/sdcard/armbat/`, so a save can be
  copied in before the first launch and backed up later.
- An expansion file or a cache archive is picked in the launcher and placed where
  the game looks for it, without a file manager
  ([guides/game-data.md](guides/game-data.md)).
- Network access uses the host network stack: real sockets, DNS and multicast LAN
  discovery work. A single app can be switched offline independently.
- A game that ships a protection SDK and refuses its own environment can be told
  to skip it, per app ([guides/silence.md](guides/silence.md)).
- Games protected with 360 Jiagu are supported: the decrypted dex payload is
  recovered from guest memory and loaded by the container.
- Google Play services can be enabled through microG, an optional open-source
  replacement downloaded on request or reused from the device.

## Screenshots

All of these run on a phone with no 32-bit ABI at all.

| N.O.V.A. 3 | Modern Combat 4 | Angry Birds GO |
|:---:|:---:|:---:|
| ![N.O.V.A. 3](screenshots/nova3.jpg) | ![Modern Combat 4](screenshots/moderncombat4.jpg) | ![Angry Birds GO](screenshots/angrybirdsgo.jpg) |

## Compatibility

Games are checked one at a time on real hardware, and the reports are collected on
the site: [armbat.dev/compatibility](https://armbat.dev/compatibility).
If something runs for you and is missing from that list, add a report with the
[game compatibility template](https://github.com/dima-xd/armbat/issues/new?template=game_compatibility.yml).
A log from a game that fails is just as useful as one from a game that works.

## Requirements

- Android 12 (API 31) or newer on `arm64-v8a`. The device may have no 32-bit ABI
  at all; that is the case the container exists for.
- A GPU whose driver exposes EGL and GLES 2.0 or newer; rendering is forwarded to
  the host driver. Image post-processing requires GLES 2.0 or newer.
- "All files access" granted to the app: the library, a game's data and its
  expansion files live under shared storage.
- 32-bit ARM archives are supported: `armeabi-v7a` and the older `armeabi`
  (ARMv6).

## Install

1. Install from [F-Droid](https://f-droid.org/packages/dev.armbat/), or download
   the APK from [releases](https://github.com/dima-xd/armbat/releases/latest) and
   install it, allowing installs from this source.
2. Grant "All files access" when the app asks. Without the grant the library stays
   empty.
3. Put a game APK into `/sdcard/armbat/`, use Import in the app, or open the APK
   from a file manager; an APK opened this way is added to the library.
4. Tap the game in the library.

A `.zip` opened from a file manager or picked with the dock's data-import button
opens the placement panel for expansion files and cache archives instead of being
added as a game.

An archive can be deleted from the same card it was imported from. Deleting it
removes the APK from `/sdcard/armbat/`, not the save data.

## Where files live

The container keeps everything under one folder on shared storage: `armbat` in
the root of the user storage, `/sdcard/armbat` on most devices. A private app
directory would not do, because imported APKs, saves and expansion files have to
be reachable from a file manager. The same folder is what the guest sees as its
own `/sdcard`.

```
/sdcard/armbat/
  logs/                            runtime and guest log files
  <package>-<version>.apk          imported archives
  silence/<package>                entries for Bypass checks
  android/data/<package>/
    files/                         Context.getFilesDir()
    cache/                         Context.getCacheDir()
    databases/                     SQLite databases
    shared_prefs/                  SharedPreferences
    external/files/                Context.getExternalFilesDir()
    external/cache/                Context.getExternalCacheDir()
  android/obb/<package>/           expansion files, main.*.obb and patch.*.obb
```

An imported archive is stored as `<packageName>-<versionName>.apk`, for example
`com.example.game-1.2.3.apk`. Importing another version of the same package
deletes the previous file, so the library keeps one copy per package. An APK
copied into the folder by hand is picked up as well.

Data can be put in place before the first launch: these directories are created
when the archive is imported, and again whenever the guest asks for one. An obb
only has to be copied into `android/obb/<package>/`, a save into `files/` or
`external/files/`.

The dock has a second import for exactly those two files: an `.obb` or a `.zip`
picked there is placed by the container itself, and the `.obb` is renamed to the
version code the game will look up. A `.zip` can be unpacked into internal files,
external files, the data folder, or as packed. Details and the four destinations
are in [guides/game-data.md](guides/game-data.md).

Without "all files access" the folder cannot be read and the library stays empty
until the grant is given.

## Permissions

An imported archive is never installed, so its manifest does not belong to any
installed package. The guest runs under the container's package name and asks the
platform about itself, and the answer comes from the container's own manifest.
That is why the manifest declares the union of what ARMv7-era archives ask for:
network, phone state, location, camera, microphone, Wi-Fi, Bluetooth, storage and
the rest. A permission the container does not declare cannot be granted to a
guest at all.

Nothing is asked at startup. Before a guest leaves the launcher, the container
intersects the archive's permissions with its own, drops the ones it already
holds, and requests the dangerous remainder in one dialog. The guest cannot ask
for itself: a permission dialog belongs to a real activity and a real
`ActivityThread`, so a guest waiting for one would wait forever. Afterwards the
guest's own `checkPermission` calls see the platform's answer.

Only the intersection goes into the request. The framework refuses a batch that
contains a name the package does not declare, and refuses the whole batch with
it, so a camera permission the container never declared would silently deny the
phone-state request next to it. Names outside the intersection are logged once
and stay denied, exactly as for a package that never declared them.

Storage is the exception. `READ`/`WRITE_EXTERNAL_STORAGE` are capped by target SDK
on current releases and are answered "denied" to every application, which stops
an old archive at its own permission screen. The container needs all files access
anyway, because the library, a game's data and its expansion files live on shared
storage, so the guest is answered from that grant and the two legacy names are
not requested at all.

## How it works

Guest Java code runs on the platform's ART. Guest machine code is translated from
A32 to ARM64 by a JIT built on Dynarmic. There is no emulated Android and no
virtual disk: the game talks to the real framework, the real GPU driver and the
real filesystem.

- **One flat 4 GiB arena.** A guest address is a 32-bit offset into it, so
  fastmem works without translating pointers.
- **Real bionic userland.** The guest is not run against a re-implementation of
  libc: `runtime/sysroot` carries the linker, libc, libm, libdl and libstdc++ from
  an official `armeabi-v7a` system image, and the container boots them.
- **Syscalls** go through `SVC #0`, Linux ARM EABI, dispatch by `r7`.
- **HLE only where the platform cannot be reused:** JNI, `AAssetManager`, EGL and
  GLES (forwarded to the host driver), `liblog`, `ANativeWindow`, OpenSLES.
  Guest libraries importing them get trampolines that trap into the container by
  symbol name.
- **Networking** uses real host sockets, `AF_NETLINK` interface enumeration,
  `sendmsg`/`recvmsg`, `epoll_pwait`, and a DNS resolver helper; multicast locks
  are held while an app is active so LAN discovery works.
- **Input** is a `MotionEvent` pass-through: the decor view is scaled to the
  guest surface, and the framework translates window to guest pixels per pointer,
  keeping id, action index, pressure and time.
- **ELF32 loader** handles segments, `DT_NEEDED`, `dlopen`/`dlsym`, ARM
  relocations (`R_ARM_RELATIVE`, `ABS32`, `GLOB_DAT`, `JUMP_SLOT`, `PREL31`) and
  `DT_INIT_ARRAY`.

A guest that dies leaves a fault report with module-relative offsets, so a crash
can be read without a second run.

## Bypass checks

An archive that ships a protection SDK can be told to leave it alone, per app.
The switch is in the app's settings (long-press the icon → Settings); the file
format, the shipped defaults and the limits are described in
[guides/silence.md](guides/silence.md).

## Google services with microG

Google Play services are not bundled with Armbat, but they can be enabled through
microG, an open-source implementation of Google Play services. In Settings →
Services → microG the app offers to download the official microG GmsCore and
FakeStore APKs (release `v0.3.19.252432`, about 113 MB in total). The download
starts only after a confirmation dialog, uses HTTPS, verifies pinned SHA-256
hashes, and keeps the APKs in the container's private storage; they are not
installed into the system.

If microG (and FakeStore) is already installed on the device, Armbat can use that
copy instead. In both cases the microG components are presented to the guest as
Google Play services and the Play Store, with the package signatures old games
expect, so applications can use microG's Google Play services, including the Play
Games service. While microG is active, guests also see the device's
`com.google.android.gsf` package so older games that check for Google Services
Framework can start.

microG can be switched off from the checkbox on the microG row in Settings
without deleting downloaded files; tapping the row opens the download and
details screen. Guest apps then stop seeing Google Play services, the Play Store
and Google Services Framework. If an app requests those packages while microG is
not installed or enabled, the launch error is replaced with a hint to install or
enable microG in Settings. Remove also deletes the downloaded APKs and their
container data.

microG is an independent project (Apache-2.0), not an official Google stack.
Games that require a real Google account, Play Integrity/attestation, paid Google
Play billing, or other server-side Google services can still fail even with
microG enabled.

## Known limitations

- 32-bit ARM archives run: `armeabi-v7a` and `armeabi` (ARMv6). `arm64-v8a`
  games do not need Armbat and are not translated.
- Without microG there are no Google services. With microG many games that need
  Google Play services work, but games that depend on official Google accounts,
  Play Integrity/attestation, Google billing or server-side Google checks may
  still fail. See [Google services with microG](#google-services-with-microg).
- Some launchers and engines still fail. Each one is investigated from a log
  rather than worked around per package.
- Widescreen mode is experimental.

## Build requirements

JDK 21, Android SDK with NDK 29.0.13113456 and CMake 3.31.6, Python 3.8+. NDK and
build-tools versions are pinned in `app/build.gradle.kts`; Gradle finds them
through the SDK.

## Build

Submodules are required: Dynarmic (a fork), Boost, and Tracy (an optional
profiler compiled into debug builds by default and disabled in release builds).
The guest bionic sysroot is generated from the official Android 7.0 system image,
so only the first build pays for the download.

```bash
git clone https://github.com/dima-xd/armbat.git
cd armbat
git submodule update --init
runtime/sysroot/tools/fetch-sysroot.sh   # Windows: pwsh runtime/sysroot/tools/fetch-sysroot.ps1

./gradlew :app:assembleRelease
```

The APK is written to `app/build/outputs/apk/release/app-release.apk`. Set
`versionCode`/`versionName` in `app/build.gradle.kts`; the runtime reports the
same number in its first log line, there is no second copy in C++.

### CLI build

The self-test suites are cross-compiled and meant to run on the device:

```bash
export ANDROID_NDK_ROOT=<sdk>/ndk/29.0.13113456
export ARMBAT_NINJA=<sdk>/cmake/3.31.6/bin/ninja
cmake --preset arm64
cmake --build --preset arm64
```

The binaries land in `build/arm64/tests/`. The suites and their fixtures (guest
libraries, test APKs, libc++) are not part of the APK build. To get the in-app
`Native.runSelfTest` entry point, configure with `-DARMBAT_SELFTEST_IN_APK=ON`.

## Repository layout

```
app/                  Kotlin/Compose UI and the launcher that owns the window,
                      EGL surface, input and orientation
platform/             android.app.NativeActivity compiled and dexed for the guest
runtime/
  include/armbat/     public headers: arena, A32Machine, loader, reports
  src/armbat/         runtime version
  src/bionic/         start-up stack and the kuser helper page
  src/cpu/            arena and the Dynarmic wrapper
  src/debug/          debug server and diagnostics
  src/heap/           guest malloc/free/calloc/realloc
  src/hle/            host implementations of platform imports
  src/kernel/         Linux ARM syscalls and guest memory
  src/loader/         ELF32: segments, dynamic section, relocations, dlopen
  src/jni/            JNI bridge and the Java-facing entry points
  src/runtime/        container, threads, watchdog, crash handler
  src/selftest/       JIT and loader suites
  sysroot/            sysroot generator, checksums and license; the binaries are generated
tests/guest/          ARMv7 test program, native test libraries, baseline
tools/                generators, log analysis, APK packaging
third_party/          dynarmic, boost and tracy submodules
```

## Dynarmic fork

The JIT fixes (FPSR at run boundaries, whole-register `VLD1`/`VST1`, `VADDHN`,
and others) live as commits in `https://github.com/dima-xd/dynarmic`, pulled in as
the `third_party/dynarmic` submodule.

## Guest sysroot provenance

`runtime/sysroot` contains no binaries. `runtime/sysroot/tools/fetch-sysroot.sh`
installs the official Android 7.0 `armeabi-v7a` system image
`system-images;android-24;default;armeabi-v7a` through the Android SDK manager,
checks that it is revision 7 (package `armeabi-v7a-24_r07.zip`, SHA-1
`3454546b4eed2d6c3dd06d47757d6da9f4176033`), and extracts `linker`, `libc`,
`libm`, `libdl`, `libc++`, `libstdc++`, `libz` and `libcutils` with `debugfs`.
`libcrypto` and `libssl` come from the Android 5.1 image the same way
(`system-images;android-22;default;armeabi-v7a`, package
`armeabi-v7a-22_r02.zip`, SHA-1 `2114ec015dbf3a16cbcb4f63e8a84a1b206a07a1`).
`runtime/sysroot/CHECKSUMS.txt` pins every extracted file, so the script fails
if Google ships a different image. The F-Droid recipe runs the same script in
`prebuild`; a local build runs it once. `libcrypto` and `libssl` are OpenSSL
1.0.1j under the OpenSSL and SSLeay licenses, the rest is AOSP under Apache-2.0;
see `NOTICE`.

Building these libraries from AOSP sources for `armeabi-v7a` API 24 is the
planned next step. Until then the pinned official image is the source of truth,
and no binary in this repository comes from anywhere else.

## Support

Armbat is developed in spare time. If it is useful to you:

- Monthly subscription: [boosty.to/dev.armbat](https://boosty.to/dev.armbat)
- One-time donation: [dalink.to/dimaxddd](https://dalink.to/dimaxddd)
- Other ways to support: [abuchi.lol/support](https://abuchi.lol/support)

## Community

- Website: [armbat.dev](https://armbat.dev/)
- Discord: [discord.gg/dSpQ7XamWT](https://discord.gg/dSpQ7XamWT)
- Bugs and game reports: [issues](https://github.com/dima-xd/armbat/issues)

When a game fails, attach the log from `/sdcard/armbat/logs/`. It already contains
module-relative offsets, so it can be read without the exact APK.

## Star History

<a href="https://www.star-history.com/?repos=dima-xd%2Farmbat&type=date&legend=top-left">
 <picture>
   <source media="(prefers-color-scheme: dark)" srcset="https://api.star-history.com/chart?repos=dima-xd/armbat&type=date&theme=dark&legend=top-left" />
   <source media="(prefers-color-scheme: light)" srcset="https://api.star-history.com/chart?repos=dima-xd/armbat&type=date&legend=top-left" />
   <img alt="Star History Chart" src="https://api.star-history.com/chart?repos=dima-xd/armbat&type=date&legend=top-left" />
 </picture>
</a>

## License

Armbat is licensed under the GNU General Public License, version 3 or later
(GPL-3.0-or-later); see `LICENSE`.

Bundled components keep their own terms: Dynarmic is 0BSD, Boost comes from
`Vita3K/ext-boost` (BSL-1.0), Tracy is BSD-3-Clause, and the generated
`runtime/sysroot` is AOSP bionic (Apache-2.0) and OpenSSL (OpenSSL and SSLeay
licenses), copied byte for byte from the Android 7.0 and 5.1 `armeabi-v7a` system
images. The remaining submodules are pinned to commits; `NOTICE` lists them.
microG, when downloaded by the user, is a separate Apache-2.0 component not
bundled in the APK.
