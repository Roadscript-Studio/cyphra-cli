# Tests

`rse` is built on the Roadscript Engine, which is not part of this repository, so this repository alone cannot build
the executable or most of its tests.

## Built from this repository alone

Policy, estimate and header inspection use neither the Engine nor OpenCV:

```bash
cmake -S tests/public -B build/public
cmake --build build/public
ctest --test-dir build/public --output-on-failure
```

## Run against an existing `rse` executable

These drive the executable from outside. They need Python 3, a C compiler and macOS:

```bash
python3 tests/regression/cli_interface_test.py . /path/to/rse
python3 tests/regression/cli_resource_test.py . /path/to/rse
python3 tests/regression/cli_execution_test.py . /path/to/rse
python3 tests/regression/cli_fault_injection_test.py . /path/to/rse
```

## Need the Engine

The other programs under `tests/regression` link against the Engine (and OpenCV), and `cli_encoder_failure_test.py`
needs a build of `rse` with one source file replaced. They are run before a release, not from this repository.

For that build, compile every file of `apps/cli` except `cli_image_encode.cpp`, together with
`tests/regression/support/failing_encoder.cpp`, with the repository root on the include path and the same libraries as
`rse`. The test controls the replaced encoder through environment variables that only this test build reads.
