# Cyphra CLI quick start

Cyphra CLI (`rse`) embeds and recovers invisible watermarks in images from the terminal. It runs entirely on your computer and works offline.

> **Availability and permitted use.** Cyphra CLI is free of charge for personal and non-commercial use. Commercial use requires prior written permission from Roadscript. The full policy is in [`USAGE_POLICY.md`](../USAGE_POLICY.md) (in the download: `USAGE_POLICY.md`). This is an initial usage policy, communicated through documentation; the software does not enforce it.

> **Release status.** The first public binary release is in preparation; no download has been published yet. The installation steps below describe that download.

## Requirements

| | |
|---|---|
| Operating system | macOS on Apple Silicon (`arm64`). The deployment target is macOS 13, the oldest version the build is configured for. It has been run on macOS 27 only, so earlier versions are not independently validated. |
| Other software | None. The executable is self-contained apart from libraries that ship with macOS. |
| Network | Not used. |

Other platforms (macOS on Intel, Linux, Windows) are not available yet.

## Install

1. Once a release is published, download `cyphra-cli-<version>-macos-arm64.tar.gz` and its `.sha256` file from the project's GitHub Releases page.
2. Check the download, then unpack it:

```text
shasum -a 256 -c cyphra-cli-<version>-macos-arm64.tar.gz.sha256
tar -xzf cyphra-cli-<version>-macos-arm64.tar.gz
cd cyphra-cli-<version>-macos-arm64
```

3. Either run it from the unpacked folder (`./bin/rse`), or put it on your `PATH`:

```text
mkdir -p ~/.local/bin && cp bin/rse ~/.local/bin/rse
```

(Make sure `~/.local/bin` is on your `PATH`.)

**Uninstall:** delete the unpacked folder and, if you copied it, `~/.local/bin/rse`. Cyphra CLI writes no configuration, cache or other files of its own.

**macOS security prompts.** The release notes will say how the build is signed. Do not disable macOS security features to run the program.

## First steps

The commands below are run from the unpacked folder.

```bash
export PATH="$PWD/bin:$PATH"
rse version
rse --help
rse help embed
```

### Embed and recover a message

```bash
rse embed --in examples/sample.jpg --out watermarked.png --message "hello roadscript"
rse extract --in watermarked.png
rse verify --in watermarked.png
```

`embed` writes a **new** image and prints the message size, SNR and timing. It refuses to replace a file that already exists unless you add `--overwrite`. `extract` prints the recovered message. `verify` checks whether a watermark can be recovered and reports `PASS` or `FAIL` without showing the message; a pass says nothing about who made the image or whether it was altered. Add `--json` for machine-readable output, for example `rse extract --in watermarked.png --json`.

### Check capacity before embedding

```bash
rse info --in examples/sample.jpg
rse info --in examples/sample.jpg --message "will this fit?"
```

The capacity shown is the longest message the image can hold, in bytes of UTF-8. The watermark adds 7 bytes of its own, which the figure already allows for. A 1600 × 1200 image holds 930 bytes. With `--message`, `info` also shows how much of the encoded capacity, overhead included, the message would use. For an image that `embed` does not accept, such as a 16-bit one, `info` says that it is not suitable and shows no capacity.

### Use a key

A key makes the watermark depend on a secret you choose. Recovery needs the same key.

```bash
printf '%s' 'a long secret phrase' > key.txt
rse embed --in examples/sample.jpg --out keyed.png --message "for the key holder" --key-file key.txt
rse extract --in keyed.png --key-file key.txt
```

Without the key (or with a wrong key), recovery fails and the exit status is 1:

```bash
# expected exit status: 1
rse extract --in keyed.png --json
```

Pass keys with `--key-file` or `--key-env <VARIABLE>` rather than `--key <value>`: a value on the command line is visible to other users of the same computer in the process list and may be saved in your shell history.

### Run a workflow

A workflow file (`.rsx`) describes several steps. Preview it first, then run it:

```bash
rse run examples/classic_roundtrip.rsx --dry-run
rse run examples/classic_roundtrip.rsx
rse run examples/batch_info.rsx
```

`--dry-run` lists the steps without running them, and checks that each planned `embed` step names a supported output format; it exits with status 1 if one does not. It reads no pictures, so it does not tell whether a picture can be encoded or its message recovered. Conditions and `glob(...)` are judged against the files that exist at that moment, and the summary says when `embed` steps were therefore not checked. Size limits are applied to each source just before it is decoded, when the workflow runs; a dry run does not check them.

