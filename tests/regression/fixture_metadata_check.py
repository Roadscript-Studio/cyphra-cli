#!/usr/bin/env python3
"""Fail if an image in this repository carries private metadata.

    python3 tests/regression/fixture_metadata_check.py <repo-root> [rse-path]

Looked for: location (GPS coordinates, XMP or IPTC place fields), time-zone offsets, unique photo identifiers, and camera
owner names or serial numbers. Orientation, colour profiles, exposure data, camera and lens models, capture times,
copyright and attribution are allowed. Only file paths and category names are printed, never field values.

Every image under tests/ or examples/ must also be listed in tests/fixtures/PROVENANCE.md with its current SHA-256, so a
new or swapped file cannot arrive without an entry. Neither check can tell whether an image is synthetic: that rests on
the recorded generation method and on review.

The script tests itself on synthetic metadata first, then checks the files Git would publish (every file when there is no
Git checkout). It needs only the Python standard library. The rse path is accepted so it runs like the other suites.
"""
from __future__ import annotations

import contextlib
import hashlib
import io
import re
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

LOCATION, TIMEZONE, IDENTIFIER, OWNER = "location", "time-zone offset", "unique identifier", "owner name or serial number"
UNREADABLE = "cannot be inspected"

# A synthetic fixture that needs such metadata on purpose is listed here, with the categories it may contain, and is
# described in tests/fixtures/PROVENANCE.md. Real photographs are never listed.
ALLOWED: dict[str, set[str]] = {}

INVENTORY = "tests/fixtures/PROVENANCE.md"
FIXTURE_DIRS = ("tests/", "examples/")

IMAGE_SUFFIXES = {".jpg", ".jpeg", ".png", ".webp", ".tif", ".tiff", ".heic", ".heif", ".avif", ".gif", ".bmp"}
SKIPPED_DIRS = {".git", "build", "node_modules", "datasets", "artifacts"}
TYPE_SIZES = {1: 1, 2: 1, 3: 2, 4: 4, 5: 8, 6: 1, 7: 1, 8: 2, 9: 4, 10: 8, 11: 4, 12: 8, 13: 4, 16: 8, 17: 8, 18: 8}

GPS_POSITION_TAGS = {2, 4, 6, 20, 22, 26, 27, 28}   # latitude, longitude, altitude, destination, method, area
EXIF_TAGS = {0x9010: TIMEZONE, 0x9011: TIMEZONE, 0x9012: TIMEZONE, 0xA420: IDENTIFIER,
             0xA430: OWNER, 0xA431: OWNER, 0xA435: OWNER}
APPLE_TAGS = {0x000B: IDENTIFIER, 0x0011: IDENTIFIER, 0x0015: IDENTIFIER, 0x0020: IDENTIFIER, 0x002B: IDENTIFIER}
CANON_TAGS = {0x0008: IDENTIFIER, 0x0028: IDENTIFIER, 0x0009: OWNER, 0x000C: OWNER, 0x0096: OWNER}

XMP_LOCATION = re.compile(rb"(exif:GPS(Dest)?(Latitude|Longitude|Altitude|AreaInformation)\b|photoshop:(City|State|Country)\b"
                          rb"|Iptc4xmpCore:(Location|CountryCode)\b|Iptc4xmpExt:Location(Shown|Created)\b)")
XMP_TIMEZONE = re.compile(rb"\d{4}-\d\d-\d\dT\d\d:\d\d(:\d\d(\.\d+)?)?[+-]\d\d:\d\d")
XMP_IDENTIFIER = re.compile(rb"(aux:SerialNumber|aux:OwnerName|exif:ImageUniqueID)\b")
IPTC_LOCATION_DATASETS = {90, 92, 95, 100, 101}


