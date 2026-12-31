#!/usr/bin/env python3
"""Command interface: help, argument errors, exit statuses, overwrite policy, capacity, keys, errors and terminal output.

usage: cli_interface_test.py <repo-root> <rse-binary>

Runs the binary as a user would, on synthetic images written by this script, in a scratch folder.
"""
import json
import os
import pty
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

checks = 0
failures = []


def check(condition, what, detail=""):
    global checks
    checks += 1
    if not condition:
        failures.append(what)
        print(f"[FAIL] {what}\n{str(detail)[:1500]}")


def write_png(path, width, height, seed=0):
    base = bytearray()
    for x in range(width + 256):
        base += bytes(((x // 3 + seed) % 180 + 40, (x // 5 + 2 * seed) % 180 + 40, (x * 7 + seed) % 64 + 90))
    rows = bytearray()
    for y in range(height):
        start = ((y * 11 + seed) % 256) * 3
        rows += b"\0" + base[start:start + width * 3]

    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))

    header = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) + chunk(b"IDAT", zlib.compress(bytes(rows), 1))
                     + chunk(b"IEND", b""))


def read_png_rows(path):
    """(width, rows of pixels) of an 8-bit RGB or RGBA PNG, using only the standard library."""
    data, at, idat = path.read_bytes(), 8, b""
    width = height = channels = 0
    while at < len(data):
        size = struct.unpack(">I", data[at:at + 4])[0]
        kind, body = data[at + 4:at + 8], data[at + 8:at + 8 + size]
        if kind == b"IHDR":
            width, height = struct.unpack(">II", body[:8])
            assert body[8] == 8 and body[9] in (2, 6) and body[12] == 0, "expected 8-bit RGB(A), not interlaced"
            channels = 3 if body[9] == 2 else 4
        elif kind == b"IDAT":
            idat += body
        at += size + 12
    raw, stride = zlib.decompress(idat), width * channels
    rows, previous = [], bytearray(stride)
    for y in range(height):
        method, line = raw[y * (stride + 1)], bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for i in range(stride):
            a = line[i - channels] if i >= channels else 0
            b = previous[i]
            c = previous[i - channels] if i >= channels else 0
            if method == 1:
                line[i] = (line[i] + a) & 255
            elif method == 2:
                line[i] = (line[i] + b) & 255
            elif method == 3:
                line[i] = (line[i] + (a + b) // 2) & 255
            elif method == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[i] = (line[i] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        rows.append([bytes(line[i:i + channels]) for i in range(0, stride, channels)])
        previous = line
    return width, rows


def orientations(rows):
    """The eight ways of turning a square picture."""
    def turn(picture):
        return [list(row) for row in zip(*picture[::-1])]

    for mirrored in (False, True):
        picture = [row[::-1] for row in rows] if mirrored else rows
        for quarter in range(4):
            yield f"{'mirrored, ' if mirrored else ''}{quarter * 90} degrees", picture
            picture = turn(picture)


def write_rows(path, side, rows):
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))

    raw = b"".join(b"\0" + b"".join(row) for row in rows)
    kind = 2 if len(rows[0][0]) == 3 else 6
    path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", side, side, 8, kind, 0, 0, 0))
                     + chunk(b"IDAT", zlib.compress(raw, 1)) + chunk(b"IEND", b""))


