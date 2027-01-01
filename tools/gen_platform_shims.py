#!/usr/bin/env python3
"""Generates the guest platform shim libraries.

A 32-bit game links against the Android platform libraries (libEGL, libGLESv2,
libandroid, liblog, libOpenSLES, ...). The container does not run the device's
real implementations of those APIs: it implements them on the host side, in the
HLE registry. The guest still has to *load* something called libEGL.so, and the
linker still has to resolve every symbol the game imports.

So each shim library exports exactly the API surface of its Android 7 (API 24)
counterpart and contains one tiny trampoline per symbol:

    name:
        adr r12, 1f      @ address of the symbol name
        svc #0xFFFE      @ "dispatch the HLE function named in r12"
        bx lr
    1:  .asciz "name"

Nothing is hard-coded per game or per SDK: the symbol list comes from the NDK's
own API-24 stub library for that platform library, which is the same list a real
device exposes. Two exceptions have no NDK stub: the runtime image (libart.so /
libdvm.so), whose symbol list is the JNI invocation API, and the vendor image
(libtsec_wrapper.so), whose symbol list is the Tegra streaming API. A name the
container does not implement yet resolves and returns zero, and logs itself once.

Exported objects (the SL_IID_* interface identifiers) become pointers to a
unique descriptor: a magic word, a pointer to the symbol's own name, and two
spare words. A non-null token whose identity is the only thing that matters on
a device becomes something the container can name, which is how OpenSL ES
interface lookups are answered without a table of load-address-dependent
values.

Usage:
  gen_platform_shims.py --ndk <ndk> --out <dir> [--api 24] [library ...]
"""

from __future__ import annotations

import argparse
import os
import re
import struct
import subprocess
import sys
import xml.etree.ElementTree as ET

REGISTRY_PATH = os.path.join(os.path.dirname(os.path.abspath(__file__)), "gl.xml")

SHT_DYNSYM = 11
STB_GLOBAL = 1
STB_WEAK = 2
STB_GNU_UNIQUE = 10
STT_OBJECT = 1
STT_FUNC = 2
STT_GNU_IFUNC = 10
STT_TLS = 6

# Libraries every Android 7 armeabi-v7a device exposes that games actually link
# against. The list is deliberately the platform's, not any one game's.
DEFAULT_LIBRARIES = [
    "libEGL",
    "libGLESv1_CM",
    "libGLESv2",
    # A separate file on the device, not an alias the loader follows: an engine
    # whose DT_NEEDED names libGLESv3.so fails to load on a container that only
    # answers the v2 name (Trap Team's libtfbGame_android.so does exactly that).
    "libGLESv3",
    "libandroid",
    "libjnigraphics",
    "liblog",
    "libOpenSLES",
]

# The runtime image does not exist in the NDK stubs, but it is the platform's
# own API surface: a game that wants to reach the running JavaVM opens libart.so
# (or libdvm.so on a Dalvik image) by name and looks up the invocation entry
# points. Both names are provided, since a build that cannot read
# ro.build.version.sdk cannot tell which one a device would carry.
JNI_INVOCATION_API = [
    "JNI_CreateJavaVM",
    "JNI_GetCreatedJavaVMs",
    "JNI_GetDefaultJavaVMInitArgs",
]

# NVIDIA's TSec streaming wrapper lives in the Tegra platform image, not in
# AOSP, so an NDK stub for it does not exist. Shield builds of a game still
# list it in DT_NEEDED, which makes the loader fail with "library not found"
# before any code runs -- even when the imports are unused, as they are in
# Metal Gear Rising's libubtlauncher.so. Answering the name keeps the platform
# surface complete without inventing behaviour for the calls themselves.
TSEC_STREAMING_API = [
    "TSecInitStream",
    "TSecCloseStream",
    "TSecMemWrite",
    "TSecOpenChannel",
    "TSecCloseChannel",
    "TSecMemAlloc",
    "TSecWriteToStreamReloc",
    "TSecStreamWait",
    "TSecWriteToStream",
    "TSecMemFree",
    "TSecStopStreamingAndFlush",
    "TSecStartStreaming",
]
FIXED_API = {
    "libart": JNI_INVOCATION_API,
    "libdvm": JNI_INVOCATION_API,
    "libtsec_wrapper": TSEC_STREAMING_API,
    # AOSP libutils is only listed in DT_NEEDED by libsonivox, which imports
    # no symbols from it; its __android_log_print binding comes via liblog.
    "libutils": [],
    # AOSP API 24 exports the OAT header version string from libart-compiler.
    "libart-compiler": [],
}

# Exported data symbols whose real value is a literal object, not a handle.
# libart-compiler's OatHeader::kOatVersion is the string read by atoi().
FIXED_STRING_OBJECTS = {
    "libart-compiler": {
        "_ZN3art9OatHeader11kOatVersionE": "079",
    },
}
FORCE_NEEDED = {"libutils": ["liblog"]}