class Tiff:
    def __init__(self, data: bytes):
        self.data = data
        self.order = {b"II": "<", b"MM": ">"}[data[:2]]

    def u16(self, at: int) -> int:
        return struct.unpack_from(self.order + "H", self.data, at)[0]

    def u32(self, at: int) -> int:
        return struct.unpack_from(self.order + "I", self.data, at)[0]

    def ifd(self, at: int, base: int = 0) -> dict[int, tuple[int, int, bytes]]:
        """tag -> (type, value offset, value bytes). `base` is what out-of-line offsets count from."""
        entries = {}
        for k in range(self.u16(at)):
            e = at + 2 + 12 * k
            tag, kind, count = self.u16(e), self.u16(e + 2), self.u32(e + 4)
            size = TYPE_SIZES.get(kind, 0) * count
            where = e + 8 if size <= 4 else base + self.u32(e + 8)
            entries[tag] = (kind, where, self.data[where:where + size])
        return entries


def filled(value: bytes) -> bool:
    return any(byte not in (0, 0x20) for byte in value)


def check_tiff(data: bytes) -> set[str]:
    found: set[str] = set()
    tiff = Tiff(data)
    ifd0 = tiff.ifd(tiff.u32(4))

    if 0x8825 in ifd0:
        for tag, (kind, _, value) in tiff.ifd(struct.unpack(tiff.order + "I", ifd0[0x8825][2])[0]).items():
            if tag not in GPS_POSITION_TAGS:
                continue
            if kind in (5, 10):   # rationals: a zero numerator carries no position
                real = any(struct.unpack_from(tiff.order + "I", value, k)[0] for k in range(0, len(value), 8))
            else:
                real = filled(value)
            if real:
                found.add(LOCATION)

    if 0x8769 in ifd0:
        exif = tiff.ifd(struct.unpack(tiff.order + "I", ifd0[0x8769][2])[0])
        found |= {category for tag, category in EXIF_TAGS.items() if tag in exif and filled(exif[tag][2])}
        if 0x927C in exif:
            _, at, note = exif[0x927C]
            if note.startswith(b"Apple iOS\0"):
                inner = Tiff(note[12:14])
                inner.data = note
                entries = inner.ifd(14)
                found |= {category for tag, category in APPLE_TAGS.items() if tag in entries and filled(entries[tag][2])}
            elif ifd0.get(0x010F, (0, 0, b""))[2].startswith(b"Canon"):
                entries = tiff.ifd(at)
                found |= {category for tag, category in CANON_TAGS.items() if tag in entries and filled(entries[tag][2])}
    return found


def check_xmp(packet: bytes) -> set[str]:
    patterns = ((XMP_LOCATION, LOCATION), (XMP_TIMEZONE, TIMEZONE), (XMP_IDENTIFIER, IDENTIFIER))
    return {category for pattern, category in patterns if pattern.search(packet)}


def check_iptc(block: bytes) -> set[str]:
    for match in re.finditer(rb"\x1c\x02(.)(..)", block, re.DOTALL):
        if match.group(1)[0] in IPTC_LOCATION_DATASETS and int.from_bytes(match.group(2), "big"):
            return {LOCATION}
    return set()


def check_jpeg(data: bytes) -> set[str]:
    """Every JPEG stream in the file: the main image, EXIF thumbnails and images appended after it."""
    found: set[str] = set()
    for start in (m.start() for m in re.finditer(rb"\xff\xd8\xff", data)):
        i = start + 2
        while i + 4 <= len(data) and data[i] == 0xFF and data[i + 1] not in (0xD9, 0xDA):
            length = int.from_bytes(data[i + 2:i + 4], "big")
            body = data[i + 4:i + 2 + length]
            if data[i + 1] == 0xE1 and body.startswith(b"Exif\0\0"):
                found |= check_tiff(body[6:])
            elif data[i + 1] == 0xE1 and body.startswith(b"http://ns.adobe.com/x"):
                found |= check_xmp(body)
            elif data[i + 1] == 0xED:
                found |= check_iptc(body)
            i += 2 + length
    return found


