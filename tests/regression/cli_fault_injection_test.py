#!/usr/bin/env python3
"""Interruption and allocation-failure behaviour, with deterministic fault injection (macOS only).

usage: cli_fault_injection_test.py <repo-root> <rse-binary>
"""
import importlib.util
import json
import os
import random
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

checks = 0
failures = []


def check(condition, what, context=""):
    global checks
    checks += 1
    if not condition:
        failures.append(what)
        print(f"[FAIL] {what}\n{context}", file=sys.stderr)


def write_png(path, width, height, seed):
    """A smooth, textured 8-bit RGB picture, using only the standard library."""
    rows = bytearray()
    for y in range(height):
        rows.append(0)
        for x in range(width):
            rows += bytes(((40 + 170 * x // width + seed) % 256, 40 + 170 * y // height,
                           90 + (x * 7 + y * 3) % 23))

    def chunk(kind, body):
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))

    header = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) + chunk(b"IDAT", zlib.compress(bytes(rows), 6))
                     + chunk(b"IEND", b""))


def main():
    if sys.platform != "darwin":
        print("skipped: fault injection uses a macOS facility")
        return 0
    root, binary = Path(sys.argv[1]).resolve(), str(Path(sys.argv[2]).resolve())
    work = Path(tempfile.mkdtemp(prefix="rse-fault-"))
    try:
        library = work / "fault_inject.dylib"
        subprocess.run(["cc", "-dynamiclib", "-O1", "-o", str(library),
                        str(root / "tests/regression/support/fault_inject.c")], check=True)

        source = work / "in.png"
        write_png(source, 960, 720, 0)
        out = work / "out.png"
        marked = work / "marked.png"
        subprocess.run([binary, "embed", "--in", str(source), "--out", str(marked), "--msg-block", "hello"],
                       check=True, capture_output=True)

        def run(arguments, fault=None, report=None):
            env = dict(os.environ)
            if fault:
                env.update(DYLD_INSERT_LIBRARIES=str(library), RSE_FAULT=fault,
                           RSE_FAULT_INPUT=arguments[arguments.index("--in") + 1])
            if report:
                env["RSE_FAULT_REPORT"] = str(report)
            return subprocess.run([binary, *arguments], cwd=work, env=env, capture_output=True, timeout=120)

        def leftovers():
            return [p.name for p in work.iterdir() if ".rse-tmp-" in p.name]

        embed = ["embed", "--in", str(source), "--out", str(out), "--msg-block", "hello"]
        previous = b"the previous output"
        replacing = [*embed, "--overwrite"]  # an existing output is only replaced on request

        # The injection points must really be passed, in this order, by an ordinary embed.
        trace = work / "trace.txt"
        env = dict(os.environ, DYLD_INSERT_LIBRARIES=str(library), RSE_FAULT="", RSE_FAULT_INPUT=str(source),
                   RSE_FAULT_TRACE=str(trace))
        subprocess.run([binary, *embed], cwd=work, env=env, check=True, capture_output=True)
        check(trace.read_text().split() == ["load", "work", "encode", "write", "readback", "publish", "published"],
              "all stages are passed in order", trace.read_text())
        out.unlink()

        # --- interruption ------------------------------------------------------------------------------------------
        for stage in ("load", "work", "encode", "write", "readback", "publish"):
            for existing in (False, True):
                for extra in ([], ["--json"]):
                    out.unlink(missing_ok=True)
                    if existing:
                        out.write_bytes(previous)
                    r = run((replacing if existing else embed) + extra, f"interrupt:{stage}")
                    label = f"interrupt at {stage}{' (replacing)' if existing else ''}{' --json' if extra else ''}"
                    detail = f"returncode {r.returncode}\n{r.stdout[-600:]}\n{r.stderr[-600:]}"
                    check(r.returncode == -signal.SIGINT, f"{label}: ends by the signal", detail)
                    check(b"No output was written" in r.stderr, f"{label}: says nothing was written", detail)
                    check(b"succeeded" not in r.stdout and b'"OK"' not in r.stdout, f"{label}: no success", detail)
                    if extra:
                        check(b'"error_code": "interrupted"' in r.stdout, f"{label}: JSON result", detail)
                    if existing:
                        check(out.read_bytes() == previous, f"{label}: previous output kept")
                    else:
                        check(not out.exists(), f"{label}: no partial output")
                    check(not leftovers(), f"{label}: temporary file removed", str(leftovers()))
        check(run(["extract", "--in", str(source)], "interrupt:load").returncode == -signal.SIGINT,
              "interrupt while extracting")

        out.write_bytes(previous)
        r = run(replacing, "interrupt:published")
        check(r.returncode == -signal.SIGINT and b"after the output file had been saved" in r.stderr,
              "interrupt after publication says the file was saved", r.stderr.decode(errors="replace"))
        check(run(["extract", "--in", str(out)]).returncode == 0, "the saved file is complete and verified")
        check(not leftovers(), "no temporary file after publication")

        # --- a destination that appears while the image is being processed ------------------------------------------
        def run_with(arguments, **variables):
            env = dict(os.environ, DYLD_INSERT_LIBRARIES=str(library),
                       RSE_FAULT_INPUT=arguments[arguments.index("--in") + 1], **variables)
            return subprocess.run([binary, *arguments], cwd=work, env=env, capture_output=True, timeout=120)

        # exclusive rename, then hard link, then an exclusively claimed name
        for unsupported in ("", "renamex", "renamex,link"):
            label = f"without {unsupported}" if unsupported else "exclusive rename"
            out.unlink(missing_ok=True)
            r = run_with(embed + ["--json"], RSE_UNSUPPORTED=unsupported)
            check(r.returncode == 0 and run(["extract", "--in", str(out)]).returncode == 0 and not leftovers(),
                  f"{label}: new output published", r.stdout.decode(errors="replace"))
            for stage in ("load", "work", "readback", "publish"):
                out.unlink(missing_ok=True)
                r = run_with(embed + ["--json"], RSE_UNSUPPORTED=unsupported, RSE_FAULT=f"create:{stage}",
                             RSE_FAULT_CREATE=str(out))
                detail = f"returncode {r.returncode}\n{r.stdout[-600:]}\n{r.stderr[-600:]}"
                check(r.returncode == 1 and b'"error_code": "output_exists"' in r.stdout,
                      f"{label}: created at {stage} is reported", detail)
                check(out.exists() and out.read_bytes() == b"intruder" and not leftovers(),
                      f"{label}: created at {stage} is kept", detail)
            out.unlink(missing_ok=True)
            r = run_with(replacing, RSE_UNSUPPORTED=unsupported, RSE_FAULT="create:publish", RSE_FAULT_CREATE=str(out))
            check(r.returncode == 0 and out.read_bytes() != b"intruder", f"{label}: --overwrite authorises it",
                  r.stderr.decode(errors="replace"))
        debug_new = work / "new-debug.json"
        r = run_with(["extract", "--in", str(marked), "--debug-json", str(debug_new), "--json"],
                     RSE_FAULT="create:work", RSE_FAULT_CREATE=str(debug_new))
        check(r.returncode == 1 and b'"error_code": "output_exists"' in r.stdout
              and debug_new.read_bytes() == b"intruder", "a debug file created meanwhile is kept",
              r.stdout.decode(errors="replace"))

        # --- allocation failures -----------------------------------------------------------------------------------
        def expect_out_of_memory(arguments, fault, label):
            out.write_bytes(previous)
            r = run(arguments + ["--json"], fault)
            detail = f"returncode {r.returncode}\n{r.stdout[-800:]}\n{r.stderr[-800:]}"
            try:
                result = json.loads(r.stdout)
            except ValueError:
                result = {}
            check(r.returncode == 1 and result.get("status") == "FAIL" and result.get("error_code") == "out_of_memory",
                  f"{label}: JSON out_of_memory", detail)
            check(out.read_bytes() == previous, f"{label}: previous output kept")
            h = run(arguments, fault)
            text = h.stdout + h.stderr
            check(h.returncode == 1 and b"Error: Not enough memory" in h.stderr, f"{label}: human diagnostic", detail)
            check(not any(said in text for said in (b"Extraction Result", b"Verification Result",
                                                    b"No recoverable watermark", b"no plausible header")),
                  f"{label}: not reported as a missing watermark", text.decode(errors="replace"))
            check(out.read_bytes() == previous and not leftovers(), f"{label}: nothing written")

        for stage in ("load", "work", "encode", "readback"):
            expect_out_of_memory(replacing, f"nomem:{stage}", f"embed, memory lost at {stage}")
        for command in ("extract", "verify"):
            for stage in ("load", "work"):
                expect_out_of_memory([command, "--in", str(marked)], f"nomem:{stage}",
                                     f"{command}, memory lost at {stage}")
        expect_out_of_memory(["info", "--in", str(marked)], "nomem:load", "info, memory lost at load")

        # A debug artifact must not describe a search that never finished.
        debug = work / "debug.json"
        r = run(["extract", "--in", str(marked), "--debug-json", str(debug), "--json"], "nomem:work")
        check(r.returncode == 1 and not debug.exists(), "no debug file from an aborted search")

        # Fail each large allocation in turn: every outcome is either a fully checked success or "out of memory".
        # A picture that only the step search can read, and only in one of the turned orientations; and one with no
        # watermark at all, where the search runs through every step and orientation.
        spec = importlib.util.spec_from_file_location("interface", root / "tests/regression/cli_interface_test.py")
        interface = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(interface)
        noise = random.Random(9)
        levels = [[noise.randrange(30, 222) for _ in range(160)] for _ in range(160)]
        interface.write_rows(work / "square.png", 640,
                             [[bytes((levels[y // 4][x // 4],) * 3) for x in range(640)] for y in range(640)])
        subprocess.run([binary, "embed", "--in", "square.png", "--out", "stepped.png", "--message", "turned",
                        "--step", "33.9"], cwd=work, check=True, capture_output=True)
        side, rows = interface.read_png_rows(work / "stepped.png")
        turned = dict(interface.orientations(rows))["mirrored, 90 degrees"]
        interface.write_rows(work / "turned.png", side, turned)

        # A grey picture whose transparency is restored after decoding, and the two encoders that allocate on their own.
        grey = work / "grey.png"

        def png_chunk(kind, data):
            return len(data).to_bytes(4, "big") + kind + data + zlib.crc32(kind + data).to_bytes(4, "big")

        scanlines = b"".join(b"\0" + bytes(levels[y // 4][x // 4] for x in range(640)) for y in range(480))
        grey.write_bytes(b"\x89PNG\r\n\x1a\n"
                         + png_chunk(b"IHDR", (640).to_bytes(4, "big") + (480).to_bytes(4, "big") + bytes((8, 0, 0, 0, 0)))
                         + png_chunk(b"tRNS", bytes((0, levels[0][0]))) + png_chunk(b"IDAT", zlib.compress(scanlines, 1))
                         + png_chunk(b"IEND", b""))
        for extension in ("webp", "jpg"):
            subprocess.run([binary, "embed", "--in", "square.png", "--out", f"made.{extension}", "--message", "codec"],
                           cwd=work, check=True, capture_output=True)
        for name, arguments in {
            "embed grey transparency": ["embed", "--in", str(grey), "--out", "kept.png", "--overwrite", "--message", "m"],
            "embed to webp": ["embed", "--in", str(grey), "--out", "kept.webp", "--overwrite", "--message", "m"],
            "embed to jpg": ["embed", "--in", "square.png", "--out", "kept.jpg", "--overwrite", "--message", "m"],
            "extract webp": ["extract", "--in", "made.webp"],
            "extract jpg": ["extract", "--in", "made.jpg"],
        }.items():
            kept = work / arguments[arguments.index("--out") + 1] if "--out" in arguments else None
            report = work / "count.txt"
            run(arguments + ["--json"], "count", report)
            total = int(report.read_text())
            wrong = []
            for n in range(1, total + 1):
                if kept:
                    kept.write_bytes(previous)
                r = run(arguments + ["--json"], f"nth:{n}")
                if b'"error_code": "out_of_memory"' not in r.stdout or (kept and kept.read_bytes() != previous):
                    wrong.append((n, r.returncode, r.stdout[-200:]))
            check(total > 0 and not wrong, f"{name}: every failed allocation is reported as out of memory", str(wrong[:3]))
            check(not leftovers(), f"{name}: sweep leaves no temporary files")

        sweeps = {
            "embed": replacing,
            "step search hit": ["extract", "--in", str(work / "turned.png"), "--step-search"],
            "step search miss": ["extract", "--in", str(work / "square.png"), "--step-search"],
            "extract": ["extract", "--in", str(marked)],
            "keyed miss": ["extract", "--in", str(source), "--key", "k"],
        }
        for name, arguments in sweeps.items():
            report = work / "count.txt"
            out.unlink(missing_ok=True)
            clean = run(arguments + ["--json"], "count", report)
            total = int(report.read_text())
            baseline = json.loads(clean.stdout)["status"]
            step = 1 if name.startswith("step search") else max(1, total // 120)
            tried, tolerated = 0, 0
            for n in range(1, total + 1, step):
                out.write_bytes(previous)
                r = run(arguments + ["--json"], f"nth:{n}")
                tried += 1
                try:
                    result = json.loads(r.stdout)
                except ValueError:
                    check(False, f"{name}, allocation {n}: unreadable result",
                          f"returncode {r.returncode}\n{r.stdout[-600:]}\n{r.stderr[-600:]}")
                    continue
                if result.get("error_code") == "out_of_memory":
                    if name == "embed":
                        check(out.read_bytes() == previous, f"{name}, allocation {n}: previous output kept")
                    continue
                tolerated += 1
                ok = result.get("status") == baseline
                if name == "embed":
                    ok = ok and result.get("verified") is True and run(["extract", "--in", str(out)]).returncode == 0
                elif name == "extract":
                    ok = ok and result.get("decoded_message") == "hello"
                elif name == "step search hit":
                    ok = ok and result.get("decoded_message") == "turned"
                elif name == "step search miss":
                    ok = False  # "no watermark" after a lost allocation would be a claim about a search that was cut short
                check(ok, f"{name}, allocation {n}: misreported", r.stdout.decode(errors="replace"))
            check(not leftovers(), f"{name}: sweep leaves no temporary files")
            print(f"{name}: {total} large allocations, {tried} failed one at a time, {tolerated} absorbed")
    finally:
        shutil.rmtree(work, ignore_errors=True)
    print(f"cli fault injection: {checks - len(failures)}/{checks} checks passed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
