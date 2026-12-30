#!/usr/bin/env python3
"""Generates the GLES forwarding handlers from the Khronos gl.xml registry.

gl.xml supplies prototypes, argument types, array lengths, API membership and
extension names. The generator turns every ordinary entry point into a typed
host call: scalars are cast from the guest register, pointers are validated
through GuestArena::ReadLease and passed to the driver, and output pointers
are required to be present when their size is non-zero. Entry points with
special host-side semantics are listed in gles_metadata.py and implemented in
guest_gles.cpp.

Usage:
  gen_gles.py --out runtime/src/hle/generated
  gen_gles.py --out ... --check
"""

from __future__ import annotations

import argparse
import ast
import re
import sys
import xml.etree.ElementTree as ET
from dataclasses import dataclass
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(SCRIPT_DIR))

import gles_metadata  # noqa: E402

DEFAULT_REGISTRY = SCRIPT_DIR / "gl.xml"
DEFAULT_OUTPUT_DIR = SCRIPT_DIR.parent / "runtime" / "src" / "hle" / "generated"
PART_COUNT = 8

# Host C type for guest scalar values. The bool says whether the guest value is
# signed, which matters when the scalar is used as an array length.
SCALARS = {
    "GLenum": ("unsigned int", False),
    "GLbitfield": ("unsigned int", False),
    "GLuint": ("unsigned int", False),
    "GLint": ("int", True),
    "GLsizei": ("int", True),
    "GLboolean": ("unsigned char", False),
    "GLbyte": ("signed char", True),
    "GLubyte": ("unsigned char", False),
    "GLshort": ("short", True),
    "GLushort": ("unsigned short", False),
    "GLchar": ("char", True),
    "GLfixed": ("int", True),
    "GLclampx": ("int", True),
    "GLfloat": ("float", False),
    "GLclampf": ("float", False),
    "GLintptr": ("std::intptr_t", True),
    "GLsizeiptr": ("std::ptrdiff_t", True),
}

FLOAT_TYPES = {"GLfloat", "GLclampf"}

# Element size of a pointed-to guest type. void* lengths in gl.xml are bytes.
ELEMENT_SIZES = {
    "void": 1,
    "GLenum": 4,
    "GLbitfield": 4,
    "GLuint": 4,
    "GLint": 4,
    "GLsizei": 4,
    "GLboolean": 1,
    "GLbyte": 1,
    "GLubyte": 1,
    "GLshort": 2,
    "GLushort": 2,
    "GLchar": 1,
    "GLfixed": 4,
    "GLclampx": 4,
    "GLfloat": 4,
    "GLclampf": 4,
    "GLintptr": 8,
    "GLsizeiptr": 8,
    "GLint64": 8,
    "GLuint64": 8,
    "GLint64EXT": 8,
    "GLuint64EXT": 8,
    "GLdouble": 8,
}

# Pointer base types that can be forwarded as flat memory.
POINTER_BASES = set(ELEMENT_SIZES)
POINTER_BASES.update({"GLint64", "GLuint64", "GLint64EXT", "GLuint64EXT", "GLdouble"})

# Types that cannot cross the guest/host ABI without dedicated handling.
UNSUPPORTED_TYPES = {
    "GLint64",
    "GLuint64",
    "GLint64EXT",
    "GLuint64EXT",
    "GLdouble",
    "GLsync",
    "GLDEBUGPROC",
    "GLDEBUGPROCARB",
    "GLDEBUGPROCKHR",
    "GLeglImageOES",
    "GLeglClientBufferEXT",
    "GLVULKANPROCNV",
}


@dataclass(frozen=True)
class Param:
    base: str
    stars: int
    const: bool
    name: str
    length: str | None
    group: str | None


@dataclass(frozen=True)
class Command:
    name: str
    result: str
    result_stars: int
    params: tuple[Param, ...]
    aliases: tuple[str, ...]


def normalise(text: str) -> str:
    return " ".join(text.split())