def check_png(data: bytes) -> set[str]:
    found: set[str] = set()
    i = 8
    while i + 8 <= len(data):
        length = int.from_bytes(data[i:i + 4], "big")
        kind, body = data[i + 4:i + 8], data[i + 8:i + 8 + length]
        if kind == b"eXIf":
            found |= check_tiff(body)
        elif kind in (b"tEXt", b"zTXt", b"iTXt"):
            keyword, _, rest = body.partition(b"\0")
            if kind == b"zTXt":
                rest = zlib.decompress(rest[1:])
            elif kind == b"iTXt":
                compressed = rest[:1] == b"\x01"
                rest = rest[2:].split(b"\0", 2)[2]
                rest = zlib.decompress(rest) if compressed else rest
            if keyword.startswith(b"Raw profile type"):   # hex-encoded EXIF, IPTC or XMP
                rest = bytes.fromhex(b"".join(rest.split()[2:]).decode("ascii"))
                if rest.startswith(b"Exif\0\0"):
                    found |= check_tiff(rest[6:])
                found |= check_iptc(rest)
            found |= check_xmp(rest)
        i += 12 + length
    return found


def check_webp(data: bytes) -> set[str]:
    found: set[str] = set()
    i = 12
    while i + 8 <= len(data):
        kind, length = data[i:i + 4], int.from_bytes(data[i + 4:i + 8], "little")
        body = data[i + 8:i + 8 + length]
        if kind == b"EXIF":
            found |= check_tiff(body[6:] if body.startswith(b"Exif\0\0") else body)
        elif kind == b"XMP ":
            found |= check_xmp(body)
        i += 8 + length + (length & 1)
    return found


def check_file(path: Path) -> set[str]:
    try:
        data = path.read_bytes()
        if data.startswith(b"\xff\xd8"):
            return check_jpeg(data)
        if data.startswith(b"\x89PNG\r\n\x1a\n"):
            return check_png(data)
        if data[:4] == b"RIFF" and data[8:12] == b"WEBP":
            return check_webp(data)
        if data[:4] in (b"II*\0", b"MM\0*"):
            return check_tiff(data)
        if data[:3] == b"GIF" or data[:2] == b"BM":
            return check_xmp(data)
        # Not an image this script understands. A truncated or deliberately broken fixture is fine; HEIF is not read.
        return {UNREADABLE} if data[4:8] == b"ftyp" else set()
    except Exception:  # noqa: BLE001 - the message could quote file contents, so it is not shown
        return {UNREADABLE}


def published_images(root: Path) -> list[Path]:
    try:
        listed = subprocess.run(["git", "-C", str(root), "ls-files", "-z", "--cached", "--others", "--exclude-standard"],
                                capture_output=True, check=True).stdout.decode().split("\0")
        top = subprocess.run(["git", "-C", str(root), "rev-parse", "--show-toplevel"], capture_output=True, check=True)
        if Path(top.stdout.decode().strip()).resolve() != root.resolve():
            raise OSError("not the top of a checkout")
        paths = [root / name for name in listed if name]
    except (OSError, subprocess.CalledProcessError):
        paths = [p for p in root.rglob("*") if not SKIPPED_DIRS & set(p.relative_to(root).parts[:-1])]
    return sorted(p for p in paths if p.suffix.lower() in IMAGE_SUFFIXES and p.is_file())


def unlisted_fixtures(root: Path, images: list[Path]) -> list[str]:
    """Fixture images without an inventory row that names the path and the file's SHA-256."""
    try:
        rows = (root / INVENTORY).read_text(encoding="utf-8").splitlines()
    except OSError:
        rows = []
    missing = []
    for path in images:
        name = path.relative_to(root).as_posix()
        if not name.startswith(FIXTURE_DIRS) or name.startswith("tests/artifacts/"):
            continue
        digest = hashlib.sha256(path.read_bytes()).hexdigest()
        if not any(f"`{name}`" in row and digest in row for row in rows):
            missing.append(name)
    return missing


def check_repository(root: Path, allowed: dict[str, set[str]]) -> int:
    images = published_images(root)
    failures = 0
    for path in images:
        name = path.relative_to(root).as_posix()
        found = check_file(path) - allowed.get(name, set())
        if found:
            failures += 1
            print(f"[FAIL] {name}: {', '.join(sorted(found))}")
    if failures:
        print(f"[FAIL] {failures} of {len(images)} images carry private metadata; see {INVENTORY}")
    missing = unlisted_fixtures(root, images)
    for name in missing:
        print(f"[FAIL] {name}: no row in {INVENTORY} with this path and SHA-256")
    if failures or missing:
        return 1
    print(f"[PASS] fixture_metadata_check ({len(images)} images)")
    return 0