Running a workflow again refuses to replace the files it wrote before. Authorise that with `rse run <file> --overwrite`, or with `overwrite: true` on a step.

See the DSL reference (`docs/dsl.md` in the source repository) for the syntax. A workflow stops at the first failing step.

## Supported image formats

| | |
|---|---|
| Input | PNG, JPEG, WebP, BMP (8-bit; colour, grey-scale, or with an alpha channel) |
| Output | **Use `.png`.** The watermark is stored in the pixel data, so a lossless format is safest; `.bmp` and `.webp` output is lossless too. `.jpg` is lossy and can damage the watermark, as can recompressing or editing a watermarked file later. The names `.apng`, `.jpeg`, `.jpe` and `.dib` work as well, in any case. Any other name is refused. |
| Not supported | TIFF, GIF, HEIC/HEIF, AVIF, JPEG 2000, RAW, PDF and others. The program reports `failed to load input image`. |

Things to know about images:

* An alpha channel is kept, not added. A PNG, BMP or WebP made from an input without one has three colour channels (a grey-scale input is written in colour). An input has an alpha channel when it stores one, or when it marks a colour or grey value as transparent. PNG and BMP then keep it, opaque or not; `.webp` keeps it only when some pixel is not fully opaque.
* A grey-scale PNG that marks one grey value as transparent keeps that transparency. The output stores it as an alpha channel.
* A BMP with the old 12-byte OS/2 header keeps its colours. Earlier source versions read every such file as grey-scale.
* A 32-bit BMP that describes its colours with masks is read by those masks. With a 40- or 52-byte header, red, green and blue must each take one whole byte, in any order; other such layouts are refused as unreadable, and the remaining byte is not transparency. Earlier source versions ignored these masks, which could exchange colours, and read the remaining byte as alpha, which could make a picture fully transparent.
* If the input has transparent or partly transparent pixels and the output format cannot keep them (`.jpg`), `embed` still succeeds, and warns on standard error, also with `--json`. The output is opaque.
* `.webp` output keeps the colour under fully transparent pixels, which the watermark needs, so a picture with a large transparent area gives a larger file than tools that discard that colour.
* A format's own limits still apply: a side longer than 16383 pixels does not fit in `.webp`, or longer than 65500 in `.jpg`. `embed` then fails with `output_encoding_failed` and writes nothing; use `.png`.
* Metadata (EXIF, colour profile, other chunks) is **not** copied to the output.
* EXIF orientation is applied when an image is read, so the output is upright and carries no orientation tag. Reported width and height are those of the upright picture.
* `embed` checks every result: it writes a temporary file next to `--out`, recovers the message from that file, and only then puts it in place. If the check fails, nothing is written and any existing file is left as it was.
* No file is replaced unless you say so with `--overwrite`. Even then, the input image and the key file are never replaced, and `--debug-json` and `--debug-svg` never replace an image.
* A JPEG that ends before its end-of-image marker (a partial download, say) is refused by `embed`; `extract` and `info` read it and warn. Damage inside a file that is otherwise complete cannot be detected, and a successful check of the watermark says nothing about the rest of the picture.
* Capacity grows with the image size. Very small images may be too small to hold a message.
* `--max-pixels`, `--max-width` and `--max-height` are checked against the size given in the file's header, before the picture is decoded, so an image over a limit is refused without the memory it would take to open it. The decoded picture is checked again. With a limit set, a file whose header gives no usable size is not decoded.
* `embed`, `extract` and `verify` also refuse 16-bit images from the header, without opening the picture. `info` does open it, to make sure that it can be read.
* A header says nothing about the rest of a file. A picture that passes these checks can still fail to decode, to be written, or to yield a message; one that is damaged and also over a limit is reported as over the limit. A file that changes while it is being read is refused.

## Large images

Processing uses the full resolution; nothing is downsampled. The figures below were measured with a pre-release build on one Apple M1 Pro Mac with 16 GB of memory, using synthetic photographs saved as PNG without transparency, PNG output and the default settings. Memory is the peak memory footprint of the `rse` process. Treat them as representative, not guaranteed: times rise when the computer is busy, and both depend on the picture. No other hardware or operating system has been measured.

The default (Classic) protocol (embed includes verifying the new file):

