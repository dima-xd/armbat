# Bionic sysroot (armeabi-v7a)

Unmodified 32-bit Android 7.0 (API 24) bionic binaries, ready to be consumed by
a container or emulator that runs ARMv7 Android applications on a 64-bit host
without a 32-bit ABI of its own.

Everything here comes from the official emulator system image
`system-images;android-24;default;armeabi-v7a`, package
`armeabi-v7a-24_r07.zip` (SHA-1 `3454546b4eed2d6c3dd06d47757d6da9f4176033`).
Nothing is patched: the whole point is that the guest sees exactly the ABI a
real ARMv7 Android 7 device exposes, so games and their third-party libraries
behave the way their authors tested them.

Provenance: `system.img` (ext4) from the image above, read with `debugfs`.
The image's root is `/system`, so the files were copied byte for byte from
`/bin/linker` and `/lib/*.so` inside it.

| path              | size    | SHA-1                                      |
| ----------------- | ------- | ------------------------------------------ |
| bin/linker        | 621708  | b094180f0c4ab5954b8616e71ae8cacefb52bd01   |
| lib/libc.so       | 771876  | 038735463e1f23a09f4d10814725cb02030f7a08   |
| lib/libm.so       | 132780  | 22ddfde99b556d7bc7cb8d3990250a1788f0b23d   |
| lib/libdl.so      | 13708   | 310fa4556fdf1b9b4be5c6109a50862e054b52f0   |
| lib/libstdc++.so  | 22116   | 98e3cb00f6db42fc4065d73d52af60ca337b4014   |
| lib/libz.so       | 91796   | 35ccef969e2ead8af10d3e632efd7256cfeac7e9   |
| lib/libc++.so     | 575132  | 89cfa71758288a9071ac91297c5d0ddc7ae8ba44   |
| lib/libcutils.so  | 100412  | 5dfa1df69145fb849c128af95f12e9fa554c54b8   |

`CHECKSUMS.txt` repeats the same values in a machine-readable form. The fetch
script verifies every file against it and refuses to use a different image.

## Why these files

* `linker` relocates itself and everything else, and owns the namespace and
  `dlopen`/`dlsym` semantics. A container boots it the way the kernel does: a
  mapped `ET_DYN` image plus an initial stack holding `argc/argv/envp/auxv`,
  then `_start` with the stack pointer in `r0`.
* `libc.so` brings TLS, errno, stdio, pthreads, the dynamic loader glue and the
  ARM EABI helpers, so the container does not have to emulate any of it.
* `libm.so`, `libdl.so`, `libstdc++.so` and `libz.so` are the libraries that the
  linker and the C++ runtime expect to find by name.
* `libc++.so` is the AOSP C++ runtime; `libcutils.so` is the small utility
  library that older games and vendor launchers list in `DT_NEEDED` even when
  they import nothing from it (Capcom's `libbio4af.so` is one). Without the
  name the linker refuses to load the launcher, so both are part of the
  sysroot rather than container shims: they are real AOSP code and run on the
  guest libc as they do on a device.

## Usage

Consumers embed these binaries into their own runtime at build time (for
example by turning each file into a byte array and copying it into guest memory
on first launch), so nothing has to be shipped as an external file. Keep the
directory layout as is: `bin/linker` plus `lib/*.so`.

## Regenerating

`tools/fetch-sysroot.sh` installs the pinned system image through the Android
SDK manager, checks that it is revision 7, extracts `system.img` and pulls these
files out of it with `debugfs`. It verifies the result against `CHECKSUMS.txt`
and fails if Google ships a different image.

```bash
runtime/sysroot/tools/fetch-sysroot.sh
```

On Windows the same script runs through WSL:

```powershell
pwsh runtime/sysroot/tools/fetch-sysroot.ps1
```

`armeabi-v7a/` is generated and ignored by git; only the script, checksums and
license are tracked. If a checksum genuinely has to change, update
`CHECKSUMS.txt` in the same commit and explain why.

## License

All binaries are from AOSP and are licensed under the Apache License, Version
2.0. See [`NOTICE`](NOTICE).
