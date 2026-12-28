#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""tools/redaction_check.py - apply the log redaction rules to a local log file.

This is the optional offline checker named by issue #780. It exists so a
contributor or a bot can check a synthetic fixture log against the redaction
contract of docs/CRASH_EVIDENCE.md section "Log redaction rules and the local
support bundle". It reads one local file, writes one report, and never opens a
network connection, never uploads anything and never calls a host API. The
standard library only.

The redaction classes, written as our own list:

  user-folder   A user's home folder: a drive or rooted Users path, or the
                Windows profile environment reference.
  bearer-token  An Authorization bearer or basic header, or a JWT-shaped
                three-part token anywhere in the line.
  secret-shaped Any value under a key whose name names a credential, and any
                token carrying one of the public credential prefixes this file
                lists itself.
  email         An email address.
  account-id    Any value under a key whose name names an account, user,
                player, gamertag, XUID or Live id.

A matched value is replaced whole with `<redacted:<class>>`, keeping the
surrounding line and the key name of a `key=value` log line. When a value is
ambiguous it is hidden: any value under a sensitive key is hidden whether or
not it looks like a credential. Placeholders never match a rule, so a second
pass leaves the output unchanged and reports nothing.

Content safety (issue #1230). The same tool carries a report content-safety
checker: it parses a report text and flags any contiguous eight-byte window of
supplied section data, spelled either as its raw ASCII/UTF-8 bytes or as its
hex spelling (any letter case, optional `0x` byte prefixes and any run of
separator characters between bytes). Two exemptions are stated and applied:
windows covered by a declared legitimate name string, and low-entropy padding
windows made of one repeated padding byte (`0x00`, `0xCC`, `0xFF`, `0x90` or
`0x20`). The standard library only.

Bundle caps (the doc table and these constants must agree; the drift test in
tests/test_redaction_check.py holds them together):

  newest runs kept       3
  frame-log.txt          2097152 bytes
  boot-report.json       262144 bytes
  diagnose.txt           262144 bytes
  crash-evidence.json    65536 bytes
  crash-report.log       262144 bytes
  manifest.json          16384 bytes
  bundle total           4194304 bytes
  opt-in dump            67108864 bytes, excluded by default

Usage:

    python tools/redaction_check.py PATH [--redacted-out PATH]
        [--manifest-out PATH] [--max-bytes N]
    python tools/redaction_check.py --list-rules
    python tools/redaction_check.py --content-safety REPORT --section-data PATH
        [--section-name NAME ...]

Exit status:
  0 - the file was processed and the residual scan found no class left, or
      the content-safety check found no section window in the report
  1 - the redacted text still matches a class (a rule bug; never expected),
      or the content-safety check flagged a window
  2 - usage error or unreadable input
"""

from __future__ import annotations

import argparse
from collections import namedtuple
import os
import re
import sys

sys.dont_write_bytecode = True

SCHEMA = "blackwall.support-bundle-manifest/1"
RULES_VERSION = 1

CLASSES = (
    "user-folder",
    "bearer-token",
    "secret-shaped",
    "email",
    "account-id",
)

PLACEHOLDERS = {name: "<redacted:%s>" % name for name in CLASSES}

MAX_RUNS = 3
FILE_CAPS = {
    "frame-log.txt": 2097152,
    "boot-report.json": 262144,
    "diagnose.txt": 262144,
    "crash-evidence.json": 65536,
    "crash-report.log": 262144,
    "manifest.json": 16384,
}
BUNDLE_CAP_BYTES = 4194304
OPT_IN_DUMP_CAP_BYTES = 67108864
OPT_IN_DUMP_DEFAULT = False

# Public credential prefix markers this project lists itself. A token that
# starts with one and carries a body of 12 or more token characters is hidden.
SECRET_PREFIXES = (
    "ghp_",
    "gho_",
    "ghu_",
    "ghs_",
    "ghr_",
    "github_pat_",
    "AKIA",
    "ASIA",
    "sk-",
    "xoxb-",
    "xoxp-",
)

SENSITIVE_KEY_WORDS = (
    "password",
    "passwd",
    "secret",
    "token",
    "api_key",
    "api-key",
    "apikey",
    "credential",
    "authorization",
    "private_key",
    "private-key",
    "signature",
)

ACCOUNT_KEY_WORDS = (
    "account_id",
    "account-id",
    "accountid",
    "account",
    "xuid",
    "user_id",
    "user-id",
    "userid",
    "player_id",
    "player-id",
    "playerid",
    "gamertag",
    "live_id",
    "live-id",
    "liveid",
)

# A key=value or key: value pair in a log line. The key is a run of name
# characters; the value is the whole remainder of the line (trailing
# whitespace aside), so no tail of a matched value stays behind. A value that
# starts with a placeholder this tool already wrote does not match, and the
# guard allows the whitespace the separator's trailing \s* can leave in front
# of the placeholder: without it the separator backtracks out of that
# whitespace, the guard sees the space instead of `<redacted:` and a second
# pass re-matches the placeholder, dropping the space and reporting a residual
# on text that is already clean. A placeholder never reads as a key either,
# since its closing `>` stands between its words and any separator.
_KEY_SEPARATOR = r"(\s*[:=]\s*)"
_VALUE = r"(?![ \t]*<redacted:)[^\r\n]*[^\s\r\n]"


def _key_pattern(words):
    body = "|".join(re.escape(word) for word in words)
    return r"(?i)\b([A-Za-z0-9_.-]*(?:%s)[A-Za-z0-9_.-]*)%s%s" % (
        body,
        _KEY_SEPARATOR,
        _VALUE,
    )


# Rules run in this order. Each entry is (rule id, class, description, regex,
# replace kind). "value" keeps the key and separator and replaces only the
# matched value; "whole" replaces the whole match. An optional callable takes
# the match object and returns the replacement text.
RULES = (
    (
        "user-folder-drive-path",
        "user-folder",
        "a drive-letter Users path hides the drive, Users and the folder name",
        re.compile(r"(?i)(?<![A-Za-z0-9])[A-Z]:[\\/]{1,2}Users[\\/]{1,2}[^\\/\s\"'<>:;,|]+"),
        "whole",
    ),
    (
        "user-folder-rooted-path",
        "user-folder",
        "a rooted Users or home path hides the path root and the folder name",
        re.compile(r"(?i)(?<![A-Za-z0-9:])[\\/]{1,2}(?:Users|home)[\\/]{1,2}[^\\/\s\"'<>:;,|]+"),
        "whole",
    ),
    (
        "user-folder-env-reference",
        "user-folder",
        "a Windows profile environment reference is hidden whole",
        re.compile(r"(?i)%(?:USERPROFILE|LOCALAPPDATA|APPDATA|TEMP|TMP)%"),
        "whole",
    ),
    (
        "bearer-header",
        "bearer-token",
        "an Authorization bearer header is hidden whole, scheme word and token, of any token length",
        re.compile(r"(?i)\bAuthorization\s*[:=]\s*Bearer\s+[A-Za-z0-9._~+/=-]+"),
        "whole",
    ),
    (
        "basic-header",
        "bearer-token",
        "an Authorization basic header is hidden whole, scheme word and value, of any value length",
        re.compile(r"(?i)\bAuthorization\s*[:=]\s*Basic\s+[A-Za-z0-9+/]+={0,2}"),
        "whole",
    ),
    (
        "jwt-token",
        "bearer-token",
        "a JWT-shaped three-part token is hidden whole",
        re.compile(r"\beyJ[A-Za-z0-9_-]{4,}\.[A-Za-z0-9_-]{4,}\.[A-Za-z0-9_-]*"),
        "whole",
    ),
    (
        "secret-assignment",
        "secret-shaped",
        "the whole value under a password, secret, token, key or credential key is hidden",
        re.compile(_key_pattern(SENSITIVE_KEY_WORDS)),
        "value",
    ),
    (
        "secret-prefix",
        "secret-shaped",
        "a token carrying a listed public credential prefix is hidden whole",
        re.compile(
            r"(?<![A-Za-z0-9_])(?:%s)[A-Za-z0-9_-]{12,}"
            % "|".join(re.escape(prefix) for prefix in SECRET_PREFIXES)
        ),
        "whole",
    ),
    (
        "email-address",
        "email",
        "an email address is hidden whole",
        re.compile(r"[A-Za-z0-9._%+-]+@[A-Za-z0-9-]+(?:\.[A-Za-z0-9-]+)+"),
        "whole",
    ),
    (
        "account-id-field",
        "account-id",
        "the whole value under an account, user, player, gamertag or XUID key is hidden",
        re.compile(_key_pattern(ACCOUNT_KEY_WORDS)),
        "value",
    ),
)

RULES_BY_ID = {rule[0]: rule for rule in RULES}

# A residual scan also fails when a key value that was already replaced still
# carries a tail after its placeholder, the partial-mask bug a truncated value
# pattern would leave behind. This rule is a safety net, not a redaction rule.
_TAIL_PATTERN = re.compile(
    r"(?i)\b[A-Za-z0-9_.-]*(?:%s)\s*[:=]\s*<redacted:[a-z-]+>[ \t]+\S"
    % "|".join(
        re.escape(word) for word in SENSITIVE_KEY_WORDS + ACCOUNT_KEY_WORDS
    )
)
RESIDUAL_TAIL_RULES = (
    (
        "value-tail",
        "secret-shaped",
        "a redacted key value still carries text after its placeholder",
        _TAIL_PATTERN,
    ),
)


def _apply_rule(text, rule):
    """Return (new_text, count) for one rule over the whole text."""
    _, class_name, _, pattern, kind = rule
    replacement = PLACEHOLDERS[class_name]
    if kind == "value":
        return pattern.subn(lambda match: match.group(1) + match.group(2) + replacement, text)
    return pattern.subn(lambda match: replacement, text)


def redact_text(text):
    """Apply every rule in order.

    Returns (redacted_text, rule_counts) where rule_counts maps rule id to the
    number of replacements it made, including zero entries.
    """
    counts = {rule[0]: 0 for rule in RULES}
    result = text
    for rule in RULES:
        result, count = _apply_rule(result, rule)
        counts[rule[0]] = count
    return result, counts


def class_counts(rule_counts):
    """Fold rule counts into class counts in CLASSES order, zeros included."""
    counts = {name: 0 for name in CLASSES}
    for rule in RULES:
        counts[rule[1]] += rule_counts.get(rule[0], 0)
    return counts


def residual_counts(text):
    """Count every rule hit and every leftover value tail in text."""
    counts = {}
    for rule in RULES:
        counts[rule[0]] = len(rule[3].findall(text))
    for rule in RESIDUAL_TAIL_RULES:
        counts[rule[0]] = len(rule[3].findall(text))
    return counts


def total(values):
    return sum(values.values())


# Content-safety contract (issue #1230). A report carries names, counts and
# codes only and never program bytes: no contiguous window of the supplied
# section data may appear in report text, raw or as hex. The window size, the
# padding bytes and the exemptions are stated in docs/CRASH_EVIDENCE.md.
CONTENT_SAFETY_WINDOW_BYTES = 8
CONTENT_SAFETY_PADDING_BYTES = (0x00, 0xCC, 0xFF, 0x90, 0x20)

# Hex spelling: each byte is two hex digits with an optional 0x prefix, and
# any run of whitespace, comma, semicolon, colon, underscore or dash may sit
# between bytes. Letter case is ignored through the inline flag.
_HEX_SEPARATOR = r"[\s,;:_-]*"
_HEX_BYTE_PREFIX = r"(?:0x)?"

ContentSafetyFinding = namedtuple("ContentSafetyFinding", "spelling window offset")


def content_safety_windows(section_data, names=(), window=CONTENT_SAFETY_WINDOW_BYTES):
    """Return the non-exempt windows of section data as a set of bytes.

    A window is exempt when every byte is the same padding byte from
    CONTENT_SAFETY_PADDING_BYTES, or when it is a contiguous substring of one
    of the declared legitimate name strings in names.
    """
    section_bytes = (
        section_data.encode("utf-8")
        if isinstance(section_data, str)
        else bytes(section_data)
    )
    name_bytes = [
        name.encode("utf-8") if isinstance(name, str) else bytes(name)
        for name in names
    ]
    windows = set()
    if window <= 0 or len(section_bytes) < window:
        return windows
    for offset in range(len(section_bytes) - window + 1):
        candidate = section_bytes[offset:offset + window]
        if (
            candidate[0] in CONTENT_SAFETY_PADDING_BYTES
            and candidate == bytes((candidate[0],)) * window
        ):
            continue
        if any(candidate in name for name in name_bytes):
            continue
        windows.add(candidate)
    return windows


def _raw_spelling(window_bytes):
    """The window as report text, or None when it is not valid UTF-8."""
    try:
        return window_bytes.decode("utf-8")
    except UnicodeDecodeError:
        return None


def _hex_spelling_pattern(window_bytes):
    parts = ["%02x" % byte for byte in window_bytes]
    return re.compile(
        r"(?i)"
        + _HEX_BYTE_PREFIX
        + (_HEX_SEPARATOR + _HEX_BYTE_PREFIX).join(parts)
    )


def content_safety_findings(
    report_text, section_data, names=(), window=CONTENT_SAFETY_WINDOW_BYTES
):
    """Every occurrence in report_text of a non-exempt section window.

    Returns a list of ContentSafetyFinding(spelling, window, offset) where
    spelling is "raw" (ASCII/UTF-8 bytes) or "hex" (hex spelling), window is
    the offending bytes and offset is its start in report_text. Raw matches
    are reported first for each window, then hex matches.
    """
    findings = []
    for window_bytes in sorted(content_safety_windows(section_data, names, window)):
        raw = _raw_spelling(window_bytes)
        if raw:
            start = 0
            while True:
                index = report_text.find(raw, start)
                if index < 0:
                    break
                findings.append(ContentSafetyFinding("raw", window_bytes, index))
                start = index + len(raw)
        for match in _hex_spelling_pattern(window_bytes).finditer(report_text):
            findings.append(ContentSafetyFinding("hex", window_bytes, match.start()))
    findings.sort(key=lambda finding: (finding.offset, finding.spelling, finding.window))
    return findings


def content_safety_clean(
    report_text, section_data, names=(), window=CONTENT_SAFETY_WINDOW_BYTES
):
    """True when report_text carries no non-exempt section window."""
    return not content_safety_findings(report_text, section_data, names, window)


def format_content_safety_report(
    report_text, section_data, names=(), window=CONTENT_SAFETY_WINDOW_BYTES
):
    """Deterministic content-safety summary, one line per flagged window."""
    windows = content_safety_windows(section_data, names, window)
    findings = content_safety_findings(report_text, section_data, names, window)
    lines = [
        "content-safety: window_bytes=%d windows=%d violations=%d"
        % (window, len(windows), len(findings))
    ]
    for finding in findings:
        lines.append(
            "violation spelling=%s window=%s at=%d"
            % (finding.spelling, finding.window.hex(), finding.offset)
        )
    return "\n".join(lines) + "\n"


def run_content_safety(report_path, section_path, names, window=CONTENT_SAFETY_WINDOW_BYTES):
    """Read one report text and one section file, print the summary, return an exit code."""
    with open(report_path, "r", encoding="utf-8", errors="replace", newline="") as handle:
        report_text = handle.read()
    with open(section_path, "rb") as handle:
        section_data = handle.read()
    summary = format_content_safety_report(report_text, section_data, names, window)
    sys.stdout.write(summary)
    return 0 if content_safety_clean(report_text, section_data, names, window) else 1


def build_manifest(source_name, byte_count, truncated, classes):
    """The single-file support-bundle manifest of schema blackwall.support-bundle-manifest/1."""
    return {
        "schema": SCHEMA,
        "rules_version": RULES_VERSION,
        "dump_included": OPT_IN_DUMP_DEFAULT,
        "files": [
            {
                "name": source_name,
                "bytes": byte_count,
                "truncated": truncated,
                "classes_redacted": dict(classes),
            }
        ],
    }


def manifest_json(manifest):
    """Deterministic JSON text for a manifest (fixed key order, two-space indent)."""
    import json

    return json.dumps(manifest, indent=2, sort_keys=False) + "\n"


def format_report(source_name, rule_counts, classes, residual):
    lines = [
        "redaction-check: rules_version=%d source=%s classes=%d values=%d residual=%d"
        % (
            RULES_VERSION,
            source_name,
            sum(1 for count in classes.values() if count > 0),
            total(classes),
            total(residual),
        )
    ]
    for rule in RULES:
        count = rule_counts.get(rule[0], 0)
        if count > 0:
            lines.append(
                "class=%s rule=%s count=%d" % (rule[1], rule[0], count)
            )
    if total(residual) > 0:
        for rule in RULES + RESIDUAL_TAIL_RULES:
            count = residual.get(rule[0], 0)
            if count > 0:
                lines.append("residual class=%s rule=%s count=%d" % (rule[1], rule[0], count))
    return "\n".join(lines) + "\n"


def format_rules():
    lines = ["redaction-check: rules_version=%d classes=%d rules=%d" % (
        RULES_VERSION, len(CLASSES), len(RULES))]
    for rule in RULES:
        lines.append("class=%s rule=%s detail=%s" % (rule[1], rule[0], rule[2]))
    lines.append("newest-runs=%d" % MAX_RUNS)
    for name, cap in FILE_CAPS.items():
        lines.append("file=%s cap-bytes=%d" % (name, cap))
    lines.append("bundle-cap-bytes=%d" % BUNDLE_CAP_BYTES)
    lines.append("opt-in-dump-cap-bytes=%d" % OPT_IN_DUMP_CAP_BYTES)
    lines.append("opt-in-dump-default=%s" % ("included" if OPT_IN_DUMP_DEFAULT else "excluded"))
    lines.append("content-safety-window-bytes=%d" % CONTENT_SAFETY_WINDOW_BYTES)
    lines.append(
        "content-safety-padding-bytes=%s"
        % ",".join("%02x" % byte for byte in CONTENT_SAFETY_PADDING_BYTES)
    )
    return "\n".join(lines) + "\n"


def read_source(path, max_bytes):
    """Read path as text, optionally truncating to max_bytes (0 keeps all)."""
    with open(path, "rb") as handle:
        raw = handle.read() if max_bytes <= 0 else handle.read(max_bytes)
        truncated = False
        if max_bytes > 0:
            truncated = bool(handle.read(1))
    return raw.decode("utf-8", errors="replace"), truncated


def run(path, redacted_out, manifest_out, max_bytes):
    text, truncated = read_source(path, max_bytes)
    redacted, rule_counts = redact_text(text)
    classes = class_counts(rule_counts)
    residual = residual_counts(redacted)
    source_name = os.path.basename(path)
    report = format_report(source_name, rule_counts, classes, residual)
    sys.stdout.write(report)
    if redacted_out:
        with open(redacted_out, "wb") as handle:
            handle.write(redacted.encode("utf-8"))
    if manifest_out:
        manifest = build_manifest(
            source_name,
            len(text.encode("utf-8")),
            truncated,
            classes,
        )
        with open(manifest_out, "w", encoding="utf-8", newline="\n") as handle:
            handle.write(manifest_json(manifest))
    if total(residual) > 0:
        sys.stderr.write("redaction-check: residual class remained after redaction\n")
        return 1
    return 0


def main(argv=None):
    parser = argparse.ArgumentParser(
        prog="redaction_check.py",
        description="Apply the Blackwall log redaction rules to one local log file.",
    )
    parser.add_argument("path", nargs="?", help="log file to check")
    parser.add_argument("--redacted-out", metavar="PATH", help="write the redacted text to PATH")
    parser.add_argument("--manifest-out", metavar="PATH", help="write a support-bundle manifest JSON to PATH")
    parser.add_argument(
        "--max-bytes",
        type=int,
        default=0,
        metavar="N",
        help="keep only the first N bytes of the input (0 keeps the whole file)",
    )
    parser.add_argument("--list-rules", action="store_true", help="print the rule and cap table and exit")
    parser.add_argument(
        "--content-safety",
        metavar="REPORT",
        help="check a report text for windows of supplied section data",
    )
    parser.add_argument(
        "--section-data",
        metavar="PATH",
        help="the supplied section data file for --content-safety",
    )
    parser.add_argument(
        "--section-name",
        action="append",
        default=[],
        metavar="NAME",
        help="a declared legitimate name string exempt from --content-safety",
    )
    args = parser.parse_args(argv)

    if args.list_rules:
        sys.stdout.write(format_rules())
        return 0
    if args.content_safety:
        if not args.section_data:
            parser.error("--content-safety requires --section-data")
        if not os.path.isfile(args.content_safety) or not os.path.isfile(args.section_data):
            sys.stderr.write("redaction-check: cannot read input file\n")
            return 2
        try:
            return run_content_safety(
                args.content_safety, args.section_data, args.section_name
            )
        except OSError as error:
            sys.stderr.write("redaction-check: %s\n" % error.strerror)
            return 2
    if not args.path:
        parser.error("PATH is required unless --list-rules or --content-safety is given")
    if args.max_bytes < 0:
        parser.error("--max-bytes must be zero or positive")
    if not os.path.isfile(args.path):
        sys.stderr.write("redaction-check: cannot read input file\n")
        return 2
    try:
        return run(args.path, args.redacted_out, args.manifest_out, args.max_bytes)
    except OSError as error:
        sys.stderr.write("redaction-check: %s\n" % error.strerror)
        return 2


if __name__ == "__main__":
    sys.exit(main())