| Image | Embed time | Embed peak memory | Extract or verify time | Extract or verify peak memory |
|---|---|---|---|---|
| 12 MP (4000 × 3000) | about 0.8 s | about 0.3 GB | about 0.2 s | about 0.12 GB |
| 24 MP (6000 × 4000) | about 1.5 s | about 0.55 GB | about 0.4 s | about 0.2 GB |
| 48 MP (8000 × 6000) | about 3 s | about 1.1 GB | about 0.8 s | about 0.4 GB |

Recovery that finds nothing (no watermark, or the wrong key) takes longer and needs more memory: at 48 MP about 1.4 s and 0.6 GB, or about 2.5 s and 0.9 GB with `--step-search`.

Writing `.webp` costs more than writing PNG: in one check at 24 MP, `embed` needed about 0.7 to 0.9 GB and several times as long.

The experimental Mosaic protocol needs considerably more:

| Image | Embed time | Embed peak memory | Extract or verify time | Extract or verify peak memory |
|---|---|---|---|---|
| 12 MP (4000 × 3000) | about 0.9 s | about 0.85 GB | about 0.3 s | about 0.5 GB |
| 24 MP (6000 × 4000) | about 2 s | about 1.7 GB | about 0.5 s | about 1.0 GB |

The sizes listed are the sizes measured, not limits. Memory use is roughly proportional to the pixel count, and a workflow over images of different sizes can peak somewhat higher than its largest step (about a third higher in one test). If your computer has too little memory the operation fails; use `--max-pixels`, `--max-width` and `--max-height` to set limits you are comfortable with. A picture over a limit is refused before it is decoded.

## Behaviour you can rely on

* **Exit status:** `0` success; `1` the command was understood but did not succeed (unreadable input, message too long, output already exists, no watermark recovered, failed workflow step); `2` the command line or key was wrong and nothing was processed (unknown flag, missing, empty or invalid value, empty key or unset key variable). Ctrl-C ends the program by signal.
* **Output streams:** results go to standard output; errors, warnings and progress go to standard error. With `--json`, success and failure are each one JSON object on standard output. A failure has `"status": "FAIL"`, an `error` and an `error_code`: `invalid_arguments`, `invalid_key`, `input_not_found`, `invalid_image`, `incomplete_image`, `image_too_large`, `limit_exceeded`, `insufficient_capacity`, `recovery_failed`, `verification_failed`, `output_exists`, `path_conflict`, `unsupported_output_format`, `output_encoding_failed`, `output_write_failed`, `out_of_memory`, `interrupted` or `processing_error`. `rse run` has no JSON mode.
* **Progress:** for large images on a terminal, the stage being worked on is named. Nothing is added when output is redirected, with `--json`, or in workflows.
* **Recovered text** is shown in its own section, every line marked with `|`, with control and text-direction characters written as `\u{XXXX}`. `--json` carries the exact message.
* **Keys:** an empty key, key-file path or variable name is refused rather than treated as no key. Keys are used exactly as given (a key file's trailing line breaks are ignored) and are never printed.
* **Error messages** name the problem and often suggest a corrected command line.
* **Step size:** `embed` uses step 30 by default. Recovery must use the same step (`--step`), or `--step-search` to try neighbouring values.
* **Colour:** `--color auto|always|never`. In `auto`, `NO_COLOR` and `TERM=dumb` turn colour off.

## Privacy

Images, messages and keys are processed in memory on your computer. Cyphra CLI makes no network connections, needs no account, and sends no data or usage information anywhere. It writes only the files you name with `--out`, `--debug-json` and `--debug-svg`, and workflow outputs.

## Limits and what Cyphra CLI does not claim

* Cyphra CLI embeds and recovers invisible watermarks. **No claim is made about robustness** against editing, re-compression, resizing, cropping, screenshots or deliberate removal, and the watermark is not a security or copy-protection mechanism.
* A key is a recovery secret, not a guarantee of confidentiality. Keep keys private and keep a copy: a lost key cannot be recovered.
* `--protocol mosaic`, `--debug-json` and `--debug-svg` are **experimental**. The terminal UI prototype is source-only and is not part of the download.

## Reporting a defect

Open an issue in the Cyphra CLI GitHub repository, or write to [contact@roadscript.studio](mailto:contact@roadscript.studio). Include the output of `rse version` and `rse doctor`, your macOS version and the exact command, and **do not attach images, keys or messages you consider private**.

## Commercial use and integration

Commercial use, including business operations, paid client work and commercial automated processing, requires prior written permission from Roadscript; so does any integration of the Roadscript Engine into other software. Contact [contact@roadscript.studio](mailto:contact@roadscript.studio).