def parse_declaration(text: str) -> tuple[str, int, bool, str]:
    text = normalise(text)
    match = re.search(r"([A-Za-z_]\w*)\s*$", text)
    name = match.group(1) if match else ""
    prefix = text[: match.start()].strip() if match else text
    stars = prefix.count("*")
    base = prefix.replace("*", " ").replace("const", " ").replace("struct", " ")
    base = " ".join(base.split())
    return base, stars, "const" in prefix, name


def param_declaration(node: ET.Element) -> str:
    parts = []
    if node.text:
        parts.append(node.text)
    for child in node:
        if child.text:
            parts.append(child.text)
        if child.tail:
            parts.append(child.tail)
    return "".join(parts)


def read_commands(root: ET.Element) -> dict[str, Command]:
    commands: dict[str, Command] = {}
    container = root.find("commands")
    if container is None:
        raise SystemExit("gl.xml has no <commands>")
    for node in container.findall("command"):
        proto = node.find("proto")
        if proto is None:
            continue
        name_node = proto.find("name")
        if name_node is None or not name_node.text:
            continue
        result, stars, _, _ = parse_declaration("".join(proto.itertext()))
        params = []
        for param in node.findall("param"):
            base, pstars, const, pname = parse_declaration(param_declaration(param))
            params.append(
                Param(
                    base=base,
                    stars=pstars,
                    const=const,
                    name=pname,
                    length=param.get("len"),
                    group=param.get("group"),
                )
            )
        aliases = tuple(
            alias.get("name") for alias in node.findall("alias") if alias.get("name")
        )
        commands[name_node.text] = Command(
            name=name_node.text,
            result=result,
            result_stars=stars,
            params=tuple(params),
            aliases=aliases,
        )
    return commands


def collect_api(root: ET.Element, api: str) -> tuple[set[str], set[str]]:
    core: set[str] = set()
    ext: set[str] = set()
    for feature in root.findall("feature"):
        if feature.get("api") != api:
            continue
        for require in feature.findall("require"):
            for command in require.findall("command"):
                if command.get("name"):
                    core.add(command.get("name"))
    for extension in root.findall("extensions/extension"):
        if api not in (extension.get("supported") or "").split("|"):
            continue
        for require in extension.findall("require"):
            if require.get("api") not in (None, api):
                continue
            for command in require.findall("command"):
                if command.get("name"):
                    ext.add(command.get("name"))
    return core, ext


def collect_names(root: ET.Element) -> tuple[set[str], set[str], set[str]]:
    g2_core, g2_ext = collect_api(root, "gles2")
    g1_core, g1_ext = collect_api(root, "gles1")
    return g2_core | g2_ext, g1_core | g1_ext, g2_core


def parse_length(expr: str, params: tuple[Param, ...]) -> ast.AST:
    names = {param.name: param for param in params}
    tree = ast.parse(expr, mode="eval")

    def validate(node: ast.AST) -> None:
        if isinstance(node, ast.Expression):
            validate(node.body)
        elif isinstance(node, ast.Constant):
            if not isinstance(node.value, int) or isinstance(node.value, bool):
                raise ValueError(f"non-integer length constant {node.value!r}")
        elif isinstance(node, ast.Name):
            if node.id not in names:
                raise ValueError(f"unknown length parameter {node.id}")
            param = names[node.id]
            if param.stars != 0 or param.base not in SCALARS:
                raise ValueError(f"length parameter {node.id} is not a scalar")
        elif isinstance(node, ast.BinOp):
            if not isinstance(node.op, (ast.Add, ast.Sub, ast.Mult, ast.Div)):
                raise ValueError("unsupported length operator")
            validate(node.left)
            validate(node.right)
        elif isinstance(node, ast.UnaryOp) and isinstance(node.op, (ast.UAdd, ast.USub)):
            if isinstance(node.op, ast.USub):
                raise ValueError("negative length")
            validate(node.operand)
        else:
            raise ValueError(f"unsupported length expression: {expr}")

    validate(tree)
    return tree.body