# The NDK ships one libGLESv2 stub per API level and it carries the GLES 2.0
# surface only. A device's libGLESv2.so exports the GLES 3.x core and extension
# entry points from the same library, and engines resolve them through dlsym.
# The official Khronos registry supplies the complete GLES surface so the shim
# and the HLE generator cannot disagree about which names exist.
def read_registry_declarations(api: str) -> list[str]:
    """Returns every command the Khronos registry lists for a GLES API."""
    try:
        root = ET.parse(REGISTRY_PATH).getroot()
    except (OSError, ET.ParseError) as error:
        raise SystemExit(f"{REGISTRY_PATH}: cannot read GL registry: {error}")
    names: list[str] = []
    seen: set[str] = set()

    def collect(nodes: list[ET.Element]) -> None:
        for node in nodes:
            name = node.get("name")
            if name and name.startswith("gl") and name not in seen:
                seen.add(name)
                names.append(name)

    for feature in root.findall("feature"):
        if feature.get("api") == api:
            for require in feature.findall("require"):
                collect(require.findall("command"))
    for extension in root.findall("extensions/extension"):
        if api in (extension.get("supported") or "").split("|"):
            for require in extension.findall("require"):
                if require.get("api") in (None, api):
                    collect(require.findall("command"))
    if not names:
        raise SystemExit(f"{REGISTRY_PATH}: no {api} declarations found")
    return names


def read_dynsym(path: str) -> list[tuple[str, int]]:
    """Returns (name, {FUNC, OBJECT}) for every exported dynamic symbol."""
    with open(path, "rb") as handle:
        data = handle.read()
    if data[:4] != b"\x7fELF" or data[4] != 1 or data[5] != 1:
        raise SystemExit(f"{path}: not a little-endian ELF32 file")

    (e_shoff,) = struct.unpack_from("<I", data, 0x20)
    (e_shentsize, e_shnum, e_shstrndx) = struct.unpack_from("<HHH", data, 0x2E)

    sections = []
    for index in range(e_shnum):
        base = e_shoff + index * e_shentsize
        sections.append(struct.unpack_from("<IIIIIIIIII", data, base))

    def section_name(offset: int) -> str:
        header = sections[e_shstrndx]
        start = header[4] + offset
        end = data.index(b"\0", start)
        return data[start:end].decode("ascii", "replace")

    symbols: list[tuple[str, int]] = []
    seen: set[str] = set()
    for header in sections:
        if header[1] != SHT_DYNSYM:
            continue
        strtab = sections[header[6]]
        entries = header[5] // 16
        for index in range(entries):
            base = header[4] + index * 16
            st_name, _value, _size, st_info, st_other, st_shndx = struct.unpack_from(
                "<IIIBBH", data, base
            )
            if st_shndx == 0 or st_name == 0:
                continue
            bind = st_info >> 4
            kind = st_info & 0x0F
            if bind not in (STB_GLOBAL, STB_WEAK, STB_GNU_UNIQUE):
                continue
            if (st_other & 0x03) not in (0, 3):
                continue
            if kind in (STT_TLS, STT_GNU_IFUNC):
                continue
            if kind not in (STT_FUNC, STT_OBJECT):
                continue
            start = strtab[4] + st_name
            end = data.index(b"\0", start)
            name = data[start:end].decode("ascii", "replace")
            if not name or name in seen:
                continue
            seen.add(name)
            symbols.append((name, kind))
    return symbols


def emit_assembly(library: str, symbols: list[tuple[str, int]]) -> str:
    lines = [
        f"@ Generated by tools/gen_platform_shims.py for {library}. Do not edit.",
        f"@ Every entry point traps into Armbat's HLE registry by name.",
        "\t.syntax unified",
        "\t.arm",
        "",
    ]
    objects = []
    string_objects = FIXED_STRING_OBJECTS.get(library, {})
    for name, kind in symbols:
        if kind == STT_FUNC:
            lines += [
                "\t.text",
                f"\t.global {name}",
                f"\t.type {name}, %function",
                f"{name}:",
                "\tadr r12, 1f",
                "\tsvc #0xFFFE",
                "\tbx lr",
                "1:",
                f'\t.asciz "{name}"',
                "\t.align 2",
                "",
            ]
        elif name in string_objects:
            value = string_objects[name]
            lines += [
                "\t.data",
                f"\t.global {name}",
                f"\t.type {name}, %object",
                f"\t.size {name}, {len(value) + 1}",
                f"{name}:",
                f'\t.asciz "{value}"',
                "\t.align 2",
                "",
            ]
        else:
            # An exported object is a variable whose address the guest takes, so
            # it becomes a word pointing at a descriptor of its own. Distinct
            # addresses keep identity comparisons between the SL_IID_* values
            # working the way they do on a device. The descriptor also names its
            # own symbol: OpenSL ES asks for an interface by identity, and a name
            # is the only identity the container can read out of guest memory
            # without knowing the load address of this library.
            objects.append(name)
            lines += [
                "\t.data",
                f"\t.global {name}",
                f"\t.type {name}, %object",
                f"\t.size {name}, 4",
                f"{name}:",
                f"\t.word {name}_armbat_body",
                "\t.align 2",
                f"{name}_armbat_body:",
                "\t.word 0x41524254",
                f"\t.word {name}_armbat_id",
                "\t.word 0, 0",
                f"{name}_armbat_id:",
                f'\t.asciz "{name}"',
                "\t.align 2",
                "",
            ]
    lines.append('\t.section .note.GNU-stack,"",%progbits')
    lines.append("")
    return "\n".join(lines)


