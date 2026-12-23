#!/usr/bin/env bash
# Package an already-built `rse` executable into the downloadable archive. This script only packages: it does not build
# anything and needs neither the Roadscript Engine nor any library. Official builds are made by Roadscript.
#
#   assemble-release.sh --rse <path/to/rse> --version <x.y.z> --sample <image.jpg> --out <output dir>
#                       [--provenance <file>] [--platform macos-arm64]
#
# --provenance is a plain-text file written by the builder (Engine revision, toolchain, build configuration). It is copied
# into the archive as BUILD_INFO.txt after the facts that can be read from the executable itself.
# Output: <out>/cyphra-cli-<version>-<platform>.tar.gz and <same name>.sha256 (the archive's single top-level folder has the same name).
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"; repo="$(cd "$here/../.." && pwd)"
RSE=""; VER=""; SAMPLE=""; OUT=""; PROV=""; PLATFORM="macos-arm64"
while [ $# -gt 0 ]; do case "$1" in
  --rse) RSE=$2; shift 2;; --version) VER=$2; shift 2;; --sample) SAMPLE=$2; shift 2;; --out) OUT=$2; shift 2;;
  --provenance) PROV=$2; shift 2;; --platform) PLATFORM=$2; shift 2;; *) echo "unknown option: $1" >&2; exit 2;; esac; done
for v in RSE VER SAMPLE OUT; do [ -n "${!v}" ] || { echo "missing --$(echo $v | tr A-Z a-z)" >&2; exit 2; }; done
[ -x "$RSE" ] || { echo "not an executable: $RSE" >&2; exit 2; }
[ -f "$SAMPLE" ] || { echo "sample image not found: $SAMPLE" >&2; exit 2; }
[[ "$VER" =~ ^[0-9]+\.[0-9]+\.[0-9]+([-.][0-9A-Za-z.]+)?$ ]] || { echo "version must look like 1.2.3" >&2; exit 2; }
file "$RSE" | grep -q "Mach-O 64-bit executable arm64" || { echo "expected a macOS arm64 executable" >&2; exit 2; }

name="cyphra-cli-$VER-$PLATFORM"; stage="$(mktemp -d)"; root="$stage/$name"
trap 'rm -rf "$stage"' EXIT
mkdir -p "$root/bin" "$root/examples" "$OUT"
install -m 755 "$RSE" "$root/bin/rse"
install -m 644 "$repo/USAGE_POLICY.md" "$root/USAGE_POLICY.md"
install -m 644 "$repo/THIRD_PARTY_NOTICES.txt" "$root/THIRD_PARTY_NOTICES.txt"
install -m 644 "$repo/docs/quickstart.md" "$root/QUICKSTART.md"
install -m 644 "$here/examples/classic_roundtrip.rsx" "$here/examples/batch_info.rsx" "$root/examples/"
install -m 644 "$SAMPLE" "$root/examples/sample.jpg"
{
  echo "Cyphra CLI $VER ($PLATFORM)"
  echo
  echo "executable      : bin/rse"
  echo "sha256 (rse)    : $(shasum -a 256 "$root/bin/rse" | cut -d' ' -f1)"
  echo "size (rse)      : $(stat -f%z "$root/bin/rse") bytes"
  echo "architecture    : $(lipo -archs "$root/bin/rse")"
  echo "minimum macOS   : $(vtool -show-build "$root/bin/rse" | awk '/minos/{print $2}')"
  echo "linked system libraries:"; otool -L "$root/bin/rse" | tail -n +2 | awk '{print "  " $1}'
  if [ -n "$PROV" ]; then echo; echo "build provenance (supplied by the builder):"; sed 's/^/  /' "$PROV"; fi
  echo
  echo "Usage policy: USAGE_POLICY.md. Third-party notices: THIRD_PARTY_NOTICES.txt."
} > "$root/BUILD_INFO.txt"
chmod 644 "$root/BUILD_INFO.txt"
# Deterministic archive: sorted entries, fixed owner and time, no extended attributes, no gzip timestamp.
find "$root" -exec touch -t 202001010000 {} +
( cd "$stage" && find "$name" | LC_ALL=C sort > list.txt && COPYFILE_DISABLE=1 tar --no-recursion --uid 0 --gid 0 --numeric-owner -cf - -T list.txt | gzip -n -9 > "$OUT/$name.tar.gz" )
( cd "$OUT" && shasum -a 256 "$name.tar.gz" > "$name.tar.gz.sha256" )
echo "$OUT/$name.tar.gz"; cat "$OUT/$name.tar.gz.sha256"