def length_cpp(node: ast.AST, param_index: dict[str, int],
               params: tuple[Param, ...]) -> str:
    if isinstance(node, ast.Constant):
        return f"std::uint64_t{{{int(node.value)}}}"
    if isinstance(node, ast.Name):
        index = param_index[node.id]
        signed = SCALARS[params[index].base][1]
        return f"GlesLenParam(call, {index}, {'true' if signed else 'false'})"
    if isinstance(node, ast.UnaryOp):
        return length_cpp(node.operand, param_index, params)
    if isinstance(node, ast.BinOp):
        left = length_cpp(node.left, param_index, params)
        right = length_cpp(node.right, param_index, params)
        helper = {
            ast.Add: "GlesLenAdd",
            ast.Sub: "GlesLenSub",
            ast.Mult: "GlesLenMul",
            ast.Div: "GlesLenDiv",
        }[type(node.op)]
        return f"{helper}({left}, {right})"
    raise ValueError("unsupported length AST")


def scalar_cast(param: Param, word: int) -> str:
    base = param.base
    if base in FLOAT_TYPES:
        return f"FloatArg(call, {word})"
    host, _ = SCALARS[base]
    if base in ("GLintptr", "GLsizeiptr"):
        return (
            f"static_cast<{host}>(static_cast<std::int32_t>(call.Arg({word})))"
        )
    if base in ("GLboolean", "GLbyte", "GLubyte", "GLshort", "GLushort"):
        return f"static_cast<{host}>(call.Arg({word}))"
    if base == "GLuint" or base in ("GLenum", "GLbitfield"):
        return f"static_cast<unsigned int>(call.Arg({word}))" if base != "GLuint" else f"call.Arg({word})"
    if base == "GLint" or base in ("GLsizei", "GLfixed", "GLclampx"):
        return f"static_cast<int>(call.Arg({word}))"
    if base == "GLchar":
        return f"static_cast<char>(call.Arg({word}))"
    return f"call.Arg({word})"


def host_type(param: Param) -> str:
    base = param.base
    if base == "void":
        return "void"
    if base in SCALARS:
        return SCALARS[base][0]
    mapping = {
        "GLint64": "std::int64_t",
        "GLint64EXT": "std::int64_t",
        "GLuint64": "std::uint64_t",
        "GLuint64EXT": "std::uint64_t",
        "GLdouble": "double",
    }
    return mapping.get(base, f"/*unknown {base}*/")


def pointer_host_type(param: Param, direction: str) -> str:
    base = host_type(param)
    const = "const " if direction == "in" else ""
    return f"{const}{base}*"


def pointer_element_size(param: Param) -> int | None:
    if param.base == "void":
        return 1
    return ELEMENT_SIZES.get(param.base)


def choose_library(name: str, g2_core: set[str], g2_ext: set[str],
                   g1_core: set[str], g1_ext: set[str],
                   override: dict) -> tuple[str, str] | None:
    forced = override.get("library")
    if forced == "gl1":
        return ("Gl1", "core") if name in g1_core else ("Gl1", "ext")
    if forced == "gl":
        return ("Gl", "core") if name in g2_core else ("Gl", "ext")
    if name in g2_core:
        return "Gl", "core"
    if name in g2_ext:
        return "Gl", "ext"
    if name in g1_core:
        return "Gl1", "core"
    if name in g1_ext:
        return "Gl1", "ext"
    return None


def pointer_direction(param: Param, override: dict) -> str:
    if param.name in override.get("out", ()):
        return "out"
    if param.name in override.get("in", ()):
        return "in"
    return "in" if param.const else "out"


def classify(command: Command, override: dict, has_library: bool) -> tuple[str, str]:
    if override.get("stub"):
        return "stub", "forced stub"
    if not has_library:
        return "stub", "not a GLES entry point"
    if command.result_stars:
        return "stub", "returns a pointer"
    if command.result != "void":
        if command.result in UNSUPPORTED_TYPES:
            return "stub", f"returns {command.result}"
        if command.result not in SCALARS:
            return "stub", f"unknown return {command.result}"
    lengths = override.get("lengths", {})
    for param in command.params:
        if param.stars == 0:
            if param.base in UNSUPPORTED_TYPES or param.base not in SCALARS:
                return "stub", f"takes {param.base}"
            continue
        if param.stars > 1:
            return "stub", "pointer to pointer"
        if param.base not in POINTER_BASES:
            return "stub", f"pointer to {param.base}"
        if param.name in lengths:
            expr = lengths[param.name]
        else:
            expr = param.length
        if expr is None:
            if param.base == "GLchar" and pointer_direction(param, override) == "in":
                continue
            return "stub", "pointer without length"
        if expr.startswith("COMPSIZE"):
            return "stub", "COMPSIZE length"
        try:
            parse_length(expr, command.params)
        except (ValueError, SyntaxError, KeyError):
            return "stub", f"length {expr}"
    return "generate", ""