def main():
    root, binary = Path(sys.argv[1]).resolve(), str(Path(sys.argv[2]).resolve())
    work = Path(tempfile.mkdtemp(prefix="rse-interface-"))
    environment = {k: v for k, v in os.environ.items() if k not in ("NO_COLOR", "RSE_UNSET")}
    environment["TERM"] = "xterm-256color"

    def run(*arguments, env=None, cwd=None):
        return subprocess.run([binary, *map(str, arguments)], cwd=cwd or work, capture_output=True, timeout=300,
                              env={**environment, **(env or {})})

    def on_terminal(*arguments, stream, env=None):
        """Runs with one of stdout or stderr attached to a terminal; returns (status, terminal text, other bytes)."""
        master, slave = pty.openpty()
        try:
            streams = {"stdout": subprocess.PIPE, "stderr": subprocess.PIPE, stream: slave}
            process = subprocess.Popen([binary, *map(str, arguments)], cwd=work, env={**environment, **(env or {})},
                                       **streams)
            os.close(slave)
            slave = None
            seen = b""
            while True:
                try:
                    data = os.read(master, 4096)
                except OSError:
                    break
                if not data:
                    break
                seen += data
            out, err = process.communicate(timeout=300)
            return process.returncode, seen.decode(errors="replace"), out if stream == "stderr" else err
        finally:
            if slave is not None:
                os.close(slave)
            os.close(master)

    def result_of(r):
        try:
            return json.loads(r.stdout)
        except ValueError:
            return {}

    def show(r):
        return f"status {r.returncode}\n{r.stdout.decode(errors='replace')}\n{r.stderr.decode(errors='replace')}"

    def fails(arguments, status, code, label, env=None):
        """The command fails with this exit status, one JSON object on stdout and an explanation in human mode."""
        r = run(*arguments, "--json", env=env)
        found = result_of(r)
        check(r.returncode == status and found.get("status") == "FAIL" and found.get("error_code") == code
              and r.stderr == b"", f"{label}: JSON {code}", show(r))
        h = run(*arguments, env=env)
        check(h.returncode == status and (h.stderr.startswith(b"Error: ") or b": failed" in h.stdout),
              f"{label}: human diagnostic", show(h))
        return h

    try:
        photo = work / "photo.png"
        write_png(photo, 1600, 1200)
        small = work / "small.png"
        write_png(small, 640, 480, 3)
        (work / "key.txt").write_text("correct horse\n")

        # --- help ---------------------------------------------------------------------------------------------------
        general = [run(), run("--help"), run("-h"), run("help"), run("--color", "never"), run("help", "help")]
        for r in general:
            if r is general[4]:
                continue
            check(r.returncode == 0 and r.stdout == general[0].stdout and r.stderr == b"" and b"COMMANDS" in r.stdout,
                  "general help by every route", show(r))
        commands = ["embed", "extract", "verify", "info", "version", "doctor", "run", "config show", "config"]
        pages = {}
        for name in commands:
            words = name.split()
            routes = [run("help", *words), run(*words, "--help"), run(*words, "-h")]
            pages[name] = routes[0].stdout.decode()
            for r in routes:
                check(r.returncode == 0 and r.stdout == routes[0].stdout and r.stderr == b"" and b"USAGE" in r.stdout
                      and b"COMMANDS\nembed " not in r.stdout, f"help for {name} by every route", show(r))
            check(f" {name}" in pages[name].split("DESCRIPTION")[0], f"help for {name} is its own", pages[name])
        with_arguments = [run("embed", "--in", "photo.png", "--help"),
                          run("embed", "--in", "photo.png", "--out", "nothing.png", "--message", "m", "--help"),
                          run("embed", "--nonsense", "--help"),
                          run("--color", "never", "help", "embed")]
        for r in with_arguments:
            check(r.returncode == 0 and r.stdout.decode() == pages["embed"], "help after other arguments", show(r))
        check(not (work / "nothing.png").exists(), "asking for help processes nothing")
        check("ADVANCED OPTIONS" in pages["embed"] and "EXPERIMENTAL" in pages["embed"]
              and "--msg-block" not in pages["embed"] and "--step " not in pages["embed"].split("ADVANCED")[0],
              "advanced and experimental options are set apart", pages["embed"])
        r = run("help", "embde")
        check(r.returncode == 2 and b"Did you mean embed?" in r.stderr, "help for a misspelt command", show(r))

        # Every example printed by any help page runs as written.
        for name in ["embed", "extract", "verify", "info", "version", "doctor", "run", "config show", None]:
            page = pages[name] if name else general[0].stdout.decode()
            section = page.split("EXAMPLES\n")[1].split("\n\n")[0]
            examples = [line.strip() for line in section.splitlines() if line.strip()]
            check(examples, f"{name}: has examples", page)
            sandbox = work / f"examples-{(name or 'general').replace(' ', '-')}"
            sandbox.mkdir()
            write_png(sandbox / "photo.jpg.png", 640, 480)
            run("embed", "--in", "photo.jpg.png", "--out", "photo.jpg", "--message", "x", cwd=sandbox)
            (sandbox / "key.txt").write_text("k\n")
            shutil.copytree(root / "examples", sandbox / "examples")
            shutil.copytree(root / "tests" / "fixtures", sandbox / "tests" / "fixtures")
            for line in examples:
                check(line.startswith("rse "), f"{name}: the example names the program rse", line)
                words = line.replace('"', "").split()[1:]
                if words[0] in ("extract", "verify", "info"):
                    keyed = ["--key-file", "key.txt"] if "--key-file" in words else []
                    run("embed", "--in", "photo.jpg", "--out", "marked.png", "--message", "x", "--overwrite", *keyed,
                        cwd=sandbox)
                r = run(*words, cwd=sandbox)
                check(r.returncode == 0, f"example runs: {' '.join(words)}", show(r))

        # --- argument errors ----------------------------------------------------------------------------------------
        embed = ["embed", "--in", "small.png", "--out", "e.png", "--message", "hello"]

        def usage_error(arguments, expected, label):
            h = run(*arguments)
            text = h.stderr.decode(errors="replace")
            check(h.returncode == 2 and h.stdout == b"" and expected in text, f"{label}: message", show(h))
            check(len(text.splitlines()) <= 5 and "USAGE" not in text, f"{label}: concise", text)
            r = run(*arguments, "--json")
            check(r.returncode == 2 and result_of(r).get("error_code") == "invalid_arguments" and r.stderr == b"",
                  f"{label}: JSON", show(r))
            check(not (work / "e.png").exists(), f"{label}: nothing processed")

        for flag, meant in (("--overwite", "--overwrite"), ("--mesage", "--message"), ("--force", "--overwrite"),
                            ("--msg-blok", "--message"), ("--kye-file", "--key-file"), ("--jsn", "--json")):
            usage_error([*embed, flag], f"Did you mean {meant}?", flag)
        h = run(*embed, "--zzz")
        check(h.returncode == 2 and b"Did you mean" not in h.stderr, "no wild guess for an unknown flag", show(h))
        usage_error(["embde", "--in", "small.png"], "Did you mean embed?", "misspelt command")
        usage_error(["frobnicate"], "Unknown command: frobnicate", "Unknown command")
        usage_error(["embed", "small.png"], "Name the image with --in", "positional image")
        usage_error([*embed, "--in", "photo.png"], "--in was given more than once", "repeated --in")
        usage_error([*embed, "--msg-block", "x"], "--message was given more than once", "both spellings")
        usage_error([*embed, "--step", "abc"], "Invalid --step value: abc", "bad step")
        usage_error([*embed, "--max-pixels", "0"], "Invalid --max-pixels value: 0", "bad limit")
        usage_error([*embed, "--color", "pink"], "Invalid --color value: pink", "bad colour")
        usage_error([*embed, "--protocol", "v9"], "Invalid --protocol value: v9", "bad protocol")
        usage_error([*embed, "--layout", "auto"], "Layout auto is not supported", "auto layout on embed")
        usage_error([*embed, "--step-search"], "--step-search is not supported", "step search on embed")
        usage_error(["extract", "--in", "small.png", "--out", "e.png"], "--out is not supported", "--out on extract")
        usage_error(["extract", "--in", "small.png", "--max-message-bytes", "5"],
                    "--max-message-bytes is not supported", "ignored limit on extract")
        usage_error(["extract", "--in"], "--in requires a value", "missing value")
        usage_error(["extract", "--in", "--overwrite"], "--in requires a value", "a flag is not a path")
        usage_error(["extract"], "Missing required option --in <image>.", "no input")
        usage_error(["embed", "--in", "small.png", "--message", "x"], "Missing required option --out", "no output")
        usage_error(["embed", "--in", "small.png", "--out", "e.png"], "Missing required option --message", "no message")
        usage_error(["version", "extra"], "Unexpected argument: extra", "extra argument to version")
        usage_error(["doctor", "--in", "x"], "--in is not supported", "extra flag to doctor")
        fails([*embed, "--key", "a", "--key-file", "key.txt"], 2, "invalid_arguments", "two key sources")
        for arguments in (["run"], ["config"], ["config", "bogus"], ["run", "a.rsx", "b.rsx"], ["run", "--dryrun"]):
            r = run(*arguments)
            check(r.returncode == 2 and r.stderr.startswith(b"Error: ") and len(r.stderr.splitlines()) <= 5,
                  f"concise usage error: {' '.join(arguments)}", show(r))
        for leak in (["--key=SuperSecret"], ["--key", "my", "SuperSecret"], ["--key", "my", "-SuperSecret"]):
            r = run(*embed, *leak)
            check(r.returncode == 2 and b"SuperSecret" not in r.stdout + r.stderr, f"no key echoed: {leak[:2]}", show(r))
        r = run("embed", "--in", "small.png", "--out", "alias.png", "--msg-block", "old spelling")
        check(r.returncode == 0 and b"old spelling" in run("extract", "--in", "alias.png").stdout,
              "--msg-block still works", show(r))
        r = run("embed", "--in", "small.png", "--out", "literal.png", "--message", "--help")
        check(r.returncode == 0 and b"RECOVERED MESSAGE\n  | --help\n" in run("extract", "--in", "literal.png").stdout,
              "a message may look like a flag", show(r))
        r = run("--json", "version")
        check(r.returncode == 0 and result_of(r).get("status") == "OK", "--json before the command", show(r))

        # --- overwrite policy ---------------------------------------------------------------------------------------
        target = work / "out.png"
        target.write_bytes(b"precious")
        arguments = ["embed", "--in", "small.png", "--out", "out.png", "--message", "new"]
        h = fails(arguments, 1, "output_exists", "existing output")
        check(b"--overwrite" in h.stderr and target.read_bytes() == b"precious", "existing output left alone", show(h))
        r = run(*arguments, "--overwrite")
        check(r.returncode == 0 and target.read_bytes() != b"precious", "--overwrite replaces", show(r))
        source = small.read_bytes()
        fails(["embed", "--in", "small.png", "--out", "small.png", "--message", "x", "--overwrite"], 1,
              "path_conflict", "--overwrite never replaces the input")
        fails(["embed", "--in", "small.png", "--out", "key.txt", "--key-file", "key.txt", "--message", "x",
               "--overwrite"], 1, "path_conflict", "--overwrite never replaces the key file")
        check(small.read_bytes() == source and (work / "key.txt").read_text() == "correct horse\n", "sources intact")
        target.write_bytes(b"precious")
        fails([*arguments, "--overwrite", "--step", "1"], 1, "verification_failed", "--overwrite does not skip the check")
        check(target.read_bytes() == b"precious", "failed verification keeps the file")
        fails([*arguments, "--overwrite", "--max-pixels", "10"], 1, "limit_exceeded", "--overwrite respects limits")
        debug = work / "debug.json"
        debug.write_bytes(b"older notes")
        fails(["extract", "--in", "out.png", "--debug-json", "debug.json"], 1, "output_exists", "existing debug file")
        check(debug.read_bytes() == b"older notes", "debug file left alone")
        run("embed", "--in", "small.png", "--out", "out.png", "--message", "new", "--overwrite")
        r = run("extract", "--in", "out.png", "--debug-json", "debug.json", "--debug-svg", "new.svg", "--overwrite")
        check(r.returncode == 0 and debug.read_bytes() != b"older notes" and (work / "new.svg").exists(),
              "debug files replaced on request", show(r))
        r = run("extract", "--in", "out.png", "--debug-json", "/dev/null")
        check(r.returncode == 0, "a device needs no permission", show(r))

        # Two runs racing for one new destination: exactly one wins, the other says so.
        for attempt in range(3):
            (work / "race.png").unlink(missing_ok=True)
            with ThreadPoolExecutor(max_workers=6) as pool:
                runs = list(pool.map(lambda i: run("embed", "--in", "photo.png", "--out", "race.png", "--message",
                                                   f"writer-{i}", "--json"), range(6)))
            winners = [result_of(r) for r in runs if r.returncode == 0]
            losers = [result_of(r).get("error_code") for r in runs if r.returncode != 0]
            check(len(winners) == 1 and losers == ["output_exists"] * 5, f"one winner in a race ({attempt})",
                  [show(r) for r in runs])
        check(not list(work.glob(".*rse-tmp-*")), "no temporary files left")

        # --- workflows ----------------------------------------------------------------------------------------------
        def step(command, **fields):
            body = "".join(f"  {name}: {value}\n" for name, value in fields.items())
            return f"{command} {{\n{body}}}\n"

        def workflow(text, *flags):
            (work / "w.rsx").write_text(text)
            return run("run", "w.rsx", *flags)

        def q(value):
            return json.dumps(value)

        write_one = step("embed", **{"in": q("small.png"), "out": q("flow.png"), "message": q("first")})
        r = workflow(write_one)
        check(r.returncode == 0, "workflow accepts `message`", show(r))
        r = workflow(write_one)
        check(r.returncode == 1 and b"already exists" in r.stderr and b"overwrite: true" in r.stderr,
              "workflow refuses an existing output", show(r))
        check(workflow(write_one, "--overwrite").returncode == 0, "run --overwrite")
        allowed = step("embed", **{"in": q("small.png"), "out": q("flow.png"), "msg_block": q("second"),
                                   "overwrite": "true"})
        check(workflow(allowed).returncode == 0, "overwrite: true on a step")
        preview = workflow(allowed, "--dry-run")
        check(b"Overwrite           : yes" in preview.stdout, "dry run shows overwrite", show(preview))

        (work / "flow.png").unlink()
        twice = write_one + step("embed", **{"in": q("photo.png"), "out": q("flow.png"), "msg_block": q("second")})
        r = workflow(twice)
        check(r.returncode == 1 and b"earlier step" in r.stderr, "a second writer needs permission", show(r))
        check(b"first" in run("extract", "--in", "flow.png").stdout, "the first output survived")
        r = workflow(twice, "--overwrite")
        check(r.returncode == 1 and b"earlier step" in r.stderr, "run --overwrite is not that permission", show(r))
        (work / "flow.png").unlink()
        r = workflow(write_one + step("verify", **{"in": q("flow.png")})
                     + step("embed", **{"in": q("photo.png"), "out": q("flow.png"), "msg_block": q("second"),
                                        "overwrite": "true"}))
        check(r.returncode == 0 and b"second" in run("extract", "--in", "flow.png").stdout,
              "an explicitly authorised sequence", show(r))
        r = workflow(step("embed", **{"in": q("small.png"), "out": q("small.png"), "msg_block": q("m"),
                                      "overwrite": "true"}))
        check(r.returncode == 1 and small.read_bytes() == source, "a step cannot replace its input", show(r))
        r = workflow(write_one + step("embed", **{"in": q("photo.png"), "out": q("small.png"), "msg_block": q("m"),
                                                  "overwrite": "true"}), "--overwrite")
        check(r.returncode == 1 and small.read_bytes() == source, "nor an earlier step's input", show(r))
        (work / "many").mkdir()
        for i in range(3):
            write_png(work / "many" / f"{i}.png", 320, 240, i)
        loop = ('for image in glob("many/*.png") {\n'
                + step("embed", **{"in": "image", "out": q("loop.png"), "msg_block": q("m"), "overwrite": "true"}) + "}\n")
        r = workflow(loop, "--overwrite")
        check(r.returncode == 1 and b"loop" in r.stderr, "a loop cannot overwrite its own output", show(r))
        r = workflow(step("embed", **{"in": q("small.png"), "out": q("k.png"), "msg_block": q("m"), "key": q("")}))
        check(r.returncode != 0 and b"The key is empty" in r.stderr and not (work / "k.png").exists(),
              "workflow empty key", show(r))

        # --- capacity -----------------------------------------------------------------------------------------------
        r = run("info", "--in", "photo.png", "--json")
        info = result_of(r)
        check(info.get("capacity_bytes") == 937 and info.get("overhead_bytes") == 7
              and info.get("max_message_bytes") == 930, "1600 x 1200 capacity", show(r))
        r = run("info", "--in", "photo.png", "--message", "x" * 19)
        check(b"Message             : 19 bytes (UTF-8)\n" in r.stdout
              and b"Usable message      : 930 bytes\n" in r.stdout, "human capacity wording", show(r))

        for width, height in ((160, 128), (333, 201), (640, 480), (1000, 700), (1600, 1200)):
            write_png(work / "size.png", width, height, 5)
            for extra in ([], ["--key", "k"], ["--key", "k", "--layout", "keyed-shuffle"]):
                maximum = result_of(run("info", "--in", "size.png", "--json", *extra)).get("max_message_bytes", 0)
                label = f"{width}x{height} {' '.join(extra[2:])}{' keyed' if extra else ''}"
                (work / "cap.png").unlink(missing_ok=True)
                if maximum == 0:
                    fails(["embed", "--in", "size.png", "--out", "cap.png", "--message", "x", *extra], 1,
                          "insufficient_capacity", f"{label}: too small")
                    continue
                # multi-byte text filling the capacity to the byte
                message = ("\u00e9\u4e16\U0001F600" * maximum)[:maximum]
                while len(message.encode()) > maximum:
                    message = message[:-1]
                message += "a" * (maximum - len(message.encode()))
                r = run("embed", "--in", "size.png", "--out", "cap.png", "--message", message, "--json", *extra)
                check(r.returncode == 0 and result_of(r).get("message_bytes") == maximum,
                      f"{label}: exactly {maximum} bytes", show(r))
                got = result_of(run("extract", "--in", "cap.png", "--json", *extra)).get("decoded_message")
                check(got == message, f"{label}: recovered in full", got)
                (work / "cap.png").unlink(missing_ok=True)
                fails(["embed", "--in", "size.png", "--out", "cap.png", "--message", message + "a", *extra], 1,
                      "insufficient_capacity", f"{label}: one byte more")
                check(not (work / "cap.png").exists(), f"{label}: nothing written")
                over = result_of(run("info", "--in", "size.png", "--message", message + "a", "--json", *extra))
                check(over.get("fits") is False and over.get("message_bytes") == maximum + 1, f"{label}: info says no",
                      over)
        h = run("embed", "--in", "photo.png", "--out", "cap.png", "--message", "x" * 931)
        check(b"931 bytes" in h.stderr and b"at most 930" in h.stderr, "the error states both numbers", show(h))
        check("a 1600 \u00d7 1200 image".encode() in h.stderr, "dimensions written as in results", show(h))
        r = run("embed", "--in", "photo.png", "--out", "cap.png", "--message", "x" * 931, "--json")
        check("a 1600 x 1200 image" in result_of(r).get("error", ""), "the JSON error text is unchanged", show(r))

        # --- keys ---------------------------------------------------------------------------------------------------
        keyed = ["embed", "--in", "small.png", "--out", "k.png", "--message", "secret message"]
        (work / "empty.key").write_text("")
        (work / "newline.key").write_text("\n\n")
        for extra, env, label in ((["--key", ""], None, "empty --key"),
                                  (["--key-env", "RSE_UNSET"], None, "unset variable"),
                                  (["--key-env", "RSE_EMPTY"], {"RSE_EMPTY": ""}, "empty variable"),
                                  (["--key-file", "empty.key"], None, "empty key file"),
                                  (["--key-file", "newline.key"], None, "newline-only key file"),
                                  (["--key-file", "no.key"], None, "missing key file")):
            for command in (keyed, ["extract", "--in", "out.png"]):
                fails([*command, *extra], 2, "invalid_key", f"{command[0]}, {label}", env=env)
            check(not (work / "k.png").exists(), f"{label}: nothing embedded")
        for name in ("hunter2", "SuperSecret value"):
            r = run(*keyed, "--key-env", name)
            check(r.returncode == 2 and name.encode() not in r.stdout + r.stderr,
                  "a secret typed as a variable name is not echoed", show(r))
        r = run(*keyed, "--key", "  spaced key  ")
        check(r.returncode == 0 and b"spaced key" not in r.stdout + r.stderr, "key accepted and not echoed", show(r))
        check(run("extract", "--in", "k.png", "--key", "  spaced key  ").returncode == 0, "key used exactly")
        fails(["extract", "--in", "k.png", "--key", "spaced key"], 1, "recovery_failed", "the key is not trimmed")
        check(run("extract", "--in", "k.png", "--key-env", "RSE_KEY", env={"RSE_KEY": "  spaced key  "}).returncode == 0,
              "key from the environment")
        h = run("extract", "--in", "k.png")
        check(h.returncode == 1 and b"made with a key" in h.stderr, "a missing key is suggested", show(h))

        # --- input errors -------------------------------------------------------------------------------------------
        fails(["extract", "--in", "nowhere.png"], 1, "input_not_found", "missing input")
        (work / "text.png").write_text("not an image")
        fails(["extract", "--in", "text.png"], 1, "invalid_image", "not an image")
        fails(["info", "--in", "."], 1, "invalid_image", "a folder as input")
        fails(["extract", "--in", "small.png"], 1, "recovery_failed", "no watermark")

        run("embed", "--in", "photo.png", "--out", "whole.jpg", "--message", "intact")
        whole = (work / "whole.jpg").read_bytes()
        (work / "cut.jpg").write_bytes(whole[: len(whole) * 3 // 5])
        fails(["embed", "--in", "cut.jpg", "--out", "from-cut.png", "--message", "x"], 1, "incomplete_image",
              "truncated JPEG")
        check(not (work / "from-cut.png").exists(), "nothing made from a truncated JPEG")
        r = run("info", "--in", "cut.jpg", "--json")
        check(r.returncode == 0 and result_of(r).get("input_incomplete") is True, "info reports a truncated JPEG",
              show(r))
        r = run("extract", "--in", "cut.jpg", "--json")
        check(result_of(r).get("input_incomplete") is True, "extract reports a truncated JPEG", show(r))
        r = run("extract", "--in", "cut.jpg")
        check(b"incomplete" in r.stderr, "extract warns about a truncated JPEG", show(r))
        (work / "trailer.jpg").write_bytes(whole + b"appended by a camera" * 100)
        r = run("embed", "--in", "trailer.jpg", "--out", "from-trailer.png", "--message", "x")
        check(r.returncode == 0, "data after the image is fine", show(r))
        for name, extension in (("png", ".png"), ("webp", ".webp"), ("bmp", ".bmp")):
            run("embed", "--in", "photo.png", "--out", f"full{extension}", "--message", "intact")
            data = (work / f"full{extension}").read_bytes()
            (work / f"cut{extension}").write_bytes(data[: len(data) // 2])
            r = run("embed", "--in", f"cut{extension}", "--out", f"from-{name}.png", "--message", "x", "--json")
            check(r.returncode == 1 and result_of(r).get("status") == "FAIL" and not (work / f"from-{name}.png").exists(),
                  f"truncated {name} is refused", show(r))

        # --- diagnostics --------------------------------------------------------------------------------------------
        for command in (["version"], ["doctor"], ["config", "show"]):
            r = run(*command, "--json")
            check(r.returncode == 0 and result_of(r).get("status") == "OK" and r.stderr == b"",
                  f"{' '.join(command)} --json", show(r))
        doctor = result_of(run("doctor", "--json"))
        check(all(doctor.get(k) is True for k in ("png", "jpeg", "webp", "bmp", "embed_and_recover")),
              "doctor checks formats and a round trip", doctor)
        version = run("version").stdout
        check(b"Engine revision" in version and b"Roadscript Engine " in version, "version names the Engine", version)
        r = run("info", "--in", "photo.png", "--protocol", "mosaic", "--json")
        check(result_of(r).get("embed_implemented") is True and result_of(r).get("decode_implemented") is True,
              "Mosaic info matches what works", show(r))
        r = run("info", "--in", "photo.png", "--protocol", "mosaic")
        check(b"not implemented" not in r.stdout and b"experimental" in r.stdout, "Mosaic info wording", show(r))
        mosaic = ["--protocol", "mosaic"]
        plan = result_of(run("info", "--in", "photo.png", *mosaic, "--json"))
        check(plan.get("capacity_is_upper_bound") is True and plan.get("effective_payload_bytes", 0) > 0,
              "Mosaic capacity is marked as a bound", plan)
        check(b"up to " in run("info", "--in", "photo.png", *mosaic).stdout, "and worded as one")
        # whatever `info` answers for a message, `embed` agrees
        for length in (8, 40, 64, 65, 120, 121):
            (work / "mosaic.png").unlink(missing_ok=True)
            fits = result_of(run("info", "--in", "photo.png", *mosaic, "--message", "m" * length, "--json")).get("fits")
            r = run("embed", "--in", "photo.png", "--out", "mosaic.png", *mosaic, "--message", "m" * length, "--json")
            check(fits is (r.returncode == 0) and (fits or result_of(r).get("error_code") == "insufficient_capacity"),
                  f"Mosaic info and embed agree at {length} bytes (info: {fits})", show(r))

        # --- terminal presentation ----------------------------------------------------------------------------------
        r = run("embed", "--in", "photo.png", "--out", "shown.png", "--message", "hello")
        for expected in ("Dimensions          : 1600 \u00d7 1200 (1.92 MP)", "File size           : ",
                         "Message size        : 5 bytes (UTF-8, +7-byte overhead)",
                         "Usable capacity     : 930 bytes", "Key                 : none", "Output size         : ",
                         "SNR                 : ", "Processing time     : ", "Verification        : PASS"):
            check(expected.encode() in r.stdout, f"embed shows {expected.strip()}", show(r))
        check(b"Required bits" not in r.stdout and b"\x1b" not in r.stdout and r.stderr == b"",
              "ordinary output is concise, plain and quiet when redirected", show(r))

        large = work / "large.png"
        write_png(large, 4000, 2500, 9)
        stages = ["Embedding watermark...", "Encoding output...", "Verifying watermark...", "Writing output..."]
        status, terminal, out = on_terminal("embed", "--in", "large.png", "--out", "large-out.png", "--message", "m",
                                            stream="stderr")
        check(status == 0 and [s for s in terminal.split("\r\n") if s in stages] == stages
              and b"..." not in out, "stages named for a large image on a terminal", terminal)
        status, terminal, _ = on_terminal("extract", "--in", "large-out.png", stream="stderr")
        check(status == 0 and "Extracting watermark..." in terminal, "extraction stage", terminal)
        status, terminal, out = on_terminal("extract", "--in", "large-out.png", "--json", stream="stderr")
        check(status == 0 and terminal == "" and json.loads(out)["status"] == "PASS", "no stages with --json", terminal)
        status, terminal, _ = on_terminal("extract", "--in", "shown.png", stream="stderr")
        check(status == 0 and terminal == "", "no stages for a small image", terminal)
        r = run("extract", "--in", "large-out.png")
        check(r.returncode == 0 and r.stderr == b"", "no stages when redirected", show(r))
        r = workflow(step("verify", **{"in": q("large-out.png")}))
        check(r.returncode == 0 and b"..." not in r.stderr, "no stages in a workflow", show(r))

        status, terminal, _ = on_terminal("version", stream="stdout")
        check(status == 0 and "\x1b[" in terminal, "colour on a terminal", repr(terminal))
        for env in ({"NO_COLOR": "1"}, {"TERM": "dumb"}):
            status, terminal, _ = on_terminal("version", stream="stdout", env=env)
            check(status == 0 and "\x1b[" not in terminal, f"no colour with {env}", repr(terminal))
        status, terminal, _ = on_terminal("version", "--color", "never", stream="stdout")
        check(status == 0 and "\x1b[" not in terminal, "--color never", repr(terminal))
        r = run("--color", "always", "version")
        check(r.returncode == 0 and b"\x1b[" in r.stdout, "--color before the command", show(r))

        # --- presentation -------------------------------------------------------------------------------------------
        def shown(*arguments, **kwargs):
            r = run(*arguments, **kwargs)
            return r, r.stdout.decode(errors="replace"), r.stderr.decode(errors="replace")

        def row(label, value):
            return f"{label:<20}: {value}\n"

        install = str(Path(binary).parent)
        order = ["USAGE", "DESCRIPTION", "REQUIRED OPTIONS", "OPTIONS", "KEY OPTIONS", "ADVANCED OPTIONS",
                 "RESOURCE LIMITS", "EXPERIMENTAL", "EXAMPLES"]
        titles = {"embed": "Embed Watermark", "extract": "Extract Watermark", "verify": "Verify Watermark",
                  "info": "Image Information"}
        for name, page in pages.items():
            found = [line for line in page.splitlines() if line in order]
            check(found == sorted(found, key=order.index) and len(found) == len(set(found)),
                  f"{name}: sections in order", page)
            check(not any(f"\n{heading}\n\n" in page or page.endswith(f"\n{heading}\n") for heading in order),
                  f"{name}: no empty section", page)
            check(install not in page and "\n  rse " in page, f"{name}: names the program rse", page)
            check("Purpose" not in page and "JSON OUTPUT" not in page, f"{name}: no redundant rows", page)
            if name in titles:
                check(page.startswith(titles[name] + "\n"), f"{name}: title", page)
        for name in titles:
            check(all(said in pages[name] for said in ("Provide a key directly (not recommended)",
                                                       "from a file (preferred)", "variable (preferred)",
                                                       "shell history", "Use at most one.")),
                  f"{name}: key guidance", pages[name])
            limits = pages[name].split("RESOURCE LIMITS\n")[1].split("\n\n")[0]
            check(all(flag in limits for flag in ("--max-pixels <n>", "--max-width <n>", "--max-height <n>"))
                  and ("--max-message-bytes <n>" in limits) == (name in ("embed", "info")),
                  f"{name}: resource limits", limits)
        page = general[0].stdout.decode()
        check("Invisible watermarking \u00b7 Powered by Roadscript\n" in page and install not in page
              and "Run `rse help <command>`" in page, "general help heading and name", page)
        check(all(row(code, said) in page for code, said in (("0", "Success"), ("1", "Operation failed"),
                                                             ("2", "Invalid command or arguments"))),
              "exit statuses", page)
        r, out, err = shown("embed", "--out", "e.png", "--message", "m")
        check("\n  rse embed " in err and install not in err, "suggestions name the program rse", err)

        r, out, err = shown("doctor")
        check(out.startswith("Cyphra Doctor\n") and all(said in out for said in (
              "\nENVIRONMENT\n", "\nIMAGE FORMATS\n", "\nPROCESSING\n", "All 5 checks passed.")), "doctor layout", out)
        r, out, err = shown("config", "show")
        check(out.startswith("Cyphra Configuration\n") and "\nDEFAULTS\n" in out and "\nCONFIGURATION SOURCE\n" in out
              and row("Protocol", "Classic") in out and row("Step", "30") in out and "Profile" not in out,
              "configuration layout", out)
        check(b'"step": 30.00' in run("config", "show", "--json").stdout, "configuration JSON unchanged")

        (work / "sub").mkdir()
        r, out, err = shown("info", "--in", photo)
        check(row("Input", "photo.png") in out, "a path inside the folder is shown relative", out)
        r, out, err = shown("info", "--in", "../photo.png", cwd=work / "sub")
        check(row("Input", str(photo.resolve())) in out, "a path outside the folder is shown in full", out)
        check(result_of(run("info", "--in", photo, "--json")).get("input") == str(photo), "JSON keeps the path as given")

        r, out, err = shown("info", "--in", "photo.png")
        for label, value in (("Dimensions", "1600 \u00d7 1200 (1.92 MP)"), ("Protocol", "Classic"),
                             ("Usable message", "930 bytes"), ("Encoded capacity", "937 bytes"),
                             ("Protocol overhead", "7 bytes")):
            check(row(label, value) in out, f"info shows {label.lower()}", out)
        check("File size           : " in out and "Capacity used" not in out and "Fits" not in out,
              "no message, no figures about one", out)
        for length, used, fits in ((0, "0%", "yes"), (1, "<1%", "yes"), (5, "1%", "yes"), (930, "99%", "yes"),
                                   (931, "101%", "no")):
            r, out, err = shown("info", "--in", "photo.png", "--message", "x" * length)
            check(row("Capacity used", used) in out and row("Fits", fits) in out,
                  f"{length} bytes: {used} used, fits {fits}", out)
        check(row("Dimensions", "4000 \u00d7 2500 (10 MP)") in shown("info", "--in", "large.png")[1], "whole megapixels")

        r, out, err = shown("embed", "--in", "photo.png", "--out", "p.png", "--message", "hello")
        places = [out.find(heading) for heading in ("\nSOURCE\n", "\nWATERMARK\n", "\nRESULT\n")]
        check(out.startswith("Embedding Result\n") and -1 not in places and places == sorted(places),
              "embedding result sections", out)
        check(row("Capacity used", "1%") in out and row("Output", "p.png") in out
              and out.endswith("\nWatermark successfully embedded and verified.\n"), "embedding result", out)
        r, out, err = shown("embed", "--in", "photo.png", "--out", "p.png", "--message", "hello")
        check(r.returncode == 1 and "successfully" not in out, "no success wording without a saved file", out)
        r, out, err = shown("extract", "--in", "p.png")
        check(out.startswith("Extraction Result\n") and row("Extraction", "succeeded") in out
              and row("Message size", "5 bytes") in out and out.endswith("\nRECOVERED MESSAGE\n  | hello\n"),
              "extraction result", out)
        r, out, err = shown("verify", "--in", "p.png")
        check(out.startswith("Verification Result\n") and row("Verification", "PASS") in out and "hello" not in out
              and out.endswith("\nA recoverable watermark is present.\n"), "verification result", out)
        check(result_of(run("verify", "--in", "p.png", "--json")).get("decoded_message") == "hello",
              "verification JSON keeps the message")
        message = "first line\nsecond \U0001F469\u200d\U0001F4BB \u05e9\u05dc\u05d5\u05dd\n\tindented\n"
        run("embed", "--in", "photo.png", "--out", "lines.png", "--message", message)
        r, out, err = shown("extract", "--in", "lines.png")
        block = "".join(f"  | {line}\n" for line in message[:-1].split("\n"))
        check(out.split("\nRECOVERED MESSAGE\n")[-1].startswith(block), "multiline Unicode message, line by line", out)
        check(result_of(run("extract", "--in", "lines.png", "--json")).get("decoded_message") == message,
              "the payload is not altered")

        r, out, err = shown("extract", "--in", "small.png")
        check(r.returncode == 1 and "\nNo recoverable watermark found.\n" in out and not any(
              said in out + err for said in ("plausible header", "Failure reason", "no_header", "RECOVERED MESSAGE")),
              "an unsuccessful recovery in plain words", out + err)
        found = result_of(run("extract", "--in", "small.png", "--json"))
        check(found.get("failure_reason") == "no_header" and found.get("error_code") == "recovery_failed"
              and found.get("error") == "no plausible header", "its diagnostics stay in JSON", found)
        run("embed", "--in", "photo.png", "--out", "locked.png", "--message", "m", "--key", "one")
        r, out, err = shown("extract", "--in", "locked.png", "--key", "two")
        check("No recoverable watermark found." in out and "wrong key" not in (out + err).lower()
              and "check that this is the same one" in err, "no claim that the key is wrong", out + err)
        r, out, err = shown("extract", "--in", "p.png", "--protocol", "mosaic", "--key", "k")
        check(r.returncode == 1 and "Recovery could not be performed." in out and "does not support keying" in out
              and "No recoverable watermark" not in out, "a search that could not run says so", out)

        # --- the shuffled layout needs a key: a wrong command line, found before any picture is read -----------------
        shuffle = ["--layout", "keyed-shuffle"]
        for arguments in (["embed", "--in", "photo.png", "--out", "nokey.png", "--message", "m"],
                          ["embed", "--in", "missing.png", "--out", "nokey.png", "--message", "m"],
                          ["extract", "--in", "p.png"], ["extract", "--in", "missing.png"],
                          ["verify", "--in", "p.png"], ["verify", "--in", "missing.png"]):
            label = f"{arguments[0]} {arguments[2]} with keyed-shuffle and no key"
            h = fails([*arguments, *shuffle], 2, "invalid_arguments", label)
            check(b"--layout keyed-shuffle needs a key." in h.stderr and b"--key-file" in h.stderr
                  and h.stdout == b"", f"{label}: says what is missing", show(h))
        check(not (work / "nokey.png").exists(), "nothing is written without the key")
        r = run("embed", "--in", "photo.png", *shuffle, "--message", "m", "--json")
        check(r.returncode == 2 and "--out" in result_of(r).get("error", ""),
              "a missing option is reported before the missing key", show(r))
        r = run("info", "--in", "photo.png", *shuffle, "--json")
        check(r.returncode == 0 and result_of(r).get("layout") == "keyed-shuffle",
              "info counts what the shuffled layout would hold without a key", show(r))
        fails(["embed", "--in", "photo.png", "--out", "nokey.png", "--message", "m", "--key", "", *shuffle], 2,
              "invalid_key", "an empty key is still reported as one")
        for source, extra in ((["--key", "k"], {}), (["--key-file", "key.txt"], {}),
                              (["--key-env", "RSE_LAYOUT_KEY"], {"RSE_LAYOUT_KEY": "k"})):
            r = run("embed", "--in", "photo.png", "--out", "shuffled.png", "--message", "m", "--overwrite", "--json",
                    *shuffle, *source, env=extra)
            back = run("extract", "--in", "shuffled.png", "--json", *shuffle, *source, env=extra)
            check(r.returncode == 0 and result_of(back).get("decoded_message") == "m",
                  f"keyed-shuffle with {source[0]} is unchanged", show(r) + show(back))
        embed_step = ('embed {{\n  in: "photo.png"\n  out: "{}"\n  msg_block: "m"\n  overwrite: true\n{}}}\n')
        (work / "nokey.rsx").write_text(embed_step.format("first.png", "")
                                        + embed_step.format("second.png", "  layout: keyed_shuffle\n"))
        (work / "envkey.rsx").write_text(embed_step.format("third.png",
                                                           '  layout: keyed_shuffle\n  key_env: "RSE_UNSET"\n'))
        r = run("run", "envkey.rsx", "--dry-run")
        check(r.returncode == 0 and b"needs a key" not in r.stdout + r.stderr,
              "a dry run accepts a layout whose key source is named, without reading it", show(r))
        for flags, status in (([], 2), (["--dry-run"], 1)):
            (work / "first.png").unlink(missing_ok=True)
            r = run("run", "nokey.rsx", *flags)
            label = "workflow dry run" if flags else "workflow run"
            check(r.returncode == status and b"ayout keyed_shuffle needs a key." in r.stdout + r.stderr
                  and not (work / "second.png").exists(), f"{label}: the layout needs a key", show(r))
            check((work / "first.png").exists() == (not flags), f"{label}: the earlier step", show(r))

        limited = ["embed", "--in", "photo.png", "--out", "limited.png", "--message", "hello"]
        r, out, err = shown(*limited, "--max-pixels", "1000000")
        check(r.returncode == 1 and err == ("Error: Image exceeds the configured pixel limit.\n"
              + row("Image resolution", "1.92 MP (1,920,000 pixels)")
              + row("Configured limit", "1 MP (1,000,000 pixels)") + row("Set by", "--max-pixels")),
              "pixel limit", err)
        check(result_of(run(*limited, "--max-pixels", "1000000", "--json")).get("error")
              == "image pixel count exceeds --max-pixels (1920000, limit 1000000).", "limit JSON unchanged")
        for flag, value, title, actual in (("--max-width", "100", "width", "1,600 pixels"),
                                           ("--max-height", "100", "height", "1,200 pixels"),
                                           ("--max-message-bytes", "2", "size", "5 bytes")):
            r, out, err = shown(*limited, flag, value)
            check(r.returncode == 1 and f"configured {title} limit." in err and actual in err
                  and row("Set by", flag) in err, f"{flag} limit", err)
        check(not (work / "limited.png").exists(), "nothing written over a limit")

        r, out, err = shown("info", "--in", "cut.jpg", "--message", "hello")
        check(r.returncode == 0 and "Warning: The JPEG file is incomplete" in err
              and row("Integrity", "incomplete (no end-of-image marker)") in out
              and row("Embedding", "not suitable") in out
              and not any(said in out for said in ("Usable message", "Encoded capacity", "Capacity used", "Fits")),
              "an incomplete JPEG is inspected, not offered for embedding", out + err)
        found = result_of(run("info", "--in", "cut.jpg", "--json"))
        check(found.get("input_incomplete") is True and found.get("embeddable") is False and "fits" not in found
              and found.get("max_message_bytes", 0) > 0,
              "its JSON gives theoretical capacity and says it cannot be embedded into", found)
        for protocol in ("classic", "mosaic"):
            r = run("info", "--in", "cut.jpg", "--message", "hello", "--protocol", protocol, "--json")
            found = result_of(r)
            check(r.returncode == 0 and found.get("status") == "OK" and found.get("fits") is False
                  and found.get("embeddable") is False and found.get("input_incomplete") is True,
                  f"an incomplete JPEG never fits ({protocol})", show(r))
            whole_found = result_of(run("info", "--in", "whole.jpg", "--message", "hello", "--protocol", protocol,
                                        "--json"))
            check(whole_found.get("fits") is True and "embeddable" not in whole_found
                  and "input_incomplete" not in whole_found, f"a complete JPEG is as before ({protocol})", whole_found)

        # --- Classic packet diagnostics -----------------------------------------------------------------------------
        for number, message in enumerate(("hello", "\u00e9\u4e16\U0001F600" * 7, "")):
            for extra in ([], ["--key", "k"]):
                label = f"{len(message.encode())} bytes{' keyed' if extra else ''}"
                marked = work / "diag.png"
                marked.unlink(missing_ok=True)
                made = result_of(run("embed", "--in", "small.png", "--out", "diag.png", "--message", message, "--json",
                                     *extra))
                expected = (56, 8 * len(message.encode()))
                check((made.get("overhead_bits"), made.get("effective_payload_bits")) == expected,
                      f"embed packet fields, {label}", made)
                for command in ("extract", "verify"):
                    found = result_of(run(command, "--in", "diag.png", "--json", *extra))
                    check(found.get("status") == "PASS"
                          and (found.get("overhead_bits"), found.get("effective_payload_bits")) == expected,
                          f"{command} packet fields, {label}", found)
        for command in ("extract", "verify"):
            found = result_of(run(command, "--in", "small.png", "--json"))
            check(found.get("status") == "FAIL" and found.get("overhead_bits") == 0
                  and found.get("effective_payload_bits") == 0, f"{command} packet fields stay 0 without a watermark",
                  found)

        # --- step search across orientations ------------------------------------------------------------------------
        # An Engine that reused one buffer for the eight step-search candidates lost watermarks that had been both made
        # at another step and turned. Each of the eight ways of turning a square picture must be recovered.
        # Blocks of widely different brightness, so that reading a step-33.9 watermark at step 30 cannot line up by chance.
        noise = random.Random(9)
        levels = [[noise.randrange(30, 222) for _ in range(160)] for _ in range(160)]
        write_rows(work / "square.png", 640,
                   [[bytes((levels[y // 4][x // 4],) * 3) for x in range(640)] for y in range(640)])
        r = run("embed", "--in", "square.png", "--out", "stepped.png", "--message", "turned", "--step", "33.9")
        check(r.returncode == 0, "embed at a step the search covers", show(r))
        side, rows = read_png_rows(work / "stepped.png")
        for name, turned in orientations(rows):
            write_rows(work / "turned.png", side, turned)
            r = run("extract", "--in", "turned.png", "--json")
            check(result_of(r).get("status") == "FAIL", f"{name}: the exact step alone does not recover", show(r))
            r = run("extract", "--in", "turned.png", "--step-search", "--json")
            found = result_of(r)
            check(found.get("decoded_message") == "turned" and abs(found.get("step_used", 0) - 33.9) < 0.01,
                  f"{name}: recovered by step search", show(r))

        for arguments, said in ((["info", "--in", ""], "--in requires a non-empty image path."),
                                (["embed", "--in", "small.png", "--out", "", "--message", "m"],
                                 "--out requires a non-empty image path."),
                                (["extract", "--in", "p.png", "--debug-json", ""],
                                 "--debug-json requires a non-empty file path."),
                                (["extract", "--in", "p.png", "--debug-svg", ""],
                                 "--debug-svg requires a non-empty file path.")):
            usage_error(arguments, said, f"empty value: {said.split()[0]}")
        for flag in ("--key-file", "--key-env"):
            for command in (["embed", "--in", "small.png", "--out", "unkeyed.png", "--message", "m"],
                            ["extract", "--in", "p.png"], ["info", "--in", "p.png"]):
                h = fails([*command, flag, ""], 2, "invalid_key", f"{command[0]}, empty {flag}")
                check(f"{flag} requires a non-empty".encode() in h.stderr, f"{command[0]}, {flag} named", show(h))
        for name in ("key_file", "key_env"):
            r = workflow(step("embed", **{"in": q("small.png"), "out": q("unkeyed.png"), "msg_block": q("m"),
                                          name: q("")}))
            check(r.returncode != 0 and f"{name} requires a non-empty".encode() in r.stderr,
                  f"workflow, empty {name}", show(r))
        check(not (work / "unkeyed.png").exists(), "an empty key source never gives an unkeyed watermark")

        for arguments in (["--help"], ["help", "embed"], ["doctor"], ["config", "show"], ["info", "--in", "photo.png"],
                          ["extract", "--in", "p.png"], ["verify", "--in", "p.png"], ["extract", "--in", "small.png"]):
            for extra in ([], ["--color", "never"]):
                r = run(*arguments, *extra)
                check(b"\x1b" not in r.stdout + r.stderr, f"plain when redirected: {' '.join(arguments + extra)}")
        plain = run("info", "--in", "photo.png", "--message", "hello").stdout
        colored = run("info", "--in", "photo.png", "--message", "hello", "--color", "always").stdout
        check(b"\x1b[" in colored and re.sub(rb"\x1b\[[0-9;]*m", b"", colored) == plain,
              "colour changes nothing but colour", colored)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    print(f"cli interface: {checks - len(failures)}/{checks} checks passed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
