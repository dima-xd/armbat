#!/usr/bin/env python3
"""Talk to the Armbat debug channel from a PC.

The channel lives in the container process and answers one JSON object per line
on 127.0.0.1. Reaching it takes two steps that this script does for you when
`--adb` is given:

    adb shell setprop debug.armbat.port 7717     # before the guest world starts
    adb forward tcp:7717 tcp:7717

Then, for example:

    python tools/armbat_debug.py --adb threads
    python tools/armbat_debug.py --adb regs 17500
    python tools/armbat_debug.py --adb words libbio4af.so+0x1f6314 4
    python tools/armbat_debug.py --adb disasm libbio4af.so+0xd0ddc 12 thumb

Addresses may be raw (`0x1f6314`) or `module+offset`, which is the form the
container's own logs use and the only one that survives a new run.
"""

import argparse
import datetime
import json
import socket
import struct
import subprocess
import sys

DEFAULT_PORT = 7717


class Channel:
    def __init__(self, host, port, timeout, adb):
        if adb:
            subprocess.run([adb, "forward", "tcp:%d" % port, "tcp:%d" % port],
                           check=True, capture_output=True)
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.stream = self.sock.makefile("rwb")
        self.modules = None

    def ask(self, line):
        self.stream.write(line.encode("utf-8") + b"\n")
        self.stream.flush()
        reply = self.stream.readline()
        if not reply:
            raise SystemExit("channel closed the connection")
        return json.loads(reply.decode("utf-8", "replace"))

    def close(self):
        try:
            self.stream.close()
            self.sock.close()
        except OSError:
            pass

    def module_table(self):
        if self.modules is None:
            reply = self.ask("modules")
            if not reply.get("ok"):
                raise SystemExit(reply.get("error", "modules failed"))
            self.modules = reply["modules"]
        return self.modules

    def resolve(self, spec):
        """`module+offset` -> guest address, using the module table once."""
        if "+" not in spec:
            return int(spec, 0) & 0xFFFFFFFF
        name, _, offset = spec.rpartition("+")
        for module in self.module_table():
            base = int(module["base"], 0)
            path = module["path"]
            short = path.rsplit("/", 1)[-1]
            if short == name or short.startswith(name) or path == name:
                return (base + int(offset, 0)) & 0xFFFFFFFF
        raise SystemExit("no loaded module named %r (try: modules)" % name)


def name_of(path):
    return path.rsplit("/", 1)[-1]


def show_threads(reply):
    threads = reply.get("threads", [])
    print("%-7s %-28s %-8s %-22s %s" % ("tid", "pc", "busy", "hle", "flags"))
    for thread in threads:
        hle = thread["hle"] or "-"
        if thread["hle_ms"] >= 1000:
            hle += " %.1fs" % (thread["hle_ms"] / 1000.0)
        flags = []
        if thread["blocked"]:
            flags.append("blocked")
        if thread["thumb"]:
            flags.append("thumb")
        print("%-7d %-28s %-8s %-22s %s" % (
            thread["tid"], thread["at"], thread["busy"], hle, " ".join(flags)))
    print("(%d live, %d blocked)" % (
        reply.get("count", len(threads)),
        sum(1 for thread in threads if thread["blocked"])))


def show_paths(reply):
    for line in reply["paths"]:
        print(line)


def show_modules(reply):
    print("%-6s %-12s %-10s %s" % ("name", "base", "size", "path"))
    for module in reply["modules"]:
        print("%-6s %-12s %-10s %s" % (
            name_of(module["path"]), module["base"], module["size"], module["path"]))


def show_regs(reply):
    print("tid %d  %s  %s" % (reply["tid"], reply["pc_at"], reply["cpsr"]))
    names = ["r%d" % i for i in range(13)] + ["sp", "lr", "pc"]
    for row in range(0, 16, 4):
        print("  ".join("%-4s %s" % (names[i], reply["r"][i]) for i in range(row, row + 4)))
    if reply.get("hle"):
        print("hle %s" % reply["hle"])


def show_mem(reply):
    data = bytes.fromhex(reply["hex"])
    address = int(reply["addr"], 0)
    print("%s (%s), %d of %d bytes" % (
        reply["addr"], reply["at"], reply["read"], reply["requested"]))
    for start in range(0, len(data), 16):
        chunk = data[start:start + 16]
        hexed = " ".join("%02x" % byte for byte in chunk)
        text = "".join(chr(byte) if 32 <= byte < 127 else "." for byte in chunk)
        print("%08x  %-47s  %s" % (address + start, hexed, text))
    if reply["read"] < reply["requested"]:
        print("(stopped at an unmapped page)")


