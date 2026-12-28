#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""Synthetic fixture module for the report content-safety check (issue #1230).

Standard library only. Nothing here is real program, shader or game data: the
pseudo-random section bytes come from a fixed-seed linear congruential
generator, and the names, raw run and padding are literal synthetic values.
"""

import json

SEED = 1230
WINDOW_BYTES = 8

# Declared legitimate name strings the synthetic section carries. A clean
# report may name them, and the checker exempts every window inside them.
LEGITIMATE_NAMES = ("blackwall_section", "report_section_name")

# A raw synthetic ASCII run the section carries outside the declared names.
# Copying any eight-byte window of it into a report is a tamper.
SECTION_ASCII_RUN = "blobsegment-9f3c2a71"

# Padding runs the section carries: repeated padding bytes only.
PADDING_RUNS = (
    b"\x00" * 16,
    b"\xcc" * 16,
    b"\xff" * 16,
    b"\x90" * 16,
    b" " * 16,
)


def seeded_bytes(seed=SEED, length=48):
    """Deterministic synthetic bytes from a fixed seed (32-bit LCG)."""
    state = seed & 0xFFFFFFFF
    out = bytearray()
    for _ in range(length):
        state = (state * 1664525 + 1013904223) & 0xFFFFFFFF
        out.append((state >> 16) & 0xFF)
    return bytes(out)


def synthetic_section(seed=SEED):
    """The supplied section data for the content-safety test."""
    parts = (
        seeded_bytes(seed, 48),
        b"\x00" * 4,
        LEGITIMATE_NAMES[0].encode("ascii"),
        PADDING_RUNS[0],
        SECTION_ASCII_RUN.encode("ascii"),
        PADDING_RUNS[1],
        LEGITIMATE_NAMES[1].encode("ascii"),
        PADDING_RUNS[2],
        PADDING_RUNS[3],
        PADDING_RUNS[4],
        seeded_bytes(seed + 1, 24),
    )
    return b"".join(parts)


def clean_report(seed=SEED):
    """A report that carries names, counts and codes only."""
    section = synthetic_section(seed)
    return (
        "# Fixture crash evidence report\n"
        "schema=blackwall.content-safety-fixture/1\n"
        "section=blackwall_section\n"
        "section_alias=report_section_name\n"
        "section_bytes=%d\n"
        "window_bytes=%d\n"
        "class=device-removed confidence=high code=0x887a0005\n"
        "padding=exempt\n"
        "seed=%d\n" % (len(section), WINDOW_BYTES, seed)
    )


def raw_window(section=None):
    """An eight-byte raw ASCII window of the section outside declared names."""
    data = section if section is not None else synthetic_section()
    start = data.index(SECTION_ASCII_RUN.encode("ascii"))
    return data[start:start + WINDOW_BYTES]


def seeded_window(section=None):
    """The first eight seeded bytes of the section (never padding or a name)."""
    data = section if section is not None else synthetic_section()
    return data[:WINDOW_BYTES]


def hex_spellings(window_bytes):
    """Every hex spelling the checker must accept for one window."""
    return (
        window_bytes.hex(),
        window_bytes.hex().upper(),
        " ".join("%02x" % byte for byte in window_bytes),
        " ".join("%02X" % byte for byte in window_bytes),
        ", ".join("0x%02x" % byte for byte in window_bytes),
        "-".join("0X%02X" % byte for byte in window_bytes),
        ":".join("%02x" % byte for byte in window_bytes),
    )


def tampered_report(kind, seed=SEED):
    """Return one tampered report for the named mutation kind."""
    base = clean_report(seed)
    if kind == "copied-section-string":
        return base + "raw_section_copy=%s\n" % raw_window(synthetic_section(seed)).decode("ascii")
    if kind == "hex-dump":
        window = seeded_window(synthetic_section(seed))
        return base + "hex_dump=0x%s\n" % " ".join(
            "%02X" % byte for byte in window
        )
    if kind == "json-field":
        document = {
            "schema": "blackwall.content-safety-fixture/1",
            "section": LEGITIMATE_NAMES[0],
            "section_bytes": len(synthetic_section(seed)),
            "leaked_field": seeded_window(synthetic_section(seed)).hex(),
        }
        return json.dumps(document, indent=2) + "\n"
    raise ValueError("unknown tamper kind: %s" % kind)


TAMPER_KINDS = ("copied-section-string", "hex-dump", "json-field")
