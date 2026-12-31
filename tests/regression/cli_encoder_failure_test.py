#!/usr/bin/env python3
"""cli_encoder_failure_test.py <repo> <rse-with-failing-encoder>: an encoder that fails after the watermark has been
made, and an encoder whose file does not hold the message. The executable is every file of apps/cli except
cli_image_encode.cpp, linked with support/failing_encoder.cpp."""
import json
import os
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


def pixels(width, height):
    """The test picture's rows, red first."""
    return [bytes(v for x in range(width)
                  for v in ((40 + 170 * x // width) % 256, 40 + 170 * y // height, 90 + (x * 7 + y * 3) % 23))
            for y in range(height)]


def write_png(path, width, height, lines=None):
    rows = bytearray()
    for line in lines or pixels(width, height):
        rows.append(0)
        rows += line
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
    def run(*arguments, env=None):
        clean = {k: v for k, v in os.environ.items() if not k.startswith("RSE_TEST_")}
        return subprocess.run([binary, *arguments], cwd=work, capture_output=True, timeout=300,
                              env={**clean, **(env or {})})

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

    ordering(work, run, files, show)
    read_back(work, run, files, show, previous)

    (work / "steps.rsx").write_text('embed {\n  in: "in.png"\n  out: "w1.png"\n  message: "x"\n}\n'
                                    'embed {\n  in: "in.png"\n  out: "w2.png"\n  message: "y"\n}\n')
    before = files()
    r = run("run", "steps.rsx")
    check(r.returncode == 1 and b"could not be encoded" in r.stderr and b"w2.png" not in r.stdout + r.stderr
          and files() == before, "a workflow stops at the failed step and publishes nothing", show(r))


def ordering(work, run, files, show):
    """The encoder is reached only after embedding: what it is handed already carries the message."""
    message = "handed to the encoder"
    r = run("embed", "--in", "in.png", "--out", "o.png", "--message", message, "--json",
            env={"RSE_TEST_ENCODER_SEEN": "seen.raw"})
    check(r.returncode == 1 and json.loads(r.stdout or b"{}").get("error_code") == "output_encoding_failed",
          "ordering: the encoder was called and failed", show(r))
    check(not (work / "o.png").exists(), "ordering: nothing was published after it")
    seen = (work / "seen.raw").read_bytes() if (work / "seen.raw").exists() else b""
    source = b"".join(pixels(640, 480))
    check(len(seen) == len(source), "ordering: the encoder was handed the whole picture", str(len(seen)))
    if len(seen) != len(source):
        return
    lines = []
    for y in range(480):
        line = bytearray(seen[y * 1920:(y + 1) * 1920])
        line[0::3], line[2::3] = line[2::3], line[0::3]  # blue first in memory, red first in a PNG
        lines.append(bytes(line))
    changed = sum(a != b for a, b in zip(b"".join(lines), source))
    check(changed > 1000, "ordering: the picture had been changed by then", f"{changed} samples differ")
    write_png(work / "seen.png", 640, 480, lines)
    r = run("extract", "--in", "seen.png", "--json")
    check(json.loads(r.stdout or b"{}").get("decoded_message") == message,
          "ordering: the message was already in the picture handed to the encoder", show(r))
    for name in ("seen.raw", "seen.png"):
        (work / name).unlink()


def read_back(work, run, files, show, previous):
    """Nothing is published unless the encoded bytes give back exactly the intended message."""
    intended = "the message"
    made = {"good": intended, "other": "another message", "longer": intended + "!", "shorter": intended[:-1]}
    for name, message in made.items():
        r = run("embed", "--in", "in.png", "--out", f"{name}.png", "--message", message, env={"RSE_TEST_ENCODER": "encode"})
        check(r.returncode == 0, f"read-back: the {name} file is made", show(r))
    whole = (work / "good.png").read_bytes()
    (work / "cut.png").write_bytes(whole[:len(whole) // 2])
    embed = ["embed", "--in", "in.png", "--out", "o.png", "--message", intended, "--overwrite"]
    cases = [(name, "differs from the original") for name in ("other", "longer", "shorter")]
    cases += [("in", "recovery failed"), ("cut", "")]
    for name, reason in cases:
        (work / "o.png").write_bytes(previous)
        before = files()
        r = run(*embed, "--json", env={"RSE_TEST_ENCODER": f"file:{name}.png"})
        report = json.loads(r.stdout or b"{}")
        check(r.returncode == 1 and report.get("status") == "FAIL" and report.get("error_code") == "verification_failed"
              and reason in report.get("error", "") and "verified" not in report,
              f"read-back: a file holding {name}.png is refused for that reason", show(r))
        check((work / "o.png").read_bytes() == previous and files() == before,
              f"read-back ({name}): the old output is kept and no temporary file is left", str(files()))
        r = run(*embed, env={"RSE_TEST_ENCODER": f"file:{name}.png"})
        check(r.returncode == 1 and r.stdout == b"" and b"verification failed" in r.stderr.lower()
              and (work / "o.png").read_bytes() == previous,
              f"read-back ({name}): the human report says so", show(r))
    r = run(*embed, "--json", env={"RSE_TEST_ENCODER": "file:good.png"})
    check(r.returncode == 0 and (work / "o.png").read_bytes() == whole,
          "read-back: a file that holds the message is published, so the refusals above were about content", show(r))
    for name in [*made, "cut", "o"]:
        (work / f"{name}.png").unlink(missing_ok=True)


if __name__ == "__main__":
    sys.exit(main())
