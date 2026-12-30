#!/usr/bin/env python3
"""cli_resource_test.py <repo> <rse>: resource limits, confirmation and refusal, on the built executable.

The computer's memory figures are made up (support/system_inject.c), so that small pictures meet every boundary and the
results do not depend on the machine. Large sizes are headers only: nothing large is ever processed."""
import fcntl
import importlib.util
import json
import os
import pty
import select
import shutil
import struct
import subprocess
import sys
import tempfile
import termios
import time
import zlib
from pathlib import Path

checks = 0
failures = 0
MIB = 1 << 20
GIB = 1 << 30
FIXED = 64 * MIB


def check(ok, what, context=""):
    global checks, failures
    checks += 1
    if not ok:
        failures += 1
        print(f"[FAIL] {what}\n{context}", file=sys.stderr)


def load_support(root, name):
    spec = importlib.util.spec_from_file_location(name, root / f"tests/regression/support/{name}.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def chunk(kind, body):
    return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))


def write_png(path, width, height, depth=8):
    """A smooth, textured RGB picture."""
    rows = bytearray()
    for y in range(height):
        rows.append(0)
        for x in range(width):
            pixel = ((40 + 170 * x // width) % 256, 40 + 170 * y // height, 90 + (x * 7 + y * 3) % 23)
            rows += bytes(v for s in pixel for v in ((s,) if depth == 8 else (s, s)))
    path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, depth, 2, 0, 0, 0))
                     + chunk(b"IDAT", zlib.compress(bytes(rows), 6)) + chunk(b"IEND", b""))


def write_large_png(path, width, height):
    """A large RGB picture made quickly, by repeating one row."""
    row = bytes([0]) + bytes((40 + x // 7) % 256 for x in range(width * 3))
    packer = zlib.compressobj(1)
    body = b"".join(packer.compress(row) for _ in range(height)) + packer.flush()
    path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
                     + chunk(b"IDAT", body) + chunk(b"IEND", b""))


def write_header(path, width, height):
    """A PNG that only says how large it is: whatever gets as far as decoding it fails there."""
    path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
                     + chunk(b"IDAT", zlib.compress(bytes(64))) + chunk(b"IEND", b""))


def write_bmp_header(path, width, height):
    """A 24-bit BMP that only says how large it is."""
    path.write_bytes(b"BM" + struct.pack("<IHHI", 54, 0, 0, 54)
                     + struct.pack("<IiiHHIIiiII", 40, width, height, 1, 24, 0, 0, 0, 0, 0, 0))


def main():
    if sys.platform != "darwin":
        print("skipped: the memory figures are replaced with a macOS facility")
        return 0
    root, binary = Path(sys.argv[1]).resolve(), str(Path(sys.argv[2]).resolve())
    needs = load_support(root, "allocator").Checks(check)
    needs.use(binary)
    work = Path(tempfile.mkdtemp(prefix="rse-resource-"))
    try:
        support = root / "tests/regression/support"
        libraries = []
        for name in ("system_inject", "fault_inject"):
            library = work / f"{name}.dylib"
            subprocess.run(["cc", "-dynamiclib", "-O1", "-o", str(library), str(support / f"{name}.c")], check=True)
            libraries.append(str(library))
        run_tests(work, binary, libraries, needs)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    print(f"cli resource limits: {checks - failures}/{checks} checks passed{needs.summary()}")
    return 1 if failures else 0


