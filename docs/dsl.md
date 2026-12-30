# DSL Reference

Cyphra CLI includes a small workflow DSL for scripted `rse` execution.

The runtime is intentionally conservative:

- it follows the same command behavior and validation rules as the normal CLI
- it supports `version`, `doctor`, `config show`, `info`, `embed`, `extract`,
  and `verify`
- it supports `let` bindings, explicit-list loops, `glob(...)` loops, and
  `if exists(...)` / `if not exists(...)`
- it stops on the first failing workflow step
- it reports planned/executed/skipped/failure counts in a workflow summary

Example:

```rsx
let input = "tests/fixtures/input/sample.jpg"
let output = "rse_classic.png"

embed {
  in: input
  out: output
  msg_block: "hello classic"
  protocol: classic
}

extract {
  in: output
  protocol: classic
}
```

Run a workflow:

```sh
./build/rse run examples/classic_roundtrip.rsx --dry-run
./build/rse run examples/batch_info.rsx --dry-run
```

Use `--dry-run` before a real run when a workflow writes files or expands
`glob(...)` loops. A dry run also checks the output format of every `embed` step it plans, and fails if one is unsupported; it goes on to check the remaining steps. It does not read pictures or encode anything. Size limits (`max_pixels`, `max_width`, `max_height`) are therefore checked only in a real run, for each source just before it is decoded. A step in a branch not taken, or in a loop that matches no file yet, is not checked (the summary counts them).

`msg_block` may also be written `message`, like the `--message` flag.

## Large images

Resource limits apply to each step when it runs, and a workflow never asks a question. `rse run --allow-large-image` permits steps to go past the preferred resolution and memory budget; there is no step field for this. `--no-resource-notices` applies to every step. See [Resource limits](quickstart.md#resource-limits).

## Replacing files

A step does not replace a file that already exists. Allow it for one step with
`overwrite: true` (on `embed`, `extract` or `verify`), or for the whole run with
`rse run <file> --overwrite`.

- A file written by an earlier step of the same run is replaced only when the
  later step says `overwrite: true`; `--overwrite` alone is not enough.
- A step inside a loop can never write the same path twice.
- The script, input images and key files are never replaced.

An empty `key`, `key_file` or `key_env` is an error.

Current runtime behavior:

- reports runtime failures with source location and step number
- includes elapsed time and failed-step details in the workflow summary
- expands `glob(...)` locally in deterministic lexicographic order
- reports empty glob loops explicitly as skipped
- never prints key contents in dry-run previews or workflow summaries

Current v0.1 limitations:

- no workflow JSON summary mode
- no command result capture
- no string interpolation
- no user-defined functions
- no parallel execution
- command blocks with `json: true` are accepted for parsing and dry-run
  inspection, but real workflow execution rejects them for now to avoid mixing
  per-command JSON with workflow-level terminal summaries
