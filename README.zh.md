[English](README.md) · 中文 · [网站](https://armbat.dev/) · [Discord](https://discord.gg/dSpQ7XamWT)

[![最新版本](https://img.shields.io/github/v/release/dima-xd/armbat?sort=semver&label=release)](https://github.com/dima-xd/armbat/releases/latest)
[![下载量](https://img.shields.io/github/downloads/dima-xd/armbat/total?label=downloads)](https://github.com/dima-xd/armbat/releases)
[![F-Droid](https://img.shields.io/f-droid/v/dev.armbat?label=F-Droid)](https://f-droid.org/packages/dev.armbat/)
[![许可证](https://img.shields.io/badge/license-GPL--3.0-blue)](LICENSE)
[![Android](https://img.shields.io/badge/Android-12%2B%20%C2%B7%20arm64--v8a-3DDC84?logo=android&logoColor=white)](#环境要求)
[![Stars](https://img.shields.io/github/stars/dima-xd/armbat?label=stars)](https://github.com/dima-xd/armbat/stargazers)

# Armbat
<img width="128" height="128" alt="image" src="fastlane/metadata/android/en-US/images/icon.png" />

Armbat 让 32 位 ARM Android 游戏在已经不再支持它们的手机上运行。
导入 APK，点按，开始游戏。无需 root，无需重新打包，也不需要内置第二个 Android。

近几年发布的很多手机已经完全移除了 32 位 ABI：`armeabi-v7a` APK 无法安装，
Play 也会提示游戏与设备不兼容。Armbat 为这些旧游戏包提供运行环境。经过
Armbat 的游戏仍然只是文件夹里的一个文件，可以从任意文件管理器打开；不会
修改游戏，也不会真正安装它。

## 下载

| 版本 | 位置 |
|---|---|
| F-Droid | [f-droid.org/packages/dev.armbat](https://f-droid.org/packages/dev.armbat/) |
| 稳定版 | [releases/latest](https://github.com/dima-xd/armbat/releases/latest) |
| 夜间版 | [releases/tag/nightly](https://github.com/dima-xd/armbat/releases/tag/nightly) |
| 所有版本与更新日志 | [armbat.dev/builds](https://armbat.dev/builds) |

## 功能

- 运行未经修改的 32 位 ARM 游戏包，包括 `armeabi-v7a` 和较旧的 `armeabi`
  (ARMv6)。不翻译 64 位包。
- 分辨率、刷新率、显示缩放、宽屏模式和独立窗口模式可以在全局或单个应用内
  调整。
- 显示缩放包括 ES 2.0+ 的 Sharpen（FidelityFX CAS）、SMAA 和 xBRZ。
- 触摸事件按平台原始方式传递：保留指针 ID、action index、压力和时序，
  因此游戏中的多点触控与仍支持 32 位 ABI 的设备上一致。
- 运动传感器可用。
- 音频通过 OpenSLES 输出。
- 存档、设置和数据包保存在 `/sdcard/armbat/`，可以在首次启动前复制存档，
  也可以随时备份。
- 可以在启动器中选择扩展数据包或缓存压缩包，并由容器放到游戏期望的位置，
  不需要文件管理器
  ([guides/game-data.md](guides/game-data.md))。
- 网络使用宿主机的真实网络栈：支持真实套接字、DNS 和用于局域网发现的多播。
  单个应用可以单独切换为离线模式。
- 带有保护 SDK 且拒绝当前环境的游戏可以按应用单独跳过检查
  ([guides/silence.md](guides/silence.md))。
- 支持使用 360 加固（360 Jiagu）保护的游戏：容器会从 guest 内存中恢复解密后的
  dex 并加载。
- 可以通过 microG 启用 Google Play 服务。microG 是可选的开源替代实现，
  可以按需下载，也可以复用设备上已安装的版本。

## 截图

以下游戏都在完全没有 32 位 ABI 的手机上运行。

| N.O.V.A. 3 | Modern Combat 4 | Angry Birds GO |
|:---:|:---:|:---:|
| ![N.O.V.A. 3](screenshots/nova3.jpg) | ![Modern Combat 4](screenshots/moderncombat4.jpg) | ![Angry Birds GO](screenshots/angrybirdsgo.jpg) |

## 兼容性

游戏均在真实设备上逐一检查，结果汇总在网站上：
[armbat.dev/compatibility](https://armbat.dev/compatibility)。
如果某个游戏可以运行但不在列表中，请使用
[游戏兼容性模板](https://github.com/dima-xd/armbat/issues/new?template=game_compatibility.yml)
提交报告。无法运行的日志和成功运行的报告同样重要。

## 环境要求

- Android 12 (API 31) 或更高版本，`arm64-v8a`。设备本身可以完全没有 32 位
  ABI，这正是本容器存在的场景。
- GPU 驱动支持 EGL 和 GLES 2.0 或更高版本；渲染会转发给宿主驱动。
  图像后处理需要 GLES 2.0 或更高版本。
- 需要授予应用“所有文件访问权限”：游戏库、游戏数据和扩展数据包都位于共享
  存储中。
- 支持 32 位 ARM 游戏包：`armeabi-v7a` 和较旧的 `armeabi` (ARMv6)。

## 安装

1. 从 [F-Droid](https://f-droid.org/packages/dev.armbat/) 安装，或者从
   [releases](https://github.com/dima-xd/armbat/releases/latest) 下载 APK
   并允许从此来源安装。
2. 应用请求时授予“所有文件访问权限”。未授权时游戏库会保持为空。
3. 将游戏 APK 放入 `/sdcard/armbat/`，使用应用内导入，或者从文件管理器打开
   APK；以这种方式打开的 APK 会加入游戏库。
4. 点按游戏库中的游戏。

从文件管理器打开或用底部栏数据导入按钮选择的 `.zip` 会打开数据包放置面板，
而不是作为游戏加入游戏库。

可以在导入卡片上删除游戏包。删除只会移除 `/sdcard/armbat/` 中的 APK，
不会删除存档数据。

## 文件位置

容器把所有内容都放在共享存储中的一个文件夹下：用户存储根目录下的 `armbat`，
大多数设备上是 `/sdcard/armbat`。私有应用目录不合适，因为导入的 APK、存档和
扩展数据包必须能从文件管理器访问。客户机也会把这个文件夹视为自己的
`/sdcard`。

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

导入的游戏包保存为 `<packageName>-<versionName>.apk`，例如
`com.example.game-1.2.3.apk`。导入同一包名的其他版本会删除旧文件，因此游戏库
每个包只保留一份。手动复制到该文件夹中的 APK 也会被识别。

可以在首次启动前放置数据：这些目录会在导入游戏包时创建，也会在客户机请求时
再次创建。OBB 只需复制到 `android/obb/<package>/`，存档复制到 `files/` 或
`external/files/`。

底部栏还提供专门用于这两类文件的数据导入：选择 `.obb` 或 `.zip` 后，容器会把
它放到正确位置，并把 `.obb` 重命名为游戏查找的版本号。`.zip` 可以解包到内部
文件、外部文件、数据文件夹，或按原样放置。详细说明和四种目标位置见
[guides/game-data.md](guides/game-data.md)。

没有“所有文件访问权限”时无法读取该文件夹，游戏库会一直为空，直到授予权限。

## 权限

导入的游戏包不会被安装，因此它的清单不属于任何已安装的包。客户机以容器的
包名运行并向平台查询自己，平台则根据容器自己的清单回答。因此容器清单声明了
ARMv7 时代游戏包所需权限的并集：网络、电话状态、定位、相机、麦克风、
Wi-Fi、蓝牙、存储等。容器未声明的权限无法授予客户机。

启动时不会请求任何权限。客户机离开启动器前，容器会把游戏包声明的权限与自身
清单取交集，去掉已经获得的权限，把剩余的敏感权限合并到一个对话框中请求。
客户机无法自己发起请求：权限对话框属于真实的 activity 和真实的
`ActivityThread`，客户机等待它只会永久卡住。之后客户机自己的
`checkPermission` 调用会看到平台的回答。

只有交集内的权限会进入请求。框架会拒绝包含未声明权限名的批次，并因此拒绝
整个批次，所以容器从未声明的相机权限会连带拒绝旁边的电话状态请求。交集之外
的权限名只会记录一次并保持拒绝，与从未声明它们的包表现一致。

存储权限是例外。在当前版本上，`READ`/`WRITE_EXTERNAL_STORAGE` 会按目标 SDK
受限，对所有应用都回答“拒绝”，这会让旧游戏停留在自己的权限请求界面。容器
本来就需要所有文件访问权限，因为游戏库、数据包和存档都在共享存储上，因此
客户机直接从该授权获得回答，容器也不会请求这两个旧权限名。

## 工作原理

客户机 Java 代码运行在平台的 ART 上。客户机机器码由基于 Dynarmic 的 JIT 从
A32 翻译为 ARM64。没有模拟的 Android 系统，也没有虚拟磁盘：游戏直接与真实的
框架、GPU 驱动和文件系统交互。

- **单一平坦的 4 GiB 地址空间。** 客户机地址是其 32 位偏移，因此 fastmem
  无需翻译指针。
- **真实 bionic 用户空间。** 客户机不使用重新实现的 libc：`runtime/sysroot`
  包含来自官方 `armeabi-v7a` 系统镜像的 linker、libc、libm、libdl 和
  libstdc++，由容器启动它们。
- **系统调用** 通过 `SVC #0`、Linux ARM EABI 按 `r7` 分发。
- **仅在无法复用平台时使用 HLE：** JNI、`AAssetManager`、EGL 和 GLES
  （转发给宿主驱动）、`liblog`、`ANativeWindow`、OpenSLES。导入这些库的
  客户机库会获得按符号名跳入容器的 trampoline。
- **网络** 使用真实宿主套接字、`AF_NETLINK` 接口枚举、`sendmsg`/`recvmsg`、
  `epoll_pwait` 和 DNS 解析辅助模块；应用活动期间会持有多播锁，使局域网发现
  可用。
- **输入** 直接传递 `MotionEvent`：decor view 缩放到客户机表面，框架按指针
  把窗口坐标转换为客户机像素，同时保留 ID、action index、压力和时间。
- **ELF32 加载器** 处理段、`DT_NEEDED`、`dlopen`/`dlsym`、ARM 重定位
  (`R_ARM_RELATIVE`、`ABS32`、`GLOB_DAT`、`JUMP_SLOT`、`PREL31`) 和
  `DT_INIT_ARRAY`。

客户机崩溃时会生成带模块相对偏移的故障报告，因此无需再次运行即可分析崩溃。

## 绕过检查

带有保护 SDK 的游戏包可以按应用设置为不运行该 SDK。开关位于应用设置中
（长按图标 → “设置”）；文件格式、默认规则和限制见
[guides/silence.md](guides/silence.md)。

## 通过 microG 使用 Google 服务

Armbat 不内置 Google Play 服务，但可以通过 microG 启用。microG 是 Google Play
服务的开源实现。在“设置 → 服务 → microG”中，应用会提供下载官方 microG
GmsCore 和 FakeStore APK（版本 `v0.3.19.252432`，总计约 113 MB）。下载只会在
确认对话框中同意后开始，使用 HTTPS，校验固定的 SHA-256 哈希，并把 APK 保存在
容器私有存储中；不会安装到系统分区。

如果设备上已经安装了 microG（和 FakeStore），Armbat 也可以复用该副本。两种
情况下，microG 组件都会以 Google Play 服务和 Play 商店的身份呈现给客户机，
并使用旧游戏所期望的包签名，因此游戏可以使用 microG 提供的 Google Play 服务，
包括 Play Games 服务。启用 microG 时，客户机还会看到设备上的
`com.google.android.gsf` 包，因此检查 Google Services Framework 的旧游戏可以启动。

可以在“设置”的 microG 行中用复选框关闭 microG 而不会删除已下载的文件；点击
该行会打开下载和详情界面。关闭后客户机将不再看到 Google Play 服务、Play 商店和
Google Services Framework。如果应用在 microG 未安装或未启用时请求这些包，启动
错误会替换为在“设置”中安装或启用 microG 的提示。移除操作也会删除已下载的 APK
及其容器数据。

microG 是独立项目（Apache-2.0），不是 Google 官方组件。即使启用 microG，
需要真实 Google 账户、Play Integrity/设备认证、Google Play 付费或服务器端
Google 服务的游戏仍可能无法运行。

## 已知限制

- 仅运行 32 位 ARM 游戏包：`armeabi-v7a` 和 `armeabi` (ARMv6)。`arm64-v8a`
  游戏不需要 Armbat，也不会被翻译。
- 未启用 microG 时没有 Google 服务。启用 microG 后，许多依赖 Google Play
  服务的游戏可以运行，但依赖真实 Google 账户、Play Integrity/设备认证、
  Google 支付或服务器端 Google 检查的游戏仍可能失败。详见上文
  “通过 microG 使用 Google 服务”。
- 部分启动器和引擎仍然无法运行。每个问题都从日志出发调查，而不是按包名做
  特殊兼容处理。
- 宽屏模式仍为实验性功能。

## 构建要求

JDK 21、带 NDK 29.0.13113456 和 CMake 3.31.6 的 Android SDK、Python 3.8+。
NDK 和 build-tools 版本固定在 `app/build.gradle.kts` 中；Gradle 会通过 SDK
找到它们。

## 构建

需要初始化子模块：Dynarmic（fork）、Boost 和 Tracy（可选分析器，debug 构建
默认启用，release 默认禁用）。客户机 bionic sysroot 由官方 Android 7.0 系统
镜像生成，只有首次构建需要下载。

```bash
git clone https://github.com/dima-xd/armbat.git
cd armbat
git submodule update --init
runtime/sysroot/tools/fetch-sysroot.sh   # Windows: pwsh runtime/sysroot/tools/fetch-sysroot.ps1

./gradlew :app:assembleRelease
```

APK 输出到 `app/build/outputs/apk/release/app-release.apk`。修改
`app/build.gradle.kts` 中的 `versionCode`/`versionName` 即可；运行时会在首行
日志中报告相同版本号，C++ 中没有第二份副本。

### 命令行构建

自测套件交叉编译后在设备上运行：

```bash
export ANDROID_NDK_ROOT=<sdk>/ndk/29.0.13113456
export ARMBAT_NINJA=<sdk>/cmake/3.31.6/bin/ninja
cmake --preset arm64
cmake --build --preset arm64
```

二进制文件生成在 `build/arm64/tests/`。测试套件及其夹具（客户机库、测试 APK、
libc++）不包含在 APK 构建中。如需应用内 `Native.runSelfTest` 入口，请使用
`-DARMBAT_SELFTEST_IN_APK=ON` 配置。

## 仓库结构

```
app/                  Kotlin/Compose 界面，以及管理窗口、EGL 表面、输入和方向的启动器
platform/             为客户端编译并 dex 化的 android.app.NativeActivity
runtime/
  include/armbat/     公共头文件：arena、A32Machine、loader、reports
  src/armbat/         运行时版本
  src/bionic/         启动栈和 kuser 辅助页
  src/cpu/            arena 与 Dynarmic 封装
  src/debug/          调试服务器与诊断
  src/heap/           客户机 malloc/free/calloc/realloc
  src/hle/            平台导入的宿主实现
  src/kernel/         Linux ARM 系统调用与客户机内存
  src/loader/         ELF32：段、动态段、重定位、dlopen
  src/jni/            JNI 桥与面向 Java 的入口
  src/runtime/        容器、线程、watchdog、崩溃处理
  src/selftest/       JIT 与加载器测试
  sysroot/            sysroot 生成器、校验和与许可证；二进制文件按需生成
tests/guest/          ARMv7 测试程序、原生测试库、基线
tools/                生成器、日志分析、APK 打包
third_party/          dynarmic、boost 和 tracy 子模块
```

## Dynarmic fork

JIT 修复（运行边界处的 FPSR、整寄存器 `VLD1`/`VST1`、`VADDHN` 等）保存在
`https://github.com/dima-xd/dynarmic` 的提交中，并通过 `third_party/dynarmic`
子模块引入。

## 客户机 sysroot 来源

`runtime/sysroot` 不包含二进制文件。`runtime/sysroot/tools/fetch-sysroot.sh`
通过 Android SDK manager 安装官方 Android 7.0 `armeabi-v7a` 系统镜像
`system-images;android-24;default;armeabi-v7a`，校验其为 revision 7
（包 `armeabi-v7a-24_r07.zip`，SHA-1
`3454546b4eed2d6c3dd06d47757d6da9f4176033`），并使用 `debugfs` 提取
`linker`、`libc`、`libm`、`libdl`、`libc++`、`libstdc++`、`libz` 和
`libcutils`。`libcrypto` 和 `libssl` 以相同方式来自 Android 5.1 镜像
（`system-images;android-22;default;armeabi-v7a`，包
`armeabi-v7a-22_r02.zip`，SHA-1 `2114ec015dbf3a16cbcb4f63e8a84a1b206a07a1`）。
`runtime/sysroot/CHECKSUMS.txt` 固定了每个提取文件的校验和，因此如果 Google
发布不同镜像，脚本会失败。F-Droid 配方在 `prebuild` 中运行同一脚本；本地构建
只需运行一次。`libcrypto` 和 `libssl` 是 OpenSSL 1.0.1j，采用 OpenSSL 和
SSLeay 许可证，其余部分为 Apache-2.0 的 AOSP；见 `NOTICE`。

下一步计划是从 AOSP 源码为 `armeabi-v7a` API 24 构建这些库。在此之前，固定
版本的官方镜像就是唯一来源，仓库中的任何二进制文件都不会来自其他地方。

## 支持

Armbat 在业余时间开发。如果它对你有帮助：

- 月度订阅：[boosty.to/dev.armbat](https://boosty.to/dev.armbat)
- 一次性捐赠：[dalink.to/dimaxddd](https://dalink.to/dimaxddd)
- 其他支持方式：[abuchi.lol/support](https://abuchi.lol/support)

## 社区

- 网站：[armbat.dev](https://armbat.dev/)
- Discord：[discord.gg/dSpQ7XamWT](https://discord.gg/dSpQ7XamWT)
- Bug 与游戏报告：[issues](https://github.com/dima-xd/armbat/issues)

游戏运行失败时，请附上 `/sdcard/armbat/logs/` 中的日志。日志已经包含模块相对
偏移，无需精确的 APK 即可分析。

## 历史

<a href="https://www.star-history.com/?repos=dima-xd%2Farmbat&type=date&legend=top-left">
 <picture>
   <source media="(prefers-color-scheme: dark)" srcset="https://api.star-history.com/chart?repos=dima-xd/armbat&type=date&theme=dark&legend=top-left" />
   <source media="(prefers-color-scheme: light)" srcset="https://api.star-history.com/chart?repos=dima-xd/armbat&type=date&legend=top-left" />
   <img alt="Star History Chart" src="https://api.star-history.com/chart?repos=dima-xd/armbat&type=date&legend=top-left" />
 </picture>
</a>

## 许可证

Armbat 采用 GNU 通用公共许可证第 3 版或更高版本（GPL-3.0-or-later）；见
`LICENSE`。

捆绑组件保留各自的许可证：Dynarmic 为 0BSD，Boost 来自 `Vita3K/ext-boost`
（BSL-1.0），Tracy 为 BSD-3-Clause；生成的 `runtime/sysroot` 为 AOSP bionic
（Apache-2.0）和 OpenSSL（OpenSSL 与 SSLeay 许可证），逐字节复制自 Android 7.0
和 5.1 的 `armeabi-v7a` 系统镜像。其余子模块固定在指定提交；`NOTICE` 列出了
它们。用户按需下载的 microG 是独立的 Apache-2.0 组件，不包含在 APK 中。