def run_tests(work, binary, libraries, needs):
    system, fault = libraries
    base = {k: v for k, v in os.environ.items() if k not in ("CI", "NO_COLOR") and not k.startswith("RSE_")}

    def environment(memory=64 * GIB, pressure=1, ci=None, count=None):
        env = dict(base, DYLD_INSERT_LIBRARIES=system, RSE_TEST_MEMSIZE=str(memory), RSE_TEST_PRESSURE=str(pressure))
        if ci is not None:
            env["CI"] = ci
        if count is not None:
            env.update(DYLD_INSERT_LIBRARIES=f"{system}:{fault}", RSE_FAULT="count", RSE_FAULT_REPORT=str(count))
        return env

    def run(*arguments, stdin=b"", **figures):
        return subprocess.run([binary, *map(str, arguments)], cwd=work, input=stdin, capture_output=True,
                              timeout=300, env=environment(**figures))

    def terminal(*arguments, answer=None, delay=0.0, background=False, keep_stdout=False, **figures):
        """Runs on a new controlling terminal: standard input and error, and output unless it is kept apart. An
        `answer` is typed when the question appears; b'' stands for end of input."""
        master, slave = pty.openpty()

        def attach():
            os.setsid()
            fcntl.ioctl(0, termios.TIOCSCTTY, 0)

        command = [binary, *map(str, arguments)]
        if background:  # the same terminal, but another process group holds its foreground
            command = [sys.executable, "-I", "-c",
                       "import subprocess,sys\n"
                       "p=subprocess.Popen(sys.argv[1:], process_group=0)\n"
                       "try:\n sys.exit(p.wait(timeout=60))\n"
                       "except subprocess.TimeoutExpired:\n p.kill(); print('STILL WAITING'); sys.exit(99)\n",
                       *command]
        process = subprocess.Popen(command, cwd=work, stdin=slave, stderr=slave,
                                   stdout=subprocess.PIPE if keep_stdout else slave, preexec_fn=attach,
                                   env=environment(**figures))
        os.close(slave)
        seen, sent, end = b"", False, time.time() + 120
        while time.time() < end:
            ready = select.select([master], [], [], 0.1)[0]
            if not ready:
                if process.poll() is not None:
                    break
                continue
            try:
                data = os.read(master, 4096)
            except OSError:
                break
            if not data:
                break
            seen += data
            if not sent and answer is not None and b"[y/N] " in seen:
                time.sleep(delay)
                os.write(master, answer if answer else b"\x04")
                sent = True
        try:
            status = process.wait(timeout=20)
        except subprocess.TimeoutExpired:
            process.kill()
            status = process.wait()
            seen += b"STILL WAITING"
        os.close(master)
        out = process.stdout.read() if keep_stdout else b""
        return status, seen.decode(errors="replace").replace("\r\n", "\n"), out.decode(errors="replace")

    def show(r):
        return f"status {r.returncode}\n{r.stdout.decode(errors='replace')}\n{r.stderr.decode(errors='replace')}"

    def code_of(r):
        try:
            return json.loads(r.stdout).get("error_code")
        except ValueError:
            return "not JSON"

    write_png(work / "small.png", 640, 480)
    write_png(work / "medium.png", 1200, 900)
    write_png(work / "deep.png", 320, 240, depth=16)
    classic_sizes = (("c48", (8000, 6000), False), ("c48_8", (8064, 6048), False), ("c50under", (310559, 161), False),
                     ("c50", (10000, 5000), False), ("c50over", (14041, 3561), True))
    mosaic_sizes = (("m24", (6000, 4000), False), ("m24_5", (5712, 4284), False), ("m25under", (5001, 4999), False),
                    ("m25", (5000, 5000), False), ("m25over", (5101, 4901), True))
    for name, size, _ in classic_sizes + mosaic_sizes:
        write_header(work / f"{name}.png", *size)
    for name, size in (("h54", (9000, 6000)),
                       ("side", (2_000_000, 100)), ("area", (40000, 30000)), ("wide", (16384, 16))):
        write_header(work / f"{name}.png", *size)
    subprocess.run([binary, "embed", "--in", "small.png", "--out", "marked.png", "--message", "hello", "--json"],
                   cwd=work, check=True, capture_output=True)

    def embed_bytes(width, height):
        return FIXED + 32 * width * height

    needed = embed_bytes(640, 480)
    embed = ["embed", "--in", "small.png", "--out", "out.png", "--message", "hello"]
    out = work / "out.png"

    def fresh():
        out.unlink(missing_ok=True)

    # ---- the preferred memory budget, a quarter of the installed memory ----
    for memory, allowed, label in ((needed * 4 + 4, True, "under"), (needed * 4, True, "at"),
                                   (needed * 4 - 4, False, "over")):
        fresh()
        r = run(*embed, "--json", memory=memory)
        check((r.returncode == 0) == allowed and out.exists() == allowed, f"memory budget: {label}", show(r))
        if not allowed:
            check(code_of(r) == "confirmation_required" and b"--allow-large-image" in r.stdout,
                  "over the budget says how", show(r))
    over = needed * 4 - 4
    fresh()
    r = run(*embed, "--allow-large-image", "--json", memory=over)
    check(r.returncode == 0 and json.loads(r.stdout)["verified"] is True, "permission, budget", show(r))
    for command in (["extract", "--in", "marked.png"], ["verify", "--in", "marked.png"], ["info", "--in", "small.png"]):
        r = run(*command, "--json", memory=80 * MIB)
        check(code_of(r) == "confirmation_required", f"budget applies to {command[0]}", show(r))
        r = run(*command, "--json", "--allow-large-image", memory=80 * MIB)
        check(r.returncode == 0, f"permission for {command[0]}", show(r))

    # ---- which estimate a command uses ----
    pixels = 640 * 480
    for command, per_pixel in ((["info", "--in", "small.png"], 8), (["extract", "--in", "marked.png"], 20),
                               (["verify", "--in", "marked.png"], 20),
                               (["extract", "--in", "marked.png", "--step-search"], 32),
                               (embed, 32),
                               (["embed", "--in", "small.png", "--out", "out.webp", "--message", "x"], 56),
                               (["info", "--in", "deep.png"], 16)):
        px = 320 * 240 if "deep.png" in command else pixels
        estimate = FIXED + per_pixel * px
        for memory, allowed in ((estimate * 4, True), (estimate * 4 - 4, False)):
            fresh()
            (work / "out.webp").unlink(missing_ok=True)
            r = run(*command, "--json", memory=memory)
            check((code_of(r) != "confirmation_required") == allowed,
                  f"estimate of {' '.join(command)}: {per_pixel} B/px, {'at' if allowed else 'over'}", show(r))

    # Mosaic info that tries the embedding is judged as an embedding, not as a look at the picture.
    write_header(work / "square.png", 1200, 1200)
    estimate = FIXED + 96 * 1200 * 1200
    for memory, expected in ((estimate * 4, "invalid_image"), (estimate * 4 - 4, "confirmation_required")):
        r = run("info", "--in", "square.png", "--protocol", "mosaic", "--message", "x", "--json", memory=memory)
        check(code_of(r) == expected, f"estimate of a Mosaic trial: {expected}", show(r))

    # ---- the preferred resolution ----
    for source, _, asks in classic_sizes:
        r = run("extract", "--in", f"{source}.png", "--json")
        check(code_of(r) == ("confirmation_required" if asks else "invalid_image"),
              f"Classic preferred resolution, {source}", show(r))
    for source, _, asks in mosaic_sizes:
        r = run("extract", "--in", f"{source}.png", "--protocol", "mosaic", "--json")
        check(code_of(r) == ("confirmation_required" if asks else "invalid_image"),
              f"Mosaic preferred resolution, {source}", show(r))
    r = run("info", "--in", "h54.png", "--json")
    check(code_of(r) == "invalid_image", "ordinary info is not asked about resolution", show(r))
    r = run("info", "--in", "h54.png", "--message", "x", "--json")
    check(code_of(r) == "invalid_image", "Classic info with a message embeds nothing and is not asked", show(r))
    r = run("info", "--in", "m25over.png", "--protocol", "mosaic", "--message", "x", "--json")
    check(code_of(r) == "confirmation_required", "Mosaic info that tries the embedding is asked", show(r))
    r = run("info", "--in", "m25over.png", "--protocol", "mosaic", "--json")
    check(code_of(r) == "invalid_image", "Mosaic info without a message is not", show(r))

    # ---- what no permission changes ----
    for source in ("side", "area"):
        r = run("extract", "--in", f"{source}.png", "--allow-large-image", "--json")
        check(code_of(r) == "image_too_large", f"decoder ceiling, {source}", show(r))
    for name in ("big.webp", "big.jpg"):
        source = "wide" if name.endswith("webp") else "side"
        r = run("embed", "--in", f"{source}.png", "--out", name, "--message", "x", "--allow-large-image", "--json")
        check(code_of(r) == ("output_encoding_failed" if source == "wide" else "image_too_large")
              and not (work / name).exists(), f"encoder limit, {name}", show(r))
    r = run("extract", "--in", "h54.png", "--allow-large-image", "--max-pixels", "1000000", "--json")
    check(code_of(r) == "limit_exceeded", "--max-pixels is not permitted past", show(r))
    for memory, label in ((embed_bytes(640, 480) - 1, "more than installed"),):
        fresh()
        r = run(*embed, "--allow-large-image", "--json", memory=memory)
        check(code_of(r) == "resource_refused" and not out.exists(), label, show(r))
        r = run(*embed, "--allow-large-image", "--json", memory=memory + 1)
        check(r.returncode == 0, "exactly the installed memory", show(r))
        fresh()
        r = run(*embed, "--allow-large-image", "--no-resource-notices", memory=memory)
        check(r.returncode == 1 and b"Error:" in r.stderr and b"does not change this" in r.stderr,
              "a refusal is not a notice", show(r))
    r = run("info", "--in", "small.png", "--allow-large-image", "--json", pressure=4)
    check(code_of(r) == "resource_refused" and b"memory pressure" in r.stdout, "critical pressure", show(r))
    for level in (1, 2, "fail"):
        r = run("info", "--in", "small.png", "--json", pressure=level)
        check(r.returncode == 0 and r.stderr == b"", f"pressure {level}, small picture", show(r))

    # ---- notices: on standard error, never changing the result, and silenced on request ----
    fresh()
    quiet = run(*embed, "--json")
    fresh()
    r = run(*embed, "--json", memory="fail")
    check(r.returncode == 0 and b"8.0 GiB is assumed" in r.stderr and b"assumed" not in r.stdout
          and set(json.loads(r.stdout)) == set(json.loads(quiet.stdout)), "unknown memory is noted", show(r))
    fresh()
    r = run(*embed, "--json", "--no-resource-notices", memory="fail")
    check(r.returncode == 0 and r.stderr == b"", "notices silenced", show(r))
    fresh()
    r = run("embed", "--in", "c48.png", "--out", "out.png", "--message", "x", "--json", pressure=2)
    check(b"memory pressure" in r.stderr and b"expected to use" in r.stderr, "pressure and size are noted", show(r))
    # The assumed figure is never given as this computer's, in a refusal or a question, with notes off too.
    write_header(work / "enormous.png", 17000, 17000)
    for extra in ([], ["--json"]):
        r = run("embed", "--in", "enormous.png", "--out", "out.png", "--message", "x", "--allow-large-image",
                "--no-resource-notices", *extra, memory="fail")
        said = r.stdout + r.stderr
        check(r.returncode == 1 and b"8.0 GiB assumed" in said and b"GiB in this computer" not in said,
              f"a refusal calls the figure assumed {extra}", show(r))
        r = run("embed", "--in", "m25.png", "--out", "out.png", "--message", "x", "--protocol", "mosaic",
                "--no-resource-notices", *extra, memory="fail")
        check(b"of an assumed 8.0 GiB" in r.stdout + r.stderr, f"a budget calls the figure assumed {extra}", show(r))
        r = run("embed", "--in", "m25.png", "--out", "out.png", "--message", "x", "--protocol", "mosaic", *extra,
                memory=8 * GIB)
        check(b"memory budget of 2.0 GiB" in r.stdout + r.stderr and b"assumed" not in r.stdout + r.stderr,
              f"a budget from a figure that was read {extra}", show(r))
    status, text, _ = terminal("embed", "--in", "m25.png", "--out", "out.png", "--message", "x", "--protocol", "mosaic",
                               answer=b"n\n", memory="fail")
    check(text.count("of an assumed 8.0 GiB") == 2, "the question and its figures call it assumed", text)

    r = run("extract", "--in", "h54.png", "--no-resource-notices", "--json")
    check(code_of(r) == "confirmation_required", "silencing notices permits nothing", show(r))

    # ---- nothing that can wait for an answer does ----
    asked = needed * 4 - 4
    for label, extra, figures in (("--json", ["--json"], {}), ("--non-interactive", ["--non-interactive"], {}),
                                  ("CI", [], {"ci": "true"})):
        fresh()
        status, text, _ = terminal(*embed, *extra, answer=b"y\n", memory=asked, **figures)
        check(status == 1 and "[y/N]" not in text and "STILL" not in text and not out.exists(),
              f"no question: {label}", text)
    for label, value in (("CI=false", "false"), ("CI=0", "0"), ("CI empty", "")):
        fresh()
        status, text, _ = terminal(*embed, answer=b"y\n", memory=asked, ci=value)
        check(status == 0 and "[y/N]" in text, f"asked with {label}", text)
    fresh()
    status, text, _ = terminal(*embed, answer=b"y\n", memory=asked, background=True)
    check(status == 1 and "[y/N]" not in text and "STILL" not in text, "no question in the background", text)
    for label, streams in (("input piped", {"input": b"y\n"}), ("input empty", {"input": b""})):
        fresh()
        r = run(*embed, stdin=streams["input"], memory=asked)
        check(r.returncode == 1 and b"[y/N]" not in r.stderr and not out.exists()
              and b"--allow-large-image" in r.stderr, f"no question: {label}", show(r))
    fresh()
    # The same with the question's own stream on a terminal: only standard input says nobody is there.
    fresh()
    master, slave = pty.openpty()

    def attach():
        os.setsid()
        fcntl.ioctl(2, termios.TIOCSCTTY, 0)

    process = subprocess.Popen([binary, *embed], cwd=work, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                               stderr=slave, preexec_fn=attach, env=environment(memory=asked))
    os.close(slave)
    process.stdin.write(b"y\n")
    process.stdin.close()
    seen = b""
    while select.select([master], [], [], 30)[0]:
        try:
            data = os.read(master, 4096)
        except OSError:
            break
        if not data:
            break
        seen += data
    status = process.wait(timeout=60)
    os.close(master)
    check(status == 1 and b"[y/N]" not in seen and not out.exists(), "piped input is not an answer on a terminal",
          seen.decode(errors="replace"))
    # A second reader of the same pipe shows what was left in it. (A system shell would drop the injected library.)
    shared = ("import os,subprocess,sys\n"
              "env=dict(os.environ, DYLD_INSERT_LIBRARIES=os.environ['RSE_WRAPPED'])\n"
              "subprocess.run(sys.argv[1:], env=env)\n"
              "sys.stdout.write(sys.stdin.read())\n")
    piped = dict(environment(memory=asked), RSE_WRAPPED=system)
    r = subprocess.run([sys.executable, "-I", "-c", shared, binary, *embed], cwd=work, input=b"y\nrest\n",
                       capture_output=True, timeout=300, env=piped)
    check(r.stdout == b"y\nrest\n" and not out.exists(), "piped input is left unread", show(r))
    master, slave = pty.openpty()  # a terminal to type at, but nowhere visible to put the question
    r = subprocess.run([binary, *embed], cwd=work, stdin=slave, capture_output=True, timeout=300,
                       env=environment(memory=asked))
    os.close(slave)
    os.close(master)
    check(r.returncode == 1 and b"[y/N]" not in r.stderr, "no question with errors redirected", show(r))

    # ---- the question ----
    for label, answer, yes in (("y", b"y\n", True), ("yes", b"  YES \n", True), ("Enter", b"\n", False),
                               ("end of input", b"", False), ("n", b"n\n", False), ("something else", b"sure\n", False),
                               ("yep", b"yep\n", False)):
        fresh()
        status, text, _ = terminal(*embed, answer=answer, memory=asked)
        check(text.count("[y/N]") == 1, f"asked once: {label}", text)
        check(out.exists() == yes and status == (0 if yes else 1), f"answer {label}", text)
        if not yes:
            check("Nothing was written" in text, f"answer {label} says so", text)
    for word in ("Dimensions", "Protocol", "embed", "Estimated memory", "about 80 MiB", "Preferred memory", "Classic"):
        check(word in text, f"the question gives {word}", text)
    fresh()
    status, text, _ = terminal(*embed, answer=b"\x03", memory=asked)
    check(status != 0 and not out.exists() and "Interrupted" in text and not list(work.glob("*rse-tmp*")),
          "interrupted at the question", text)
    fresh()
    status, text, _ = terminal(*embed, answer=b"y\n", delay=2.0, memory=asked)
    spent = float(text.split("Processing time")[1].split(":")[1].split("s")[0])
    check(status == 0 and spent < 1.5, "time at the question is not processing time", text)
    status, text, shown = terminal("extract", "--in", "marked.png", answer=b"y\n", keep_stdout=True, memory=80 * MIB)
    check(status == 0 and "[y/N]" in text and "[y/N]" not in shown and "hello" in shown,
          "asked on standard error, so results can be redirected", text + shown)
    status, text, _ = terminal(*embed, "--overwrite", answer=b"y\n")
    check(status == 0 and "[y/N]" not in text, "an ordinary operation asks nothing", text)
    status, text, _ = terminal(*embed, "--overwrite", answer=b"y\n", memory=embed_bytes(640, 480) - 1)
    check(status == 1 and "[y/N]" not in text, "no question before a refusal", text)
    fresh()
    status, text, _ = terminal("embed", "--in", "h54.png", "--out", "out.png", "--message", "x" * 60000,
                               answer=b"y\n")
    check(status == 1 and "[y/N]" not in text and "too long" in text, "no question about a message that cannot fit",
          text)

    # A picture that cannot be processed is told why, not asked about its size.
    write_header(work / "strip.png", 1000, 30000)
    narrow = ["embed", "--in", "strip.png", "--out", "out.png", "--message", "x", "--protocol", "mosaic"]
    fresh()
    status, text, _ = terminal(*narrow, answer=b"y\n")
    check(status == 1 and "[y/N]" not in text and "minimum supported dimension" in text,
          "no question about a picture too narrow for Mosaic", text)
    r = run(*narrow, "--json")
    check(code_of(r) == "processing_error" and b"1000x30000" in r.stdout, "too narrow for Mosaic, JSON", show(r))

    # ---- nothing large is made for a picture that is refused ----
    for label, arguments, figures in (
            ("needs permission", ["embed", "--in", "h54.png", "--out", "out.png", "--message", "x"], {}),
            ("needs permission, extract", ["extract", "--in", "h54.png"], {}),
            ("refused for memory", ["extract", "--in", "h54.png", "--allow-large-image"], {"memory": GIB}),
            ("critical pressure", ["embed", "--in", "h54.png", "--out", "out.png", "--message", "x"], {"pressure": 4}),
            ("encoder limit", ["embed", "--in", "wide.png", "--out", "big.webp", "--message", "x"], {}),
            ("past the decoder", ["extract", "--in", "area.png"], {})):
        report = work / "count"
        report.unlink(missing_ok=True)
        r = run(*arguments, "--json", count=report, **figures)
        needs.allocator(report.read_text().strip() == "0", f"no large allocation: {label}",
                        show(r) + report.read_text(), otherwise=r.returncode == 1)
    report = work / "count"
    run("info", "--in", "small.png", "--json", count=report)
    needs.allocator(int(report.read_text()) > 0, "the counting works", report.read_text())

    # ---- Mosaic info with a message: the Engine's plan comes before the question, so it has to be earned ----
    planning = ["info", "--in", "h54.png", "--protocol", "mosaic", "--message", "x", "--json"]
    report = work / "count"
    for label, figures, expected in (("critical pressure", {"pressure": 4}, "resource_refused"),
                                     ("more than installed", {"memory": 256 * MIB}, "resource_refused")):
        report.unlink(missing_ok=True)
        r = run(*planning, "--allow-large-image", count=report, **figures)
        needs.allocator(report.read_text().strip() == "0", f"no plan is made: {label}", show(r) + report.read_text(),
                        otherwise=code_of(r) == expected)
    report.unlink(missing_ok=True)
    r = run("info", "--in", "area.png", "--protocol", "mosaic", "--message", "x", "--allow-large-image", "--json",
            count=report)
    needs.allocator(report.read_text().strip() == "0", "no plan past the decoder", show(r),
                    otherwise=code_of(r) == "image_too_large")
    # A message no Mosaic plan holds: nothing is tried, so nobody is asked and no embedding is judged.
    long_message = "x" * 200
    r = run(*planning[:-2], long_message, "--json")
    check(code_of(r) == "invalid_image", "no permission for a trial that would not happen", show(r))
    status, text, _ = terminal(*planning[:-2], long_message, answer=b"y\n")
    check("[y/N]" not in text, "no question for a trial that would not happen", text)
    status, text, _ = terminal(*planning[:-1], answer=b"y\n")
    check(text.count("[y/N]") == 1 and "Processing it" in text, "one question for a trial", text)
    # The judgement before the plan applies no preference: with a budget that even looking at the picture exceeds, a
    # message that cannot fit is asked about as information, once, not refused.
    r = run(*planning[:-2], long_message, "--json", memory=GIB)
    check(code_of(r) == "confirmation_required", "preferences wait for the operation that will run", show(r))
    status, text, _ = terminal(*planning[:-2], long_message, answer=b"y\n", memory=GIB)
    check(text.count("[y/N]") == 1 and "not a readable image" in text, "and are asked about once", text)
    # One plan for the judgement and the report. Its allocations are only large enough to be counted on a large picture.
    # Nothing is embedded on this one: neither run has a trial.
    write_large_png(work / "planned.png", 5000, 5000)
    write_png(work / "mosaic.png", 1600, 1600)
    counts = []
    for extra in ([], ["--message", long_message]):
        report.unlink(missing_ok=True)
        r = run("info", "--in", "planned.png", "--protocol", "mosaic", *extra, "--json", count=report)
        check(r.returncode == 0 and json.loads(r.stdout)["supported"] is True, f"Mosaic info {len(extra)}", show(r))
        counts.append(int(report.read_text()))
    needs.allocator(counts[0] == counts[1] and counts[0] > 0, "the plan is made once",
                    f"large allocations without and with a message: {counts}",
                    otherwise=json.loads(r.stdout)["fits"] is False)
    r = run("info", "--in", "mosaic.png", "--protocol", "mosaic", "--message", "x", "--json")
    check(r.returncode == 0 and json.loads(r.stdout)["fits"] is True, "a trial that fits", show(r))
    r = run("info", "--in", "mosaic.png", "--protocol", "mosaic", "--message", "x", "--json", memory=GIB // 2)
    check(code_of(r) == "confirmation_required", "a trial over the budget still needs permission", show(r))
    r = run("info", "--in", "mosaic.png", "--protocol", "mosaic", "--message", long_message, "--json",
            memory=GIB // 2)
    check(r.returncode == 0 and json.loads(r.stdout)["fits"] is False, "too long over the same budget: no trial",
          show(r))

    # ---- a header without a size is not decoded ----
    (work / "nosize.png").write_bytes(b"\x89PNG\r\n\x1a\n" + bytes(40))
    fresh()
    for command in (["info"], ["extract"], ["embed", "--out", "out.png", "--message", "x"]):
        report.unlink(missing_ok=True)
        r = run(*command, "--in", "nosize.png", "--json", count=report)
        needs.allocator(report.read_text().strip() == "0", f"{command[0]} of a header without a size", show(r),
                        otherwise=code_of(r) == "invalid_image")
    r = run("info", "--in", "absent.png", "--json")
    check(code_of(r) == "input_not_found", "a missing file is still missing", show(r))

    # ---- workflows ----
    def step(source, target, protocol="classic"):
        return (f'embed {{\n  in: "{source}"\n  out: "{target}"\n  msg_block: "hello"\n'
                f'  protocol: {protocol}\n}}\n')

    def clear():
        for p in work.glob("w*.png"):
            p.unlink()

    (work / "w.rsx").write_text(step("small.png", "w1.png") + step("medium.png", "w2.png")
                                + step("small.png", "w3.png"))
    between = embed_bytes(1000, 900) * 4  # the small step is within the budget, the medium one is not
    clear()
    r = run("run", "w.rsx", memory=between)
    check(r.returncode == 1 and (work / "w1.png").exists() and not (work / "w2.png").exists()
          and not (work / "w3.png").exists(), "a workflow stops at the step over the budget, keeping the first", show(r))
    check(b"--allow-large-image" in r.stderr and b"step 2" in r.stderr and b"Failed step         : 2" in r.stdout,
          "which step, and how", show(r))
    clear()
    status, text, _ = terminal("run", "w.rsx", answer=b"y\n", memory=between)
    check(status == 1 and "[y/N]" not in text and not (work / "w2.png").exists(), "a workflow never asks", text)
    for extra in ([], ["--non-interactive"]):
        clear()
        r = run("run", "w.rsx", "--allow-large-image", *extra, memory=between)
        check(r.returncode == 0 and all((work / f"w{i}.png").exists() for i in (1, 2, 3)),
              f"permission for every step {extra}", show(r))
    clear()
    r = run("run", "w.rsx", "--allow-large-image", memory=embed_bytes(1000, 900))
    # The first step fits only in a process of the usual size.
    needs.process_size((work / "w1.png").exists(), "permission does not pass the computer's memory in a workflow",
                       show(r), otherwise=r.returncode == 1 and not (work / "w2.png").exists())
    clear()
    (work / "one.rsx").write_text(step("small.png", "w1.png"))
    r = run("run", "one.rsx", "--allow-large-image", memory=embed_bytes(640, 480) + MIB // 4)
    check(r.returncode == 1 and b"more than the" in r.stderr and not (work / "w1.png").exists(),
          "what the process already holds counts against the computer", show(r))
    r = run("run", "one.rsx", "--no-resource-notices", memory="fail")
    check(r.returncode == 0 and b"assumed" not in r.stderr, "a workflow can be silenced", show(r))
    clear()
    r = run("run", "one.rsx", memory="fail")
    check(r.returncode == 0 and b"assumed" in r.stderr, "and notes otherwise", show(r))
    clear()
    r = run("run", "w.rsx", "--dry-run", memory=GIB // 16, pressure=4)
    check(r.returncode == 0 and not list(work.glob("w?.png")), "a dry run judges no resources", show(r))

    # ---- very wide and tall narrow pictures ----
    write_header(work / "strip.png", 1_000_000, 48)
    strip = ["embed", "--in", "strip.png", "--out", "s.png", "--message", "x"]
    r = run(*strip, "--json", memory=16 * GIB)
    check(code_of(r) == "invalid_image" and b"about 3.7 GiB" in r.stderr,
          "a wide strip within the budget goes on, with its corrected figure noted", show(r))
    r = run(*strip, "--json", memory=8 * GIB)
    check(code_of(r) == "confirmation_required" and b"memory budget of 2.0 GiB" in r.stdout
          and b"about 3.7 GiB" in r.stdout, "a wide strip over the budget needs permission", show(r))
    r = run(*strip, "--allow-large-image", "--json", memory=2 * GIB)
    check(code_of(r) == "resource_refused" and b"about 3.7 GiB" in r.stdout,
          "a wide strip past the computer is refused despite permission", show(r))
    write_header(work / "tall.png", 16, 1_000_000)
    write_header(work / "column.png", 64, 200_000)
    r = run("extract", "--in", "tall.png", "--json", memory=2 * GIB)
    check(code_of(r) == "confirmation_required" and b"about 740 MiB" in r.stdout,
          "a tall narrow picture is judged as recovery turns it", show(r))
    r = run("extract", "--in", "column.png", "--json", memory=2 * GIB)
    check(code_of(r) == "invalid_image", "a tall picture of 64 columns is not", show(r))
    (work / "strips.rsx").write_text('embed {\n  in: "strip.png"\n  out: "s1.png"\n  message: "x"\n}\n')
    r = run("run", "strips.rsx", memory=8 * GIB)
    check(r.returncode != 0 and b"preferred memory budget" in r.stderr, "a workflow step goes by the same figure",
          show(r))

    # ---- PNG's side limit, reading ----
    for name, size in (("wide", (1_000_001, 16)), ("high", (16, 1_000_001))):
        write_header(work / f"{name}-over.png", *size)
        source = f"{name}-over.png"
        for arguments in (["extract", "--in", source], ["verify", "--in", source], ["info", "--in", source],
                          ["info", "--in", source, "--protocol", "mosaic", "--message", "x"],
                          ["embed", "--in", source, "--out", "p.bmp", "--message", "x"]):
            r = run(*arguments, "--allow-large-image", "--json")
            check(code_of(r) == "image_too_large" and b"libpng" not in r.stderr,
                  f"{arguments[0]} refuses a PNG past 1,000,000 pixels on a side ({name})", show(r))
        r = run("extract", "--in", source, memory=GIB)
        check(r.returncode == 1 and b"1,000,000 pixels on a side" in r.stderr and b"Continue" not in r.stderr,
              f"the PNG limit is explained ({name})", show(r))
    write_header(work / "widest-read.png", 1_000_000, 16)
    r = run("extract", "--in", "widest-read.png", "--json")
    check(code_of(r) == "invalid_image", "exactly 1,000,000 goes on to the decoder", show(r))
    write_bmp_header(work / "over.bmp", 1_000_001, 16)
    r = run("extract", "--in", "over.bmp", "--json")
    check(code_of(r) == "invalid_image", "a BMP past PNG's limit is not held to it", show(r))

    # ---- PNG's side limit, writing ----
    write_bmp_header(work / "high.bmp", 16, 1_000_001)
    for source in ("over.bmp", "high.bmp"):
        for out in ("p.png", "p.PNG", "p.apng"):
            r = run("embed", "--in", source, "--out", out, "--message", "x", "--allow-large-image", "--json")
            check(code_of(r) == "output_encoding_failed" and b"PNG files are written up to 1,000,000" in r.stdout
                  and not (work / out).exists(), f"{source} cannot be written as {out}", show(r))
        r = run("embed", "--in", source, "--out", "p.bmp", "--message", "x", "--json")
        check(code_of(r) == "invalid_image", f"{source} to BMP goes on to the decoder", show(r))
        for out in ("p.jpg", "p.webp", "p.png"):
            r = run("embed", "--in", source, "--out", out, "--message", "x")
            check(b"Use a .bmp output" in r.stderr, f"{source} to {out} suggests BMP", show(r))
    r = run("embed", "--in", "strip.png", "--out", "p.jpg", "--message", "x")
    check(b"Use a .png output" in r.stderr, "a picture PNG can hold is pointed to PNG", show(r))
    for label, arguments in (("PNG output", ["embed", "--in", "over.bmp", "--out", "p.png", "--message", "x"]),
                             ("PNG input", ["embed", "--in", "wide-over.png", "--out", "p.bmp", "--message", "x"]),
                             ("PNG input, Mosaic plan", ["info", "--in", "wide-over.png", "--protocol", "mosaic",
                                                         "--message", "x"])):
        report = work / "count"
        report.unlink(missing_ok=True)
        r = run(*arguments, "--json", count=report)
        needs.allocator(report.read_text().strip() == "0", f"the PNG limit comes before any large allocation: {label}",
                        show(r) + report.read_text(), otherwise=r.returncode == 1)
    (work / "over.rsx").write_text('embed {\n  in: "over.bmp"\n  out: "w1.png"\n  message: "x"\n}\n'
                                   'info {\n  in: "small.png"\n}\n')
    r = run("run", "over.rsx")
    check(r.returncode != 0 and b"written up to 1,000,000" in r.stderr and not (work / "w1.png").exists(),
          "a workflow step is refused the same way", show(r))

    # ---- pressure that turns critical while the question waits ----
    # The picture is a header only, so a command that goes on to decode it says it cannot be read.
    write_header(work / "asked.png", 9000, 6000)
    status, seen, _ = terminal("extract", "--in", "asked.png", answer=b"y\n", pressure="1,4")
    check(status == 1 and "Continue? [y/N]" in seen and "critical memory pressure" in seen
          and "not a readable image" not in seen, "the system is read again after the answer, before decoding", seen)
    status, seen, _ = terminal("extract", "--in", "asked.png", answer=b"y\n", pressure="1,1")
    check("Continue? [y/N]" in seen and "not a readable image" in seen, "and otherwise the command goes on", seen)

    # ---- the flags themselves ----
    for command in ("info", "embed", "extract", "verify", "run"):
        r = run("help", command)
        check(r.returncode == 0 and all(f.encode() in r.stdout for f in
                                        ("--allow-large-image", "--no-resource-notices", "--non-interactive")),
              f"help {command} lists the flags", show(r))
    for command in (["version"], ["doctor"], ["config", "show"]):
        r = run(*command, "--allow-large-image")
        check(r.returncode == 2, f"{command[0]} takes no resource flags", show(r))
    r = run("run", "one.rsx", "--allow-large")
    check(r.returncode == 2 and b"--allow-large-image" in r.stderr, "a near miss is suggested", show(r))
    (work / "bad.rsx").write_text('info {\n  in: "small.png"\n  allow_large_image: true\n}\n')
    r = run("run", "bad.rsx")
    check(r.returncode != 0, "a step cannot give itself permission", show(r))
    r = run("config", "show", "--json", memory=16 * GIB)
    config = json.loads(r.stdout)
    check(config["classic_preferred_pixels"] == 50_000_000 and config["mosaic_preferred_pixels"] == 25_000_000
          and config["preferred_memory_percent"] == 25, "config show, JSON", show(r))
    r = run("config", "show", memory=16 * GIB)
    check(b"50 MP" in r.stdout and b"25 MP" in r.stdout and b"4.0 GiB" in r.stdout, "config show", show(r))


if __name__ == "__main__":
    sys.exit(main())
