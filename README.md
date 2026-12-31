# Cyphra CLI

Cyphra CLI (`rse`) is a terminal tool for embedding and recovering **invisible watermarks** in images. It is powered by the proprietary Roadscript Engine, processes images locally and works fully offline. It is built for developers and command-line workflows: single commands, JSON output, and a small workflow DSL for scripted and batch jobs.

This repository, `cyphra-cli`, is the public command-line interface, workflow DSL and terminal UI prototype for the Roadscript platform. Roadscript is a C++ platform for content authentication and verifiable digital media. It combines invisible watermarking, workflow automation, and developer tooling into a modular architecture for building authenticity-aware applications.

## Availability and permitted use

Cyphra CLI is available free of charge for personal and non-commercial use.

Commercial use, including business operations, paid client work and commercial automated processing, requires prior written permission from Roadscript.

The Roadscript Engine is proprietary software. Its source code and internal implementation are not included in this repository.

Permission to download and use Cyphra CLI does not grant permission to redistribute, sublicense or incorporate the proprietary Roadscript Engine into another software product.

For commercial usage or integration enquiries, contact Roadscript at [contact@roadscript.studio](mailto:contact@roadscript.studio).

All rights not expressly granted are reserved.

This is Roadscript's initial usage policy ([`USAGE_POLICY.md`](USAGE_POLICY.md)), not a professionally reviewed software licence, and it is communicated through documentation only: the software contains no licence keys, activation, accounts or usage checks. Cyphra CLI and the Roadscript Engine are not open-source software. Open-source components that are part of the compiled download remain under their own licences ([`THIRD_PARTY_NOTICES.txt`](THIRD_PARTY_NOTICES.txt)).

## Download

**The first public binary release is in preparation. No downloadable executable has been published yet.** When it is, it will appear on this repository's **Releases** page with its checksum and known limitations.

| Platform | Architecture | Deployment target | Status |
|---|---|---|---|
| macOS | Apple Silicon (`arm64`) | macOS 13 | In preparation (initial platform) |
| macOS | Intel (`x86_64`) | | Not available |
| Linux | any | | Not available |
| Windows | any | | Not available |

The deployment target is the oldest macOS version the build is configured for, not a list of tested systems: so far the program has been run on macOS 27 only.

The planned download is a single self-contained executable with no dependencies to install. You will **not** need the Roadscript Engine, its source code or any development library to run it. The [quick start](docs/quickstart.md) describes installation, checksum verification and first commands.

## What it does

```bash
rse embed   --in photo.jpg --out marked.png --message "hello"     # write an invisible watermark
rse extract --in marked.png                                       # read it back
rse verify  --in marked.png                                       # read it back and report PASS/FAIL
rse info    --in photo.jpg                                        # capacity for this image
rse run workflow.rsx                                              # run a scripted workflow
```

Add `--key-file`/`--key-env` for keyed watermarks and `--json` for machine-readable output. Existing files are replaced only with `--overwrite`. `rse help <command>` lists a command's options. Images are processed at full resolution.

### Stability

Status of the current source, as planned for the first release (v0.1.0).

| Area | Status |
|---|---|
| `embed`, `extract`, `verify`, `info` with the default (Classic) protocol; keys via `--key`, `--key-file`, `--key-env`; `--layout`; `--step`, `--step-search`; `--overwrite`; `--json`; `--allow-large-image`, `--no-resource-notices`, `--non-interactive`; `version`, `doctor`, `config show` | **Stable** for v0.1 |
| Workflow DSL (`rse run`): `let`, explicit and `glob(...)` loops, `if exists(...)`, `--dry-run` | **Stable** for v0.1, within the documented v0.1 limits ([DSL reference](docs/dsl.md)) |
| `--protocol mosaic`, `--debug-json`, `--debug-svg` | **Experimental**: may change or be removed; intended only for large images |
| Terminal UI (`apps/tui`) | **Experimental prototype**, source only. It needs Node.js and a locally built `rse`, and is **not** part of the download |
| Other platforms, a graphical application, installers, package-manager distribution | **Not available** |