def emit_command(command: Command, library: str, is_core: bool, override: dict) -> list[str]:
    name = command.name
    resolver = library if is_core else {
        "Gl": "GlExtension",
        "Gl1": "Gl1Extension",
    }[library]
    result_host = "void" if command.result == "void" else host_type(
        Param(command.result, 0, False, "", None, None)
    )
    if command.result in FLOAT_TYPES:
        result_host = "float"

    param_index = {param.name: index for index, param in enumerate(command.params)}
    fn_params: list[str] = []
    call_args: list[str] = []
    setup: list[str] = []
    leases: list[tuple[str, str]] = []
    lengths_override = override.get("lengths", {})
    for index, param in enumerate(command.params):
        if param.stars == 0:
            fn_params.append(host_type(param))
            call_args.append(scalar_cast(param, index))
            continue
        direction = pointer_direction(param, override)
        fn_params.append(pointer_host_type(param, direction))
        expr = lengths_override.get(param.name, param.length)
        variable = f"p{index}"
        if expr is None:
            # const GLchar* string: validate the terminator under a lease.
            setup.append(
                f"        auto {variable} = GlesString(call, \"{name}\", call.Arg({index}));"
            )
            fail = "return;" if command.result == "void" else "call.Return(0); return;"
            setup.append(f"        if (!{variable}.ok) {{ {fail} }}")
        else:
            ast_node = parse_length(expr, command.params)
            count_cpp = length_cpp(ast_node, param_index, command.params)
            element = pointer_element_size(param)
            bytes_cpp = f"GlesLenMul({count_cpp}, std::uint64_t{{{element}}})"
            nullable = param.name in override.get("nullable", ())
            require = "false" if nullable else "true"
            setup.append(
                f"        auto {variable} = GlesBuffer(call, \"{name}\", call.Arg({index}),"
            )
            setup.append(
                f"                                  {bytes_cpp}, {require});"
            )
            fail = "return;" if command.result == "void" else "call.Return(0); return;"
            setup.append(f"        if (!{variable}.ok) {{ {fail} }}")
        cast = pointer_host_type(param, direction)
        call_args.append(f"static_cast<{cast}>({variable}.data)")
        leases.append((variable, ""))

    lines = [
        f'    registry.Add("{name}", [](HleCall& call) {{',
        f"        using Fn = {result_host} (*)({', '.join(fn_params)});",
        f'        static const Fn function = {resolver}<Fn>("{name}");',
    ]
    if command.result == "void":
        lines.append("        if (function == nullptr) {")
        lines.append("            return;")
        lines.append("        }")
    else:
        lines.append("        if (function == nullptr) {")
        lines.append("            call.Return(0);")
        lines.append("            return;")
        lines.append("        }")
    lines.extend(setup)
    call = f"function({', '.join(call_args)})"
    if command.result == "void":
        lines.append(f"        {call};")
    elif command.result in FLOAT_TYPES:
        lines.append(f"        call.Return(GlesFloatBits({call}));")
    else:
        lines.append(f"        call.Return(static_cast<std::uint32_t>({call}));")
    lines.append("    });")
    return lines


