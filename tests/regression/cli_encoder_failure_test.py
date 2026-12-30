#!/usr/bin/env python3
"""cli_encoder_failure_test.py <repo> <rse-with-failing-encoder>: an encoder that fails after the watermark has been
made. The executable is every file of apps/cli except cli_image_encode.cpp, linked with support/failing_encoder.cpp."""
import json
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

checks = 0
failures = 0


def check(ok, what, context=""):
    global checks, failures
    checks += 1
    if not ok:
        failures += 1
        print(f"[FAIL] {what}\n{context}", file=sys.stderr)


def chunk(kind, body):
    return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))


def write_png(path, width, height):
    rows = bytearray()
    for y in range(height):
        rows.append(0)
        for x in range(width):
            rows += bytes(((40 + 170 * x // width) % 256, 40 + 170 * y // height, 90 + (x * 7 + y * 3) % 23))
    path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
                     + chunk(b"IDAT", zlib.compress(bytes(rows), 6)) + chunk(b"IEND", b""))


def main():
    binary = str(Path(sys.argv[2]).resolve())
    work = Path(tempfile.mkdtemp(prefix="rse-encoder-"))
    try:
        run_tests(work, binary)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    print(f"cli encoder failure: {checks - failures}/{checks} checks passed")
    return 1 if failures else 0


def run_tests(work, binary):
    def run(*arguments):
        return subprocess.run([binary, *arguments], cwd=work, capture_output=True, timeout=300)

    def files():
        return sorted(p.name for p in work.iterdir())

    def show(r):
        return f"status {r.returncode}\n{r.stdout.decode(errors='replace')}\n{r.stderr.decode(errors='replace')}"

    write_png(work / "in.png", 640, 480)
    write_png(work / "large.png", 1136, 1136)  # the smallest side Mosaic takes
    r = run("info", "--in", "in.png", "--json")
    check(r.returncode == 0, "the executable runs, and reads pictures", show(r))
    previous = b"the previous output"
    for extension in ("png", "jpg", "webp", "bmp"):
        for protocol in ("classic", "mosaic"):
            if protocol == "mosaic" and extension != "png":
                continue
            out = f"out.{extension}"
            embed = ["embed", "--in", "large.png" if protocol == "mosaic" else "in.png", "--out", out, "--message", "x", "--protocol", protocol]
            expected = f"failed to save output image: {out} (the image could not be encoded as .{extension})"
            what = f"{protocol} .{extension}"
            before = files()
            r = run(*embed, "--json")
            report = json.loads(r.stdout or b"{}")
            check(r.returncode == 1 and report.get("status") == "FAIL"
                  and report.get("error_code") == "output_encoding_failed" and report.get("error") == expected
                  and "verified" not in report, f"{what}: classified, with no success report", show(r))
            check(files() == before, f"{what}: nothing is published and no temporary file is left", str(files()))
            (work / out).write_bytes(previous)
            r = run(*embed, "--overwrite")
            check(r.returncode == 1 and r.stdout == b"" and b"could not be encoded as" in r.stderr,
                  f"{what}: the human report says so", show(r))
            check((work / out).read_bytes() == previous and files() == sorted([*before, out]),
                  f"{what}: an existing output is kept as it was", str(files()))
            (work / out).unlink()

    (work / "steps.rsx").write_text('embed {\n  in: "in.png"\n  out: "w1.png"\n  message: "x"\n}\n'
                                    'embed {\n  in: "in.png"\n  out: "w2.png"\n  message: "y"\n}\n')
    before = files()
    r = run("run", "steps.rsx")
    check(r.returncode == 1 and b"could not be encoded" in r.stderr and b"w2.png" not in r.stdout + r.stderr
          and files() == before, "a workflow stops at the failed step and publishes nothing", show(r))


if __name__ == "__main__":
    sys.exit(main())
