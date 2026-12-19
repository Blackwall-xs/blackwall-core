#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""frame_diff.py - the device-free pixel comparator for the golden frame corpus (issue #854).

Reads the golden manifest and its PPM fixtures under tests/fixtures/golden,
compares two RGB8 images pixel by pixel and reports the changed pixel count
and the largest channel delta. No graphics device, no host image library and
no network: the standard library alone.

The corpus manifest is a small text file:

    blackwall-golden 1 hash=fnv1a64-rgb8
    image id=<name> file=<ppm> width=<w> height=<h> rule=<exact|tolerance>
          max_channel_delta=<0..255> max_differing_fraction=<0..1>
          hash=0x<16 hex> reason=<free text to end of line>

`hash` is the 64-bit FNV-1a of the RGB8 pixel bytes in row-major order, with
no header. An `exact` entry passes only when the hash equals the manifest
hash. A `tolerance` entry passes when the largest channel delta is at most
`max_channel_delta` and the fraction of pixels that differ in any channel
is at most `max_differing_fraction`.

Commands:

    python tools/frame_diff.py hash FILE
    python tools/frame_diff.py compare ACTUAL GOLDEN [--exact |
        --max-channel-delta N --max-differing-fraction F]
    python tools/frame_diff.py verify --manifest MANIFEST [--actual-dir DIR]
"""

import argparse
import os
import sys

sys.dont_write_bytecode = True

FNV1A64_OFFSET = 14695981039346656037
FNV1A64_PRIME = 1099511628211
MANIFEST_HEADER = "blackwall-golden 1"


def fnv1a64(data):
    """64-bit FNV-1a over a byte string, as the repository's frame hashes."""
    value = FNV1A64_OFFSET
    for byte in data:
        value ^= byte
        value = (value * FNV1A64_PRIME) & 0xFFFFFFFFFFFFFFFF
    return value


def format_hash(value):
    return "0x%016x" % value


def _next_token(data, offset):
    size = len(data)
    while offset < size:
        byte = data[offset:offset + 1]
        if byte in b" \t\r\n":
            offset += 1
        elif byte == b"#":
            while offset < size and data[offset:offset + 1] not in b"\r\n":
                offset += 1
        else:
            break
    start = offset
    while offset < size and data[offset:offset + 1] not in b" \t\r\n#":
        offset += 1
    if start == offset:
        raise ValueError("truncated PPM header")
    return data[start:offset].decode("ascii"), offset


def read_ppm(path):
    """Read an 8-bit RGB PPM (P3 or P6) and return (width, height, rgb bytes)."""
    with open(path, "rb") as handle:
        data = handle.read()
    magic, offset = _next_token(data, 0)
    if magic not in ("P3", "P6"):
        raise ValueError("%s: unsupported PPM magic %r" % (path, magic))
    width_text, offset = _next_token(data, offset)
    height_text, offset = _next_token(data, offset)
    maxval_text, offset = _next_token(data, offset)
    width = int(width_text)
    height = int(height_text)
    if width <= 0 or height <= 0:
        raise ValueError("%s: bad PPM dimensions %dx%d" % (path, width, height))
    if int(maxval_text) != 255:
        raise ValueError("%s: PPM maxval must be 255" % path)
    count = width * height * 3
    if magic == "P6":
        if offset >= len(data) or data[offset:offset + 1] not in b" \t\r\n":
            raise ValueError("%s: P6 header has no whitespace before the pixels" % path)
        offset += 1
        rgb = data[offset:offset + count]
        if len(rgb) != count:
            raise ValueError("%s: P6 holds %d bytes, expected %d" % (path, len(rgb), count))
    else:
        values = []
        while len(values) < count:
            token, offset = _next_token(data, offset)
            values.append(int(token))
        if any(value < 0 or value > 255 for value in values):
            raise ValueError("%s: P3 value outside 0..255" % path)
        rgb = bytes(values)
    return width, height, rgb