# --- self-test on synthetic metadata --------------------------------------------------------------------------------

SYNTHETIC_ID = b"SYNTHETIC-IDENTIFIER-0001\0"
SYNTHETIC_ZONE = b"+13:45\0"
SYNTHETIC_LATITUDE = struct.pack("<6I", 11, 1, 22, 1, 33, 1)


def make_tiff(gps: bool, private: bool, maker: str = "") -> bytes:
    """Little-endian TIFF block: orientation, an Exif IFD, and on request synthetic position and identifier fields, or an
    Apple or Canon maker note that holds a synthetic identifier."""
    def block(start: int, entries: list[tuple[int, int, int, bytes]]) -> bytes:
        table, data = struct.pack("<H", len(entries)), b""
        data_at = start + 2 + 12 * len(entries) + 4
        for tag, kind, count, value in entries:
            if len(value) <= 4:
                table += struct.pack("<HHI", tag, kind, count) + value.ljust(4, b"\0")
            else:
                table += struct.pack("<HHII", tag, kind, count, data_at + len(data))
                data += value
        return table + bytes(4) + data

    exif_entries = [(0x829A, 5, 1, struct.pack("<2I", 1, 100))]
    if private:
        exif_entries += [(0x9010, 2, len(SYNTHETIC_ZONE), SYNTHETIC_ZONE),
                         (0xA420, 2, len(SYNTHETIC_ID), SYNTHETIC_ID)]
    ifd0_entries = [(0x010F, 2, 6, b"Canon\0")] if maker == "canon" else []
    ifd0_entries.append((0x0112, 3, 1, struct.pack("<H", 6)))
    count = len(ifd0_entries) + 1 + (1 if gps else 0)
    extra = sum(len(value) for _, _, _, value in ifd0_entries if len(value) > 4)
    exif_at = 8 + 2 + 12 * count + 4 + extra
    if maker == "apple":   # offsets count from the start of the note; big-endian, as iPhones write it
        note = b"Apple iOS\0\0\x01MM" + struct.pack(">HHHII", 1, 0x002B, 2, len(SYNTHETIC_ID), 14 + 2 + 12 + 4)
        exif_entries.append((0x927C, 7, len(note) + 4 + len(SYNTHETIC_ID), note + bytes(4) + SYNTHETIC_ID))
    elif maker == "canon":   # offsets count from the start of the TIFF block
        note_at = exif_at + 2 + 12 * (len(exif_entries) + 1) + 4 + sum(len(v) for *_, v in exif_entries if len(v) > 4)
        note = struct.pack("<HHHII", 1, 0x0028, 1, 16, note_at + 2 + 12 + 4) + bytes(4) + SYNTHETIC_ID[:16]
        exif_entries.append((0x927C, 7, len(note), note))
    exif = block(exif_at, exif_entries)
    ifd0_entries.append((0x8769, 4, 1, struct.pack("<I", exif_at)))
    if gps:
        ifd0_entries.append((0x8825, 4, 1, struct.pack("<I", exif_at + len(exif))))
    out = b"II*\0" + struct.pack("<I", 8) + block(8, ifd0_entries) + exif
    if gps:
        out += block(len(out), [(1, 2, 2, b"N\0"), (2, 5, 3, SYNTHETIC_LATITUDE)])
    return out


def make_jpeg(gps: bool = False, private: bool = False, xmp: bytes = b"", maker: str = "") -> bytes:
    def segment(marker: int, body: bytes) -> bytes:
        return bytes((0xFF, marker)) + struct.pack(">H", len(body) + 2) + body

    out = b"\xff\xd8" + segment(0xE1, b"Exif\0\0" + make_tiff(gps, private, maker))
    out += segment(0xE2, b"ICC_PROFILE\0\x01\x01" + b"synthetic colour profile")
    if xmp:
        out += segment(0xE1, b"http://ns.adobe.com/xap/1.0/\0" + xmp)
    return out + b"\xff\xd9"