def build(ndk: str, out_dir: str, api: int, libraries: list[str]) -> int:
    toolchain = os.path.join(ndk, "toolchains", "llvm", "prebuilt")
    platforms = os.listdir(toolchain)
    if not platforms:
        raise SystemExit(f"{toolchain}: no prebuilt toolchain")
    host = platforms[0]
    bin_dir = os.path.join(toolchain, host, "bin")
    clang = os.path.join(bin_dir, "clang.exe" if os.name == "nt" else "clang")
    stub_root = os.path.join(
        toolchain, host, "sysroot", "usr", "lib", "arm-linux-androideabi", str(api)
    )
    if not os.path.isdir(stub_root):
        raise SystemExit(f"{stub_root}: no API {api} stub libraries")
    include_root = os.path.join(toolchain, host, "sysroot", "usr", "include")

    text_dir = os.path.join(out_dir, "asm")
    lib_dir = os.path.join(out_dir, "lib")
    os.makedirs(text_dir, exist_ok=True)
    os.makedirs(lib_dir, exist_ok=True)

    for library in libraries:
        stub = os.path.join(stub_root, library + ".so")
        if os.path.isfile(stub):
            symbols = read_dynsym(stub)
        elif library in FIXED_API:
            symbols = [(name, STT_FUNC) for name in FIXED_API[library]]
            symbols += [
                (name, STT_OBJECT) for name in FIXED_STRING_OBJECTS.get(library, {})
            ]
        else:
            print(f"skip {library}: no API {api} stub", file=sys.stderr)
            continue
        es3 = 0
        gles_api = {
            "libGLESv1_CM": "gles1",
            "libGLESv2": "gles2",
            "libGLESv3": "gles2",
        }.get(library)
        if gles_api is not None:
            # Appended after the stub's own names so a symbol declared by both
            # keeps the kind the stub gave it.
            known = {name for name, _kind in symbols}
            for name in read_registry_declarations(gles_api):
                if name not in known:
                    known.add(name)
                    symbols.append((name, STT_FUNC))
                    es3 += 1
        funcs = sum(1 for _, kind in symbols if kind == STT_FUNC)
        source = os.path.join(text_dir, library + ".S")
        with open(source, "w", encoding="ascii", newline="\n") as handle:
            handle.write(emit_assembly(library, symbols))
        target = os.path.join(lib_dir, library + ".so")
        command = [
            clang,
            "--target=armv7a-linux-androideabi" + str(api),
            "-march=armv7-a",
            "-mfloat-abi=softfp",
            "-mfpu=vfpv3-d16",
            "-O2",
            "-fPIC",
            "-shared",
            "-nostdlib",
            "-Wl,-soname," + library + ".so",
            "-Wl,--build-id=none",
            # Old guest loaders bundled inside games (Unity's proxy stubs, for
            # one) predate DT_GNU_HASH and walk the SysV bucket/chain table
            # without checking that it exists: a library carrying only the GNU
            # table makes them divide by a zero bucket count. System libraries
            # of that era carried both, so the shims do too.
            "-Wl,--hash-style=both",
            "-Wl,-z,noexecstack",
        ]
        needed = FORCE_NEEDED.get(library)
        if needed:
            command.append("-Wl,--no-as-needed")
            for dependency in needed:
                command.append(os.path.join(stub_root, dependency + ".so"))
        command += [
            "-o",
            target,
            source,
        ]
        result = subprocess.run(command, capture_output=True, text=True)
        if result.returncode != 0:
            sys.stderr.write(result.stdout)
            sys.stderr.write(result.stderr)
            return result.returncode
        print(f"{library}: {funcs} functions, {len(symbols) - funcs} objects"
              f"{f', +{es3} GLES3' if es3 else ''} -> {target}")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ndk", required=True, help="Android NDK root")
    parser.add_argument("--out", required=True, help="output directory")
    parser.add_argument("--api", type=int, default=24)
    parser.add_argument("libraries", nargs="*", default=DEFAULT_LIBRARIES)
    arguments = parser.parse_args()
    return build(arguments.ndk, arguments.out, arguments.api, arguments.libraries)


if __name__ == "__main__":
    raise SystemExit(main())