def write_ppm3(path, width, height, rgb):
    """Write an 8-bit RGB PPM as text, one pixel row per line."""
    if len(rgb) != width * height * 3:
        raise ValueError("pixel buffer does not match the dimensions")
    lines = ["P3", "%d %d" % (width, height), "255"]
    for y in range(height):
        row = rgb[y * width * 3:(y + 1) * width * 3]
        lines.append(" ".join(str(byte) for byte in row))
    with open(path, "w", encoding="ascii", newline="\n") as handle:
        handle.write("\n".join(lines) + "\n")


def parse_manifest(path):
    """Parse the golden manifest and return its image entries as dictionaries."""
    entries = []
    with open(path, "r", encoding="utf-8") as handle:
        lines = handle.read().splitlines()
    if not lines or not lines[0].startswith(MANIFEST_HEADER):
        raise ValueError("%s: missing %r header" % (path, MANIFEST_HEADER))
    seen = set()
    for number, line in enumerate(lines[1:], start=2):
        stripped = line.strip()
        if not stripped or stripped.startswith("#"):
            continue
        if not stripped.startswith("image "):
            raise ValueError("%s:%d: unknown manifest line" % (path, number))
        reason_at = stripped.find("reason=")
        reason = stripped[reason_at + len("reason="):] if reason_at >= 0 else ""
        field_text = stripped if reason_at < 0 else stripped[:reason_at]
        fields = {}
        for token in field_text.split():
            if token == "image":
                continue
            if "=" not in token:
                raise ValueError("%s:%d: malformed field %r" % (path, number, token))
            key, value = token.split("=", 1)
            fields[key] = value
        for required in ("id", "file", "width", "height", "rule", "hash"):
            if required not in fields:
                raise ValueError("%s:%d: image entry has no %s" % (path, number, required))
        if fields["id"] in seen:
            raise ValueError("%s:%d: duplicate image id %s" % (path, number, fields["id"]))
        seen.add(fields["id"])
        rule = fields["rule"]
        if rule not in ("exact", "tolerance"):
            raise ValueError("%s:%d: unknown rule %s" % (path, number, rule))
        entries.append({
            "id": fields["id"],
            "file": fields["file"],
            "width": int(fields["width"]),
            "height": int(fields["height"]),
            "rule": rule,
            "max_channel_delta": int(fields.get("max_channel_delta", "0")),
            "max_differing_fraction": float(fields.get("max_differing_fraction", "0")),
            "hash": int(fields["hash"], 0),
            "reason": reason,
        })
    if not entries:
        raise ValueError("%s: no image entries" % path)
    return entries


def compare_images(actual, golden, max_channel_delta=0, max_differing_fraction=0.0,
                   exact=False, label="image"):
    """Compare two (width, height, rgb) images and return a result dictionary."""
    actual_width, actual_height, actual_rgb = actual
    golden_width, golden_height, golden_rgb = golden
    total = golden_width * golden_height
    if actual_width != golden_width or actual_height != golden_height:
        return {
            "ok": False,
            "differing_pixels": total,
            "max_channel_delta": 255,
            "differing_fraction": 1.0,
            "message": "FAIL %s: dimension mismatch actual=%dx%d golden=%dx%d" % (
                label, actual_width, actual_height, golden_width, golden_height),
        }
    differing = 0
    max_delta = 0
    for index in range(0, total * 3, 3):
        pixel_delta = 0
        for channel in range(3):
            delta = abs(actual_rgb[index + channel] - golden_rgb[index + channel])
            if delta > pixel_delta:
                pixel_delta = delta
        if pixel_delta > max_delta:
            max_delta = pixel_delta
        if pixel_delta > 0:
            differing += 1
    fraction = (differing / float(total)) if total else 0.0
    if exact:
        ok = differing == 0
        rule_text = "rule=exact"
    else:
        ok = max_delta <= max_channel_delta and fraction <= max_differing_fraction
        rule_text = "rule=tolerance max_channel_delta=%d max_differing_fraction=%.4f" % (
            max_channel_delta, max_differing_fraction)
    status = "PASS" if ok else "FAIL"
    message = "%s %s: differing_pixels=%d max_channel_delta=%d differing_fraction=%.4f (%s)" % (
        status, label, differing, max_delta, fraction, rule_text)
    return {
        "ok": ok,
        "differing_pixels": differing,
        "max_channel_delta": max_delta,
        "differing_fraction": fraction,
        "message": message,
    }