"Stable" means the behaviour is tested and documented, not that the watermark survives any particular image edit. **Cyphra CLI makes no claim about robustness** against re-compression, resizing, cropping, screenshots or deliberate removal, and a watermark is not a copy-protection or security mechanism. Recovering a message does not show who made an image or whether it was altered. Write watermarked images as lossless PNG.

### Supported images

Input: PNG, JPEG, WebP and BMP (8-bit). Output: PNG (recommended), BMP and WebP, which are lossless, and JPEG, which is lossy and can damage the watermark. Other formats are not supported. Metadata is not copied to the output. Transparency is kept by PNG, BMP and WebP output; `embed` warns when `.jpg` output would drop it. Details and limits are in the [quick start](docs/quickstart.md).

### Privacy

Images, messages and keys never leave your computer. The program makes no network connections and sends no telemetry.

## Reporting defects

Open an issue in this repository, or write to [contact@roadscript.studio](mailto:contact@roadscript.studio). Include `rse version`, `rse doctor`, your macOS version and the exact command. Do not attach images, keys or messages that you consider private.

## Documentation

- [`docs/quickstart.md`](docs/quickstart.md): install, first commands, formats, limits, privacy
- [`docs/cli.md`](docs/cli.md): command-line usage and command surface
- [`docs/dsl.md`](docs/dsl.md): workflow DSL concepts and examples
- [`docs/getting-started.md`](docs/getting-started.md): building from source (requires the Engine)
- [`docs/corpus_eval.md`](docs/corpus_eval.md): corpus evaluation tooling notes

## Building from source

This repository contains the public application layer: the `rse` command-line frontend, the workflow DSL, the terminal UI prototype, examples, tests and tooling. It does **not** contain the Roadscript Engine, which is proprietary and maintained separately. **A complete, working `rse` therefore cannot be built from this repository alone.** Official compiled downloads will be built by Roadscript against a specific, recorded Engine revision.

Roadscript Engine source and development libraries are not distributed. If you have been given an installed `RoadscriptEngine` CMake package under separate written permission, the frontend builds as a consumer of it:

```cmake
find_package(RoadscriptEngine CONFIG REQUIRED)
target_link_libraries(rse PRIVATE Roadscript::rsengine)
```

```bash
cmake -S . -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DRoadscriptEngine_DIR=/path/to/RoadscriptEngine/cmake
cmake --build build
```

The binary is written to `build/rse`. Direct integration or redistribution of the Roadscript Engine requires separate permission from Roadscript (see above).

`packaging/macos/assemble-release.sh` assembles the download archive from an already-built `rse`; it does not build anything. Compiled executables are never committed to this repository.

## Repository layout

```text
.
├── apps/
│   ├── cli/          # C++ command-line application (rse)
│   └── tui/          # Terminal UI prototype (Node.js, experimental)
├── docs/             # Quick start, CLI, DSL and tooling documentation
├── examples/         # Example workflow scripts (source tree)
├── packaging/macos/  # Download-archive assembly and distribution examples
├── tests/            # Regression tests and fixtures; tests/README.md says which build without the Engine
├── tools/            # Evaluation and reporting helpers
├── USAGE_POLICY.md
├── THIRD_PARTY_NOTICES.txt
├── CMakeLists.txt
└── README.md
```

## Design Goals

Cyphra CLI is designed around several engineering principles:

- modular application architecture
- package-oriented dependency boundaries
- reproducible command-line workflows
- clear separation between public tooling and private implementation
- developer-first ergonomics

## Related repositories

| Repository | Visibility | Purpose |
|---|---:|---|
| [`cyphra-cli`](https://github.com/Roadscript-Studio/cyphra-cli) | Public | This repository: the CLI frontend, workflow DSL, terminal UI prototype, examples, tests and tooling |
| [`roadscript-docs`](https://github.com/Roadscript-Studio/roadscript-docs) | Public | Public overview, architecture notes, repository boundaries and development milestones |
| [`roadscript-site`](https://github.com/Roadscript-Studio/roadscript-site) | Public | Public website and sample-driven demo surface |
| `roadscript-engine` | Private | The proprietary Roadscript Engine |

For the full project map and architecture context, start with [`roadscript-docs`](https://github.com/Roadscript-Studio/roadscript-docs).