def show_words(reply):
    print("%s (%s)" % (reply["addr"], reply["at"]))
    for index, word in enumerate(reply["words"]):
        text = ""
        try:
            raw = struct.pack("<I", int(word["value"], 0))
            text = raw.decode("ascii")
            if not all(32 <= ord(ch) < 127 for ch in text):
                text = ""
        except (UnicodeDecodeError, ValueError):
            text = ""
        tail = "  %r" % text if text else ""
        print("  +%-4d %s  %-12s %s%s" % (
            index * 4, word["described"], word["value"], word["dec"], tail))


def show_disasm(reply):
    print("%s" % reply["mode"])
    for insn in reply["insns"]:
        print("  %s  %-10s %s" % (insn["described"], insn["at"], insn["text"]))


def show_stop(reply):
    print("parked: %d" % reply["parked"])
    for thread in reply["running"]:
        print("  still running tid=%d hle=%s at=%s" % (thread["tid"], thread["hle"], thread["at"]))


def show_events(reply, limit=40):
    events = reply["events"]
    print("seq: %d, %d event(s)" % (reply["seq"], len(events)))
    hidden = max(0, len(events) - limit)
    if hidden:
        print("(showing the last %d; %d earlier event(s) omitted)" % (limit, hidden))
    for event in events[hidden:]:
        line = "  #%d %-10s tid=%d %s %s" % (event["seq"], event["kind"], event["tid"],
                                             event["address"], event["at"])
        if event.get("ms"):
            line += " at %s" % datetime.datetime.fromtimestamp(event["ms"] / 1000.0) \
                .strftime("%H:%M:%S.%f")[:-3]
        if event["kind"] == "watch":
            line += " %s size=%d old=%s new=%s" % ("write" if event["write"] else "read",
                                                  event["size"], event["old"], event.get("new"))
        line += " pc=%s lr=%s sp=%s" % (event["pc_at"], event["lr"], event["sp"])
        if event.get("approximate"):
            line += " (approximate: hardware watch)"
        print(line)
        if event.get("insn"):
            print("       insn %s" % event["insn"])
        regs = event.get("regs")
        if regs:
            names = ["r%d" % i for i in range(13)] + ["sp", "lr", "pc"]
            for row in range(0, 16, 4):
                print("       " + "  ".join("%-3s %s" % (names[i], regs[i])
                                            for i in range(row, row + 4)))
        for frame in event.get("callstack") or []:
            print("       frame %s" % frame)


def show_funcs(reply):
    print("%s (%s), %d function(s)" % (reply["module"], reply["base"], reply["count"]))
    for func in reply["funcs"]:
        print("  %-10s %-5s %s" % (func["offset"], "thumb" if func["thumb"] else "arm",
                                   func["name"]))


def show_trace(reply):
    for entry in reply["trace"]:
        print("  %-12s -> %-12s lr=%s" % (entry["at"], entry["next"], entry["lr"]))


def show_points(reply):
    if not reply["breakpoints"]:
        print("no breakpoints")
    for point in reply["breakpoints"]:
        print("  %-10s %-5s %s" % (point["address"], "thumb" if point["thumb"] else "arm",
                                   "trace" if point["trace"] else "break"))


def show_watches(reply):
    if not reply["watchpoints"]:
        print("no watchpoints")
    for watch in reply["watchpoints"]:
        access = ("r" if watch["read"] else "") + ("w" if watch["write"] else "")
        print("  %-10s size=%d %s %s %s" % (watch["address"], watch["size"], access,
                                            "stop" if watch.get("stop") else "log",
                                            watch.get("mode", "")))


