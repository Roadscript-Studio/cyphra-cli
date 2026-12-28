# Getting Started (building from source)

> **Looking for a compiled download?** The first public binary release is in preparation; see the [quick start](quickstart.md). This page is only for building from source.
> Building from source needs an installed `RoadscriptEngine` package. The Roadscript Engine is proprietary and is not distributed
> with this repository; direct integration requires permission from Roadscript (see [`USAGE_POLICY.md`](../USAGE_POLICY.md)).

Cyphra CLI is the standalone application repository for:

- the `rse` command-line interface
- the workflow DSL runtime
- corpus evaluation and probe tooling
- the experimental TUI frontend

It depends on an installed `RoadscriptEngine` package.

## Prerequisite

If you have been given access to the Roadscript Engine under separate written permission, install it
first and note the resulting CMake package directory.

Example:

```bash
cmake -S /path/to/roadscript-engine -B /path/to/roadscript-engine/build \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX=/path/to/roadscript-engine/install
cmake --build /path/to/roadscript-engine/build
cmake --install /path/to/roadscript-engine/build
```

## Configure and Build

```bash
cmake -S . -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DRoadscriptEngine_DIR=/path/to/roadscript-engine/install/lib/cmake/RoadscriptEngine
cmake --build build
```

The local CLI binary will be:

```bash
./build/rse
```

## First CLI Run

Classic is the stable default protocol family and the best starting point for a
first run.

```bash
./build/rse embed \
  --protocol classic \
  --in tests/fixtures/input/sample.jpg \
  --out ./rse_classic.png \
  --message "hello roadscript"

./build/rse verify \
  --protocol classic \
  --in ./rse_classic.png
```

## Next Steps

- See [CLI](cli.md) for the command surface.
- See [DSL Reference](dsl.md) for scripted workflows.
- See [Corpus Evaluation](corpus_eval.md) for dataset-scale tooling.
