# CLI

`rse` is the standalone command-line interface for Cyphra CLI.

The first public binary release is in preparation; the [quick start](quickstart.md) describes that download. The source repository builds `rse`
against an installed `RoadscriptEngine` package that is supplied separately (see [Getting Started](getting-started.md)).
Commands marked experimental below (`--protocol mosaic`, `--debug-json`, `--debug-svg`) may change.

Core commands:

- `version`
- `doctor`
- `config show`
- `info`
- `embed`
- `extract`
- `verify`
- `run`
- `help`

`rse help <command>` (or `rse <command> --help`) lists a command's options.

## Files, keys and exit status

- Nothing is replaced without `--overwrite`, and an input or key file is never replaced.
- `--message` sets the text to embed; `--msg-block` is accepted as an earlier spelling of it.
- An empty key, key-file path or variable name is an error. Leave the key out for a watermark without one.
- `verify` reports whether a watermark can be recovered and does not print the message; `extract` prints it, and `--json` includes it for both.
- Exit status: `0` success, `1` the command did not succeed, `2` the command line or key was wrong.
- With the Classic protocol, `--layout keyed-shuffle` needs a key for `embed`, `extract` and `verify`; without one they exit `2` with
  `invalid_arguments` before reading the image, and a workflow step (also in a dry run) fails. Earlier source versions
  exited `1` after reading it. `info` needs no key to say what that layout would hold.
- Mosaic capacity reported by `info` is an upper bound; `info --message` answers whether a particular message fits.

## Layouts

`embed` places the watermark in the `center-ring` layout, or with `--layout keyed-shuffle` in an order that depends on
the key.

For `extract` and `verify`, `auto` (the default) and `center-ring` search alike: the center-ring layout first and, when a
key is given, the shuffled layout after it. `keyed-shuffle` searches only the shuffled layout. With `--json`, `layout` is
what was asked for and `layout_used` is where the message was found.

## Common Usage

Classic embed and verify:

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

Protocol planning with `info`:

```bash
./build/rse info \
  --protocol mosaic \
  --in tests/fixtures/input/sample.jpg
```

## JSON Mode

Most operational commands support `--json` for machine-readable output.

A failed command prints one JSON object with `"status": "FAIL"`, an `error` message and an `error_code`. A message
that is too long for the image is classified as `insufficient_capacity`, for both protocols, not as the general
`processing_error`. Earlier source versions sent no `error_code`, so scripts written for them should now match on the
code rather than on the text of `error`.

`unsupported_output_format` means that `--out` does not name a format `embed` writes. `output_encoding_failed` means that the format is supported but its encoder could not encode this picture, for example because a side is longer than the format allows. Earlier source versions reported the second case as `unsupported_output_format`, so a script that matched that code for both needs both now. A failure for lack of memory is `out_of_memory`.

`image_too_large` also covers a PNG input longer than 1,000,000 pixels on a side, which earlier source versions reported as `invalid_image`.

Two codes mean that nothing was attempted. `confirmation_required`: the picture is over a preferred resolution or memory budget, and `--allow-large-image` would permit it. `resource_refused`: the computer should not be asked to do this, and no option changes that. `--json` never asks a question, and resource notes go to standard error. `config show --json` also reports `classic_preferred_pixels`, `mosaic_preferred_pixels` and `preferred_memory_percent`. See [Resource limits](quickstart.md#resource-limits).

An image over `--max-pixels`, `--max-width` or `--max-height` is reported as `limit_exceeded` from its header, before it is decoded. A file that is over a limit and also damaged further on therefore gives `limit_exceeded`, where earlier source versions gave `invalid_image`.

The [quick start](quickstart.md#behaviour-you-can-rely-on) lists all the codes.
`info --message` is not a failure when the message does not fit: it succeeds and reports `"fits": false`.

`info` also describes images that `embed` refuses: an incomplete JPEG, and an image with 16-bit samples or two
channels. On screen it says that the image is not suitable and shows no capacity. With `--json` it still gives capacity
figures, and for such an image they are theoretical: what its dimensions would allow, not something it can be given.
`"embeddable"` is `false`, `fits` is `false`, and `"input_incomplete": true` or `"input_unsupported": true` gives the reason. For an image that `embed` accepts, none
of these three fields is present. In Mosaic reports, `supported` refers to the dimensions only. A grey-scale PNG with an
alpha channel is accepted.

`embed` reports a 16-bit or two-channel image as `invalid_image`, also when the message would be too long for its
dimensions. Earlier source versions reported that combination as `insufficient_capacity`.

After a successful Classic `extract` or `verify`, `overhead_bits` and `effective_payload_bits` describe the recovered
packet, as `embed` reports them. They are `0` when nothing was recovered.

```bash
./build/rse verify \
  --protocol classic \
  --in ./rse_classic.png \
  --json
```

`extract` and `verify` still search an incomplete JPEG. On screen they warn; with `--json` they add
`"input_incomplete": true`. The JPEG library may also print a line of its own on standard error.

A command interrupted after it has saved its output ends without a JSON object; standard error says the file was saved.

## Workflow Execution

The CLI also exposes the Roadscript workflow runtime:

```bash
./build/rse run examples/classic_roundtrip.rsx --dry-run
./build/rse run examples/mosaic_debug.rsx --dry-run
```

A real run does not replace existing files unless the step says `overwrite: true` or the run is given `--overwrite`.

A workflow never asks a question. A step whose picture is over a preferred resolution or memory budget fails unless the run is given `--allow-large-image`. A dry run reads no pictures, so it says nothing about resources.

See [DSL Reference](dsl.md) for workflow syntax and limitations.

## Related Topics

- [Getting Started](getting-started.md)
- [Corpus Evaluation](corpus_eval.md)