def self_test() -> list[str]:
    problems: list[str] = []

    def expect(label: str, condition: bool) -> None:
        if not condition:
            problems.append(label)

    with tempfile.TemporaryDirectory(prefix="rse_fixture_check_") as folder:
        root = Path(folder)

        def run(data: bytes, name: str = "a.jpg", allowed: dict[str, set[str]] | None = None) -> tuple[int, str]:
            for old in root.iterdir():
                old.unlink()
            (root / name).write_bytes(data)
            output = io.StringIO()
            with contextlib.redirect_stdout(output):
                code = check_repository(root, allowed or {})
            return code, output.getvalue()

        code, text = run(make_jpeg(gps=True))
        expect("synthetic location is detected", code == 1 and f"a.jpg: {LOCATION}" in text)
        code, text = run(make_jpeg(gps=True, private=True))
        expect("every category is named", code == 1 and all(c in text for c in (LOCATION, TIMEZONE, IDENTIFIER)))
        leaked = [SYNTHETIC_ID.rstrip(b"\0").decode(), SYNTHETIC_ZONE.rstrip(b"\0").decode(), "11", "22", "33"]
        expect("values are not printed", not any(value in text for value in leaked))
        code, text = run(make_jpeg())
        expect("orientation, exposure and colour profile pass", code == 0)
        for maker in ("apple", "canon"):
            code, text = run(make_jpeg(maker=maker))
            expect(f"{maker} maker-note identifier is detected",
                   code == 1 and f"a.jpg: {IDENTIFIER}" in text and "SYNTHETIC" not in text)
        code, _ = run(make_jpeg(xmp=b'<x:xmpmeta exif:GPSLatitude="11,22.0N"/>'))
        expect("XMP location is detected", code == 1)
        code, _ = run(make_jpeg(xmp=b'<x:xmpmeta xmp:CreateDate="2000-01-01T00:00:00+13:45"/>'))
        expect("XMP time zone is detected", code == 1)
        code, _ = run(make_jpeg(xmp=b'<x:xmpmeta xmp:CreateDate="2000-01-01T00:00:00" dc:rights="x"/>'))
        expect("a plain XMP date and rights field pass", code == 0)
        tiff = make_tiff(gps=True, private=False)
        png = b"\x89PNG\r\n\x1a\n" + struct.pack(">I", len(tiff)) + b"eXIf" + tiff + bytes(4)
        code, text = run(png, "a.png")
        expect("location in a PNG is detected", code == 1 and LOCATION in text)
        code, _ = run(make_jpeg(gps=True), allowed={"a.jpg": {LOCATION}})
        expect("a documented synthetic fixture can be allowed", code == 0)
        code, _ = run(make_jpeg(gps=True, private=True), allowed={"a.jpg": {LOCATION}})
        expect("allowing one category does not allow the others", code == 1)

    with tempfile.TemporaryDirectory(prefix="rse_fixture_inventory_") as folder:
        root = Path(folder)
        (root / "tests" / "fixtures").mkdir(parents=True)
        image = root / "tests" / "fixtures" / "a.jpg"
        image.write_bytes(make_jpeg())

        def inventory(row: str) -> int:
            (root / INVENTORY).write_text(row, encoding="utf-8")
            with contextlib.redirect_stdout(io.StringIO()):
                return check_repository(root, {})

        listed = f"| `tests/fixtures/a.jpg` | {hashlib.sha256(image.read_bytes()).hexdigest()} |\n"
        expect("a fixture without an inventory row is reported", inventory("| nothing |\n") == 1)
        expect("a listed fixture passes", inventory(listed) == 0)
        copy = image.with_name("b.jpg")
        copy.write_bytes(image.read_bytes())
        expect("a copy under an unlisted path is reported", inventory(listed) == 1)
        copy.unlink()
        image.write_bytes(make_jpeg(xmp=b"<x:xmpmeta/>"))
        expect("a listed path with different content is reported", inventory(listed) == 1)
    return problems


def main() -> int:
    if len(sys.argv) not in (2, 3):
        print("usage: fixture_metadata_check.py <repo-root> [rse-path]", file=sys.stderr)
        return 2
    problems = self_test()
    for problem in problems:
        print(f"[FAIL] self-test: {problem}")
    if problems:
        return 1
    print("self-test: 16 cases passed")
    return check_repository(Path(sys.argv[1]).resolve(), ALLOWED)


if __name__ == "__main__":
    sys.exit(main())