def compare_entry(actual, golden, entry, label=None):
    return compare_images(
        actual,
        golden,
        max_channel_delta=entry["max_channel_delta"],
        max_differing_fraction=entry["max_differing_fraction"],
        exact=entry["rule"] == "exact",
        label=label or entry["file"],
    )


def _load(path):
    return read_ppm(path)


def command_hash(args):
    _, _, rgb = _load(args.file)
    print(format_hash(fnv1a64(rgb)))
    return 0


def command_compare(args):
    actual = _load(args.actual)
    golden = _load(args.golden)
    exact = args.exact or (args.max_channel_delta == 0 and args.max_differing_fraction == 0.0)
    result = compare_images(
        actual,
        golden,
        max_channel_delta=args.max_channel_delta,
        max_differing_fraction=args.max_differing_fraction,
        exact=exact,
        label=os.path.basename(args.golden),
    )
    print(result["message"])
    return 0 if result["ok"] else 1


def command_verify(args):
    manifest_path = os.path.abspath(args.manifest)
    manifest_dir = os.path.dirname(manifest_path)
    entries = parse_manifest(manifest_path)
    failures = 0
    for entry in entries:
        golden_path = os.path.join(manifest_dir, entry["file"])
        golden = _load(golden_path)
        if golden[0] != entry["width"] or golden[1] != entry["height"]:
            print("FAIL %s: fixture is %dx%d, manifest states %dx%d" % (
                entry["file"], golden[0], golden[1], entry["width"], entry["height"]))
            failures += 1
            continue
        golden_hash = fnv1a64(golden[2])
        if golden_hash != entry["hash"]:
            print("FAIL %s: fixture hash %s does not match manifest %s" % (
                entry["file"], format_hash(golden_hash), format_hash(entry["hash"])))
            failures += 1
            continue
        if args.actual_dir:
            actual_path = os.path.join(args.actual_dir, entry["file"])
            actual = _load(actual_path)
            result = compare_entry(actual, golden, entry, label=entry["file"])
            print(result["message"])
            if not result["ok"]:
                failures += 1
        else:
            print("PASS %s: hash=%s %dx%d rule=%s" % (
                entry["file"], format_hash(golden_hash), golden[0], golden[1], entry["rule"]))
    return 1 if failures else 0


def build_parser():
    parser = argparse.ArgumentParser(
        prog="frame_diff.py",
        description="Device-free pixel comparator for the synthetic golden frame corpus.")
    sub = parser.add_subparsers(dest="command", required=True)

    hash_parser = sub.add_parser("hash", help="print the FNV-1a 64 hash of a PPM image")
    hash_parser.add_argument("file")
    hash_parser.set_defaults(func=command_hash)

    compare_parser = sub.add_parser("compare", help="compare an actual PPM against a golden PPM")
    compare_parser.add_argument("actual")
    compare_parser.add_argument("golden")
    compare_parser.add_argument("--exact", action="store_true",
                                help="require zero differing pixels (exact hash case)")
    compare_parser.add_argument("--max-channel-delta", type=int, default=0)
    compare_parser.add_argument("--max-differing-fraction", type=float, default=0.0)
    compare_parser.set_defaults(func=command_compare)

    verify_parser = sub.add_parser("verify", help="verify a golden manifest and its fixtures")
    verify_parser.add_argument("--manifest", required=True)
    verify_parser.add_argument("--actual-dir", default=None,
                               help="compare the fixtures against actual frames in this directory")
    verify_parser.set_defaults(func=command_verify)
    return parser


def main(argv=None):
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        return args.func(args)
    except (OSError, ValueError) as error:
        print("FAIL: %s" % error, file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