def split_entries(entries: list[list[str]], parts: int) -> list[list[list[str]]]:
    groups: list[list[list[str]]] = [[] for _ in range(parts)]
    total = sum(len(entry) for entry in entries)
    if total == 0:
        return groups
    offset = 0
    for entry in entries:
        part = min(parts - 1, offset * parts // total)
        groups[part].append(entry)
        offset += len(entry)
    return groups


def generate(registry: Path) -> dict[str, str]:
    tree = ET.parse(registry)
    root = tree.getroot()
    commands = read_commands(root)
    g2_all, g1_all, g2_core = collect_names(root)
    g2_core, g2_ext = collect_api(root, "gles2")
    g1_core, g1_ext = collect_api(root, "gles1")

    handwritten = set(gles_metadata.HAND_WRITTEN)
    overrides = gles_metadata.OVERRIDES

    generated: list[tuple[Command, str, bool, dict]] = []
    stubs: list[tuple[str, str]] = []
    for name in sorted(commands):
        if name in handwritten:
            continue
        command = commands[name]
        override = overrides.get(name, {})
        api_present = name in g2_all or name in g1_all
        resolved = choose_library(name, g2_core, g2_ext, g1_core, g1_ext, override)
        kind, reason = classify(command, override, api_present and resolved is not None)
        if kind == "generate" and resolved is not None:
            library, kind_name = resolved
            generated.append((command, library, kind_name == "core", override))
        else:
            if api_present:
                stubs.append((name, reason))

    entries: list[list[str]] = []
    for command, library, is_core, override in generated:
        entries.append(emit_command(command, library, is_core, override))
    for name, _reason in stubs:
        entries.append([f'    registry.Add("{name}", [](HleCall& call) {{ call.Return(0); }});'])
    for name in sorted(getattr(gles_metadata, "EXTRA_STUB_NAMES", ())):
        if name not in handwritten and name not in commands:
            entries.append(
                [f'    registry.Add("{name}", [](HleCall& call) {{ call.Return(0); }});']
            )

    header = [
        "// Generated by tools/gen_gles.py from tools/gl.xml. Do not edit.",
        "//",
        f"// {len(generated)} forwarding entry points; {len(stubs)} entry points",
        "// without a mechanical ABI path answer zero or are hand-written.",
        "",
        "#pragma once",
        "",
        "namespace armbat {",
        "",
        "class HleRegistry;",
        "",
    ]
    for part in range(PART_COUNT):
        header.append(
            f"void RegisterGlesGeneratedFunctionsPart{part}(HleRegistry& registry);"
        )
    header.extend(
        [
            "",
            "inline void RegisterGlesGeneratedFunctions(HleRegistry& registry) {",
        ]
    )
    for part in range(PART_COUNT):
        header.append(f"    RegisterGlesGeneratedFunctionsPart{part}(registry);")
    header.extend(["}", "", "}  // namespace armbat"])
    files = {"guest_gles_auto.h": "\n".join(header) + "\n"}

    groups = split_entries(entries, PART_COUNT)
    for part, group in enumerate(groups):
        lines = [
            "// Generated by tools/gen_gles.py from tools/gl.xml. Do not edit.",
            "",
            '#include "../guest_gles_internal.h"',
            "",
            "namespace armbat {",
            "",
            f"void RegisterGlesGeneratedFunctionsPart{part}(HleRegistry& registry) {{",
        ]
        for entry in group:
            lines.extend(entry)
        lines.extend(["}", "", "}  // namespace armbat"])
        files[f"guest_gles_auto_{part}.cpp"] = "\n".join(lines) + "\n"
    return files


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--registry", default=str(DEFAULT_REGISTRY))
    parser.add_argument("--out", default=str(DEFAULT_OUTPUT_DIR))
    parser.add_argument(
        "--check",
        action="store_true",
        help="do not write; exit 1 when a generated file is stale",
    )
    args = parser.parse_args()
    files = generate(Path(args.registry))
    target = Path(args.out)
    if args.check:
        stale = False
        for name, text in files.items():
            path = target / name
            if not path.is_file() or path.read_text(encoding="utf-8") != text:
                print(f"{path}: stale, re-run tools/gen_gles.py", file=sys.stderr)
                stale = True
        return 1 if stale else 0
    target.mkdir(parents=True, exist_ok=True)
    for name, text in files.items():
        path = target / name
        path.write_text(text, encoding="utf-8", newline="\n")
        print(f"{path}: generated")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