def show_candidates(reply):
    for candidate in reply["candidates"]:
        print("  %-12s %s" % (candidate["address"], candidate["at"]))
    print("%d candidate(s)" % len(reply["candidates"]))


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=DEFAULT_PORT)
    parser.add_argument("--adb", help="adb binary; forwards the port before connecting")
    parser.add_argument("--timeout", type=float, default=10.0)
    parser.add_argument("--json", action="store_true", help="print the raw reply")
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args(argv)
    if not args.command:
        parser.error("a command is required (threads, stop, resume, step, trace, bp, watch, "
                     "regs, mem, words, str, disasm, modules, find, events)")

    verb, rest = args.command[0], args.command[1:]
    channel = Channel(args.host, args.port, args.timeout, args.adb)

    def number(text):
        return int(text, 0)

    try:
        if verb in ("threads", "help", "modules", "bp.list", "watch.list", "candidates"):
            line = verb
        elif verb == "stop":
            line = "stop" + ((" %d" % number(rest[0])) if rest else "")
        elif verb == "resume":
            line = "resume"
        elif verb == "step":
            line = "step %d" % number(rest[0])
            if len(rest) > 1:
                line += " %d" % number(rest[1])
        elif verb == "trace":
            line = "trace %d %d" % (number(rest[0]), number(rest[1]))
        elif verb == "regs":
            line = "regs %d" % number(rest[0])
        elif verb == "setreg":
            line = "regs.set %d %d %d" % (number(rest[0]), number(rest[1]), number(rest[2]))
        elif verb in ("mem", "words", "str"):
            address = channel.resolve(rest[0])
            extra = rest[1] if len(rest) > 1 else None
            line = "%s %d" % (verb, address) + ((" %d" % number(extra)) if extra else "")
        elif verb == "write":
            address = channel.resolve(rest[0])
            line = "mem.write %d %s" % (address, rest[1])
        elif verb == "disasm":
            address = channel.resolve(rest[0])
            count = rest[1] if len(rest) > 1 else "8"
            mode = rest[2] if len(rest) > 2 else None
            line = "disasm %d %d" % (address, number(count))
            if mode:
                line += " " + mode
        elif verb == "bp":
            sub = rest[0]
            if sub == "add":
                address = channel.resolve(rest[1])
                mode = rest[2] if len(rest) > 2 and rest[2] in ("arm", "thumb") else None
                if mode is None:
                    mode = "thumb" if address & 1 else "arm"
                line = "bp.add %d %s" % (address & ~1, mode)
                if "trace" in rest:
                    line += " trace"
            elif sub == "del":
                line = "bp.del %d" % (channel.resolve(rest[1]) & ~1)
            else:
                parser.error("bp takes add <spec> [arm|thumb] [trace], del <spec>, list")
        elif verb == "watch":
            sub = rest[0]
            if sub == "add":
                line = "watch.add %d %d" % (channel.resolve(rest[1]), number(rest[2]))
                if len(rest) > 3:
                    line += " " + " ".join(rest[3:])
            elif sub == "del":
                line = "watch.del %d" % channel.resolve(rest[1])
            else:
                parser.error("watch takes add <spec> <size> [r|w|rw] [log|stop] [hw|sw], "
                             "del <spec>, list")
        elif verb == "snap":
            line = "snap %d %d" % (channel.resolve(rest[0]), number(rest[1]))
        elif verb == "find":
            line = "find %d %d %d %d" % (channel.resolve(rest[0]), number(rest[1]),
                                         number(rest[2]), number(rest[3]))
        elif verb == "filter":
            line = "filter " + rest[0]
            if len(rest) > 1:
                line += " %d" % number(rest[1])
            if len(rest) > 2:
                line += " %d" % number(rest[2])
        elif verb == "events":
            line = "events" + ((" %d" % number(rest[0])) if rest else "")
        elif verb == "funcs":
            line = "funcs " + rest[0]
            if len(rest) > 1:
                line += " %d" % number(rest[1])
        elif verb == "trace.func":
            line = "trace.func " + rest[0]
            if len(rest) > 1:
                line += " %d" % number(rest[1])
        elif verb == "paths":
            line = "paths"
        elif verb == "raw":
            line = " ".join(rest)
        else:
            parser.error("unknown command %r" % verb)

        reply = channel.ask(line)
        if args.json or not reply.get("ok"):
            print(json.dumps(reply, indent=2))
            if not reply.get("ok"):
                raise SystemExit(1)
            return
        if verb == "threads":
            show_threads(reply)
        elif verb == "modules":
            show_modules(reply)
        elif verb == "funcs":
            show_funcs(reply)
        elif verb == "trace.func":
            print("%s: armed %d, skipped %d" % (reply["module"], reply["armed"], reply["skipped"]))
            if reply.get("first_error"):
                print("  first error: %s" % reply["first_error"])
        elif verb == "paths":
            show_paths(reply)
        elif verb == "regs" or verb == "step":
            show_regs(reply)
        elif verb == "mem":
            show_mem(reply)
        elif verb == "write":
            print("wrote %d byte(s) at %s" % (reply["written"], reply["addr"]))
        elif verb == "words":
            show_words(reply)
        elif verb == "str":
            print("%s (%s): %r" % (reply["addr"], reply["at"], reply["text"]))
        elif verb == "disasm":
            show_disasm(reply)
        elif verb == "stop":
            show_stop(reply)
        elif verb == "events":
            show_events(reply)
        elif verb == "trace":
            show_trace(reply)
        elif verb == "bp.list":
            show_points(reply)
        elif verb == "watch.list":
            show_watches(reply)
        elif verb == "candidates":
            show_candidates(reply)
        elif verb == "find" or verb == "filter":
            print("%d match(es)%s" % (reply["matches"],
                                      ", truncated" if reply.get("truncated") else ""))
        else:
            print(json.dumps(reply, indent=2))
    finally:
        channel.close()


if __name__ == "__main__":
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(errors="replace")
    main(sys.argv[1:])
