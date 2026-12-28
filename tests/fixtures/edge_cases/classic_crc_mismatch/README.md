# Classic Verification Edge Cases

This note records two images from the COCO `val2017` set that are useful for
manual Classic verification checks:

- `000000020333.jpg`
- `000000035279.jpg`

They let the CLI and tooling be exercised against repeatable non-success
outcomes. No COCO image or derived file is stored in this repository; obtain the
dataset yourself (see [corpus evaluation](../../../../docs/corpus_eval.md)) and
follow its terms. These checks are not part of the automated test suite.

## Reproduction

Example commands:

```sh
./build/rse embed \
  --protocol classic \
  --in datasets/coco/val2017/000000020333.jpg \
  --out /tmp/000000020333_classic.png \
  --msg-block "roadscript-corpus-eval" \
  --step 30 \
  --json

./build/rse verify \
  --protocol classic \
  --in /tmp/000000020333_classic.png \
  --step 30 \
  --json
```

Use these cases when comparing CLI behavior across builds or validating
reporting paths in the surrounding tooling.
