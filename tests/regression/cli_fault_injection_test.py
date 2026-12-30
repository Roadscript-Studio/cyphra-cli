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


def load_support(root, name):
    spec = importlib.util.spec_from_file_location(name, root / f"tests/regression/support/{name}.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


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
    needs = load_support(root, "allocator").Checks(check)
    needs.use(binary)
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
            needs.allocator(r.returncode == 1 and result.get("status") == "FAIL" and result.get("error_code") == "out_of_memory",
                  f"{label}: JSON out_of_memory", detail)
            needs.allocator(out.read_bytes() == previous, f"{label}: previous output kept")
            h = run(arguments, fault)
            text = h.stdout + h.stderr
            needs.allocator(h.returncode == 1 and b"Error: Not enough memory" in h.stderr, f"{label}: human diagnostic", detail)
            needs.allocator(not any(said in text for said in (b"Extraction Result", b"Verification Result",
                                                    b"No recoverable watermark", b"no plausible header")),
                  f"{label}: not reported as a missing watermark", text.decode(errors="replace"))
            needs.allocator(out.read_bytes() == previous and not leftovers(), f"{label}: nothing written")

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
        needs.allocator(r.returncode == 1 and not debug.exists(), "no debug file from an aborted search")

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
        # A BMP with the old OS/2 header, which the CLI reads by way of a second header in memory.
        os2 = work / "os2.bmp"
        rows = bytes((x * 7 + y * 3) % 256 for y in range(480) for x in range(640 * 3))
        os2.write_bytes(b"BM" + (26 + len(rows)).to_bytes(4, "little") + bytes(4) + (26).to_bytes(4, "little")
                        + (12).to_bytes(4, "little") + (640).to_bytes(2, "little") + (480).to_bytes(2, "little")
                        + (1).to_bytes(2, "little") + (24).to_bytes(2, "little") + rows)

        # 32-bit BMPs with colour masks behind a 40-byte header, whose colours the CLI puts in order after decoding.
        def masked_bmp(path, width, height, masks):
            body = bytes((x * 7 + y * 3) % 256 for y in range(height) for x in range(width * 4))
            head = b"".join(v.to_bytes(4, "little") for v in (40, width, height, 1 | 32 << 16, 3, len(body), 0, 0, 0, 0))
            path.write_bytes(b"BM" + b"".join(v.to_bytes(4, "little") for v in (66 + len(body), 0, 66)) + head
                             + b"".join(m.to_bytes(4, "little") for m in masks) + body)

        masked = work / "masked.bmp"
        masked_bmp(masked, 640, 480, (0x000000FF, 0x0000FF00, 0x00FF0000))

        for name, arguments in {
            "embed grey transparency": ["embed", "--in", str(grey), "--out", "kept.png", "--overwrite", "--message", "m"],
            "embed to webp": ["embed", "--in", str(grey), "--out", "kept.webp", "--overwrite", "--message", "m"],
            "embed to jpg": ["embed", "--in", "square.png", "--out", "kept.jpg", "--overwrite", "--message", "m"],
            "extract webp": ["extract", "--in", "made.webp"],
            "extract jpg": ["extract", "--in", "made.jpg"],
            "embed OS/2 BMP": ["embed", "--in", str(os2), "--out", "kept.png", "--overwrite", "--message", "m"],
            "info OS/2 BMP": ["info", "--in", str(os2)],
            "embed masked BMP": ["embed", "--in", str(masked), "--out", "kept.png", "--overwrite", "--message", "m"],
            "info masked BMP": ["info", "--in", str(masked)],
        }.items():
            needs.sweep(name)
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
            needs.allocator(total > 0 and not wrong, f"{name}: every failed allocation is reported as out of memory",
                            str(wrong[:3]))
            needs.allocator(not leftovers(), f"{name}: sweep leaves no temporary files")

        # A file refused from its header never reaches the decoder: not one large buffer is asked for. The same file
        # within the limit does ask for them, so the count can tell the two apart.
        big = work / "big.png"
        deep = work / "deep.png"
        for path, depth, sample in ((big, 8, 3), (deep, 16, 6)):
            packer = zlib.compressobj(1)
            row = bytes(1 + 2000 * sample)
            body = b"".join(packer.compress(row) for _ in range(1500)) + packer.flush()
            path.write_bytes(b"\x89PNG\r\n\x1a\n"
                             + png_chunk(b"IHDR", (2000).to_bytes(4, "big") + (1500).to_bytes(4, "big")
                                         + bytes((depth, 2, 0, 0, 0)))
                             + png_chunk(b"IDAT", body) + png_chunk(b"IEND", b""))

        def large_allocations(arguments):
            report = work / "count.txt"
            r = run(arguments, "count", report)
            return int(report.read_text()), r.stdout

        outputs = ["--out", "refused.png", "--message", "m"]
        for command in ("info", "embed", "extract", "verify"):
            arguments = [command, "--in", str(big), "--json", *(outputs if command == "embed" else [])]
            count, said = large_allocations([*arguments, "--max-pixels", "1000000"])
            needs.allocator(count == 0, f"{command}: refused before any large buffer", f"{count} {said[-300:]}",
                            otherwise=b'"limit_exceeded"' in said)
            check(not (work / "refused.png").exists(), f"{command}: a refused file leaves no output")
            count, said = large_allocations([*arguments, "--max-pixels", "3000000"])
            needs.allocator(count > 0, f"{command}: decoded within the limit", f"{count} {said[-300:]}",
                            otherwise=b'"limit_exceeded"' not in said)
            (work / "refused.png").unlink(missing_ok=True)  # the accepted embed wrote it
        for name, arguments in {
            "embed": ["embed", *outputs], "keyed embed": ["embed", *outputs, "--key", "k"],
            "mosaic embed": ["embed", *outputs, "--protocol", "mosaic"], "extract": ["extract"], "verify": ["verify"],
        }.items():
            count, said = large_allocations([*arguments, "--in", str(deep), "--json"])
            # Nothing that grows with the picture: neither its pixels nor the Engine's table of block positions.
            needs.allocator(count == 0, f"{name}: 16-bit refused without a large buffer", f"{count} {said[-300:]}",
                            otherwise=b'"invalid_image"' in said)
        check(not (work / "refused.png").exists(), "16-bit refusals write nothing")

        # Masks that cannot be followed are refused from the header. The same file with usable ones is decoded.
        unusable, usable = work / "unusable.bmp", work / "usable.bmp"
        masked_bmp(unusable, 2000, 1500, (0x00FF0000, 0x00FF0000, 0x000000FF))
        masked_bmp(usable, 2000, 1500, (0x00FF0000, 0x0000FF00, 0x000000FF))
        for command in ("info", "embed", "extract", "verify"):
            arguments = [command, "--json", *(outputs if command == "embed" else [])]
            count, said = large_allocations([*arguments, "--in", str(unusable)])
            needs.allocator(count == 0, f"{command}: unusable masks, no large buffer", f"{count} {said[-300:]}",
                            otherwise=b'"invalid_image"' in said)
            count, said = large_allocations([*arguments, "--in", str(usable)])
            needs.allocator(count > 0, f"{command}: usable masks are decoded", f"{count} {said[-300:]}")
            (work / "refused.png").unlink(missing_ok=True)

        # `info` decodes such a picture to describe it. Only the JSON report gives figures worked out from its size.
        arguments = ["info", "--in", str(deep), "--message", "m"]
        on_screen, said = large_allocations(arguments)
        as_json, _ = large_allocations([*arguments, "--json"])
        needs.allocator(0 < on_screen < as_json, "info: no capacity worked out for a report that gives none",
                        f"{on_screen} {as_json}", otherwise=b"not suitable" in said)

        sweeps = {
            "embed": replacing,
            "step search hit": ["extract", "--in", str(work / "turned.png"), "--step-search"],
            "step search miss": ["extract", "--in", str(work / "square.png"), "--step-search"],
            "extract": ["extract", "--in", str(marked)],
            "keyed miss": ["extract", "--in", str(source), "--key", "k"],
        }
        for name, arguments in sweeps.items():
            needs.sweep(name)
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
            needs.allocator(not leftovers(), f"{name}: sweep leaves no temporary files")
            print(f"{name}: {total} large allocations, {tried} failed one at a time, {tolerated} absorbed")
    finally:
        shutil.rmtree(work, ignore_errors=True)
    print(f"cli fault injection: {checks - len(failures)}/{checks} checks passed{needs.summary()}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
