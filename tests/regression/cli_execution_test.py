#!/usr/bin/env python3
"""cli_execution_test.py <repo> <rse>: what is said while a command runs, how it stops, and what happens when the
system's memory pressure changes under it, on the built executable.

Pressure readings are made up in sequence (support/system_inject.c) and slowness is made by holding up the write to disk
(support/slow_sync.c), so nothing depends on the machine being busy or short of memory."""
import importlib.util
import json
import os
import pty
import select
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path

checks = 0
failures = 0


def check(ok, what, context=""):
    global checks, failures
    checks += 1
    if not ok:
        failures += 1
        print(f"[FAIL] {what}\n{context}", file=sys.stderr)


def load(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def main():
    if sys.platform != "darwin":
        print("skipped: the figures and delays are made with a macOS facility")
        return 0
    root, binary = Path(sys.argv[1]).resolve(), str(Path(sys.argv[2]).resolve())
    pictures = load(root / "tests/regression/cli_resource_test.py", "pictures")
    work = Path(tempfile.mkdtemp(prefix="rse-execution-"))
    try:
        libraries = {}
        for name in ("system_inject", "slow_sync"):
            libraries[name] = str(work / f"{name}.dylib")
            subprocess.run(["cc", "-dynamiclib", "-O1", "-o", libraries[name],
                            str(root / f"tests/regression/support/{name}.c")], check=True)
        pictures.write_png(work / "small.png", 640, 480)
        pictures.write_large_png(work / "large.png", 4000, 2500)
        run_tests(work, binary, libraries)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    print(f"cli execution: {checks - failures}/{checks} checks passed")
    return 1 if failures else 0


def run_tests(work, binary, libraries):
    base = {k: v for k, v in os.environ.items() if k not in ("CI", "NO_COLOR") and not k.startswith("RSE_")}

    def environment(pressure="1", slow=None, ci=None):
        inserted = [libraries["system_inject"]] + ([libraries["slow_sync"]] if slow else [])
        env = dict(base, DYLD_INSERT_LIBRARIES=":".join(inserted), RSE_TEST_MEMSIZE=str(64 << 30),
                   RSE_TEST_PRESSURE=str(pressure))
        if slow:
            env["RSE_SLOW_SYNC"] = str(slow)
        if ci is not None:
            env["CI"] = ci
        return env

    def run(*arguments, **figures):
        return subprocess.run([binary, *arguments], cwd=work, stdin=subprocess.DEVNULL, capture_output=True,
                              timeout=300, env=environment(**figures))

    def watched(*arguments, interrupt_at=None, **figures):
        """Standard error on a terminal, standard output kept apart. With `interrupt_at`, an interrupt is sent once
        that has been seen on the terminal."""
        master, slave = pty.openpty()
        process = subprocess.Popen([binary, *arguments], cwd=work, stdin=subprocess.DEVNULL, stderr=slave,
                                   stdout=subprocess.PIPE, env=environment(**figures))
        os.close(slave)
        seen, sent, end = b"", False, time.time() + 120
        while time.time() < end:
            if not select.select([master], [], [], 0.05)[0]:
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
            if interrupt_at and not sent and interrupt_at.encode() in seen:
                process.send_signal(signal.SIGINT)
                sent = True
        out = process.stdout.read()
        status = process.wait(timeout=60)
        os.close(master)
        return status, seen.decode(errors="replace").replace("\r\n", "\n"), out.decode(errors="replace")

    def leftovers():
        return [p.name for p in work.iterdir() if ".rse-tmp-" in p.name]

    def show(r):
        return r.stdout.decode(errors="replace") + r.stderr.decode(errors="replace")

    out = work / "out.png"
    previous = b"what was there before"
    embed = ("embed", "--in", "small.png", "--out", "out.png", "--message", "m", "--overwrite")

    # ---- pressure that turns critical while the command runs ----
    # One reading at admission, one after decoding, one before encoding, one before verification.
    for readings, where in (("1,4", "after decoding"), ("1,1,4", "before encoding"),
                            ("1,1,1,4", "before verification")):
        for extra in ((), ("--allow-large-image",)):
            out.write_bytes(previous)
            r = run(*embed, "--json", *extra, pressure=readings)
            report = json.loads(r.stdout)
            check(r.returncode == 1 and report["error_code"] == "resource_refused" and "critical" in report["error"],
                  f"critical pressure {where} stops the command {extra}", show(r))
            check(out.read_bytes() == previous and not leftovers(), f"nothing is published when stopped {where}")
    r = run(*embed, "--json", pressure="1,1,4")
    check("stopped before the output was saved" in json.loads(r.stdout)["error"], "a later stop says what it did", show(r))
    out.write_bytes(previous)
    r = run(*embed, "--json", pressure="1,1,1,1,4")
    check(r.returncode == 0 and json.loads(r.stdout)["status"] == "OK" and out.read_bytes() != previous,
          "nothing is read after publication", show(r))
    r = run("extract", "--in", "out.png", "--json", pressure="1,1,4")
    check(r.returncode == 0 and json.loads(r.stdout)["status"] == "PASS", "a recovery that finished is reported", show(r))
    r = run("extract", "--in", "out.png", "--json", pressure="1,4")
    check(r.returncode == 1 and json.loads(r.stdout)["error_code"] == "resource_refused",
          "recovery does not start after pressure turned critical", show(r))

    # In a workflow each step reads for itself, and what is already published stays.
    (work / "two.rsx").write_text("".join(
        f'embed {{\n  in: "small.png"\n  out: "{name}.png"\n  msg_block: "m"\n}}\n' for name in ("one", "two")))
    r = run("run", "two.rsx", pressure="1,1,1,1,1,4")
    check(r.returncode == 1 and b"critical memory pressure" in r.stderr and (work / "one.png").exists()
          and not (work / "two.png").exists(), "a workflow step stops and earlier output is kept", show(r))
    (work / "one.png").unlink()

    # ---- progress ----
    status, seen, stdout = watched(*embed, slow=13)
    check(status == 0 and "Writing output...\n" in seen, "a slow stage of a small picture is named", seen)
    check("Writing output... still working (1" in seen, "a long stage says it is still working", seen)
    check(seen.count("Writing output... still working") == 1, "about every ten seconds, no more", seen)
    check("\x1b" not in seen and "%" not in seen and "\r" not in seen, "plain lines, no percentages", repr(seen))
    check("Writing output" not in stdout and "Verification" in stdout, "progress is not on standard output", stdout)
    status, seen, _ = watched(*embed)
    check(status == 0 and seen == "", "nothing for an operation that finishes at once", seen)
    status, seen, _ = watched("embed", "--in", "large.png", "--out", "out.png", "--message", "m", "--overwrite")
    named = [line for line in seen.splitlines() if line.endswith("...")]
    check(status == 0 and named[-4:] == ["Embedding watermark...", "Encoding output...", "Verifying watermark...",
                                         "Writing output..."], "a large picture's stages are named as before", seen)
    status, seen, stdout = watched(*embed, "--json", slow=2)
    check(status == 0 and seen == "" and json.loads(stdout)["status"] == "OK", "none with --json", seen)
    status, seen, _ = watched(*embed, slow=2, ci="true")
    check(status == 0 and seen == "", "none in CI", seen)
    r = run(*embed, slow=2)
    check(r.returncode == 0 and r.stderr == b"", "none when standard error is redirected", show(r))

    status, seen, stdout = watched("run", "two.rsx", "--overwrite", slow=2)
    check(status == 0 and "Step 1 of 2: Writing output...\n" in seen and "Step 2 of 2: Writing output...\n" in seen,
          "a workflow says which step of how many", seen)
    check("Writing output..." not in stdout, "workflow progress is not on standard output", stdout)
    (work / "loop.rsx").write_text(
        'for file in glob("small.png") {\n  embed {\n    in: file\n    out: "looped.png"\n    msg_block: "m"\n  }\n}\n')
    status, seen, stdout = watched("run", "loop.rsx", "--overwrite", slow=2)
    check(status == 0 and "Step 1: Writing output...\n" in seen and " of " not in seen,
          "no total is given under a loop", seen + stdout)

    # ---- interruption ----
    for extra in ((), ("--json",)):
        out.write_bytes(previous)
        if extra:
            # Nothing is said with --json, so the interrupt is timed: the write is held long enough to be sure of it.
            process = subprocess.Popen([binary, *embed, *extra], cwd=work, stdout=subprocess.PIPE,
                                       stderr=subprocess.PIPE, env=environment(slow=20))
            deadline = time.time() + 15
            while not leftovers() and time.time() < deadline:
                time.sleep(0.05)
            time.sleep(1.0)
            process.send_signal(signal.SIGINT)
            stdout, stderr = process.communicate(timeout=30)
            status, seen = process.returncode, stderr.decode()
            check(json.loads(stdout)["error_code"] == "interrupted", "interrupted JSON is valid", stdout)
        else:
            status, seen, _ = watched(*embed, slow=20, interrupt_at="Writing output...")
        check(status == -signal.SIGINT and "No output was written; existing files were not changed." in seen,
              f"an interrupt while writing stops at once {extra}", f"{status} {seen}")
        check(out.read_bytes() == previous and not leftovers(), f"the destination and folder are as before {extra}")
        after = seen.split("Interrupted")[-1]
        check("still working" not in after, "no progress after an interrupt", seen)

    for name in ("one", "two"):
        (work / f"{name}.png").unlink()
    status, seen, stdout = watched("run", "two.rsx", slow=4, interrupt_at="Step 2 of 2: Writing output...")
    check(status == -signal.SIGINT and "what earlier steps saved is kept" in seen
          and "No output was written" not in seen, "an interrupted workflow says earlier output is kept", seen)
    check((work / "one.png").exists() and not (work / "two.png").exists() and not leftovers(),
          "and it is")


if __name__ == "__main__":
    sys.exit(main())
