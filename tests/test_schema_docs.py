#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""Drift test for docs/SCHEMAS.md and every versioned schema emitter (Issue #776).

The related-schema table of docs/SCHEMAS.md must carry one row per versioned
schema tag emitted in the source tree, with the tag, the producer, the reader
or schema document location and the first-member rule that names every
required top-level member. This test checks that table against the declared
schema tag constants and literals in the headers and writers, against the
checked-in fixtures, and against a grep of the source tree.

The grep list is recorded here as SCHEMA_GREPS. It scans include/, src/ and
tools/ only (tests and docs are not emitters) for:

  declared array constant  kXxxSchema[] = "blackwall..."
  declared constant        kXxxSchema = "blackwall..."
  member schema constant   kSchema = "blackwall..." (a struct's own tag)
  literal                  "blackwall.../N" or "blackwall....vN"
  escaped literal          \\"schema\\": \\"blackwall...\\" inside a C++ string
  python constant          NAME_SCHEMA = "blackwall..." in tools/*.py

and, for the frame-log text records, the header prefix and version constants
kFrameLogHeaderPrefix, kFrameLogVersion and kFrameLogSessionMetadataVersion.
A tag without a major version (blackwall-frame-log-compare) is not a
versioned schema tag and is not matched. A versioned-looking literal that is
not a document tag is listed in NON_SCHEMA_LITERALS with its reason, so the
grep list still fails on any new unclassified versioned literal.

Standard library only: unittest, json, re and pathlib. No tracked file is
mutated. The compatibility-matrix row is checked against the tool's own
build_matrix over the checked-in fixture folder.
"""

import json
import re
import sys
import unittest
from pathlib import Path

sys.dont_write_bytecode = True

REPO_ROOT = Path(__file__).resolve().parent.parent
SCHEMAS_DOC = REPO_ROOT / "docs" / "SCHEMAS.md"
SOURCE_ROOTS = ("include", "src", "tools")
SOURCE_SUFFIXES = (".h", ".hpp", ".cpp", ".py")

# The recorded grep list. Each entry is (name, pattern). The first capture
# group is the schema tag candidate; candidates must match VERSIONED_TAG.
SCHEMA_GREPS = (
    ("declared array constant", r'k[A-Za-z0-9_]*Schema[A-Za-z0-9_]*\s*\[\s*\]\s*=\s*"(blackwall[^"]+)"'),
    ("declared constant", r'k[A-Za-z0-9_]*Schema[A-Za-z0-9_]*\s*=\s*"(blackwall[^"]+)"'),
    ("member schema constant", r'\bkSchema\s*=\s*"(blackwall[^"]+)"'),
    ("literal", r'"(blackwall[.-][A-Za-z0-9._-]+(?:/[0-9]+|\.v[0-9]+))"'),
    ("escaped literal", r'\\"schema\\":\s*\\"(blackwall[^"\\]+)\\"'),
    ("python constant", r'^[A-Z0-9_]*SCHEMA[A-Z0-9_]*\s*=\s*"(blackwall[^"]+)"'),
)
PYTHON_CONSTANT_FLAGS = re.MULTILINE

VERSIONED_TAG = re.compile(r"blackwall[.-][a-z0-9._-]+(?:/[0-9]+|\.v[0-9]+)\Z")
# Versioned-looking literals the grep list finds that are not document schema
# tags. Each one states why; adding a new one here is a reviewed decision.
NON_SCHEMA_LITERALS = {
    "blackwall.warm.identity/1":
        "format string folded into the FNV-1a warm cache identity digest, not a document",
}
# The frame-log text records state their version in the header line and in the
# session metadata schema= token rather than in a JSON schema member.
FRAME_LOG_TAG = re.compile(r"blackwall-frame-log(?: v[0-9]+| session schema=[0-9]+)\Z")


def is_versioned_tag(tag):
    return bool(VERSIONED_TAG.match(tag) or FRAME_LOG_TAG.match(tag))
TAG_ROW = re.compile(r"^##\s+[0-9]+\.\s+Related Versioned Schemas\s*$")
FRAME_LOG_HEADER = Path("include/blackwall/runtime/frame_log.h")
FRAME_LOG_SOURCE = Path("src/runtime/frame_log.cpp")
# Issue #860: the title profile version 1 key list, in parser declared order,
# after the leading `version` member. Issue #940 extends the class B keys in
# docs/ENV_SWITCHES.md runner table order. The profile parser source, the docs
# section 10 key table, the related-schema row, the checked-in example and the
# docs/ENV_SWITCHES.md class B key paragraph must agree on this list.
TITLE_PROFILE_KEYS = (
    "prefer_warp", "gpu_backend", "shader_override_dir", "cache_dir", "skip_bink",
    "frame_rate", "hdr10", "present_vsync", "in_process", "import_routing",
    "tls_slot0_redirect", "headless", "guest_cpu_topology", "package_drive",
    "require_drive", "safe_mode", "capture_frames", "d3d12x_extended_slots",
    "d3d12x_format_parity",
    "d3d12x_translate", "deferred_cmd_lists", "deferred_release_queue",
    "descriptor_mirror", "frame_log_gpu_us", "gpu_state_shadow", "hud",
    "input_device_slots", "memory_wait_watcher", "mip_residency_guard", "net_host_sockets",
    "pipeline_faulted_list", "pso_evict", "residency_priority_policy",
    "shader_heap_ceiling", "spill_arena", "split_submissions", "thread_placement",
    "trim_spare_heap", "vram_slabs", "xmem_filebacked", "xmem_open_heap",
    "xmem_veh_watch",
)
# The version 1 keys before the class B block: they carry no class B profile
# binding, so the docs/ENV_SWITCHES.md class B key paragraph names only the rest.
TITLE_PROFILE_NON_CLASS_B_KEYS = (
    "prefer_warp", "gpu_backend", "shader_override_dir", "cache_dir", "skip_bink",
    "frame_rate", "hdr10", "present_vsync", "in_process", "import_routing",
    "tls_slot0_redirect", "headless", "guest_cpu_topology", "package_drive",
    "require_drive", "safe_mode",
)
ENV_SWITCHES_DOC = "docs/ENV_SWITCHES.md"
TITLE_PROFILE_SOURCE = "src/runtime/title_profile.cpp"
TITLE_PROFILE_FIXTURE = "tests/fixtures/title-profile/valid-v1.json"
TITLE_PROFILE_LEGACY_FIXTURE = "tests/fixtures/title-profile/legacy-v0.json"
TITLE_PROFILE_SECTION = re.compile(
    r"^##\s+10\.\s+.*`blackwall\.title-profile/1`.*$"
)


class Emitter:
    """One versioned schema emitter and its declared top-level contract."""

    def __init__(self, key, tag_source, producer_source, required, optional=(),
                 first_member="schema", fixture=None):
        self.key = key
        # ("const", path, name), ("literal", path, tag),
        # ("frame-log-header", path) or ("frame-log-session", path)
        self.tag_source = tag_source
        self.producer_source = producer_source
        self.required = tuple(required)
        self.optional = tuple(optional)
        self.first_member = first_member
        # ("json", path), ("compatibility-matrix", folder) or ("frame-log", path)
        self.fixture = fixture


EMITTERS = (
    Emitter("doctor",
            ("const", "include/blackwall/runtime/preflight_doctor.h", "kPreflightDoctorSchema"),
            "src/runtime/preflight_doctor.cpp",
            ("gpu", "agility_sdk", "os_memory", "tdr", "summary"), ("error",)),
    Emitter("settings_catalog",
            ("const", "include/blackwall/runtime/settings_catalog.h", "kSchema"),
            "src/runtime/settings_catalog.cpp", ("rows",)),
    Emitter("compatibility_matrix",
            ("const", "tools/compatibility_matrix.py", "SCHEMA"),
            "tools/compatibility_matrix.py", ("criteria", "matrix", "conflicts"),
            fixture=("compatibility-matrix", "tests/fixtures/compatibility-matrix")),
    Emitter("stage4_gate_summary",
            ("const", "tools/stage4_perf_gate.py", "SUMMARY_SCHEMA"),
            "tools/stage4_perf_gate.py",
            ("title_id", "host_class", "legacy_baseline", "passed", "exit_code", "lines"),
            ("adapter_pattern", "cpu_count", "ram_class", "known_classes", "error",
             "report_only")),
    Emitter("stage4_report_diff",
            ("const", "tools/stage4_report_diff.py", "SCHEMA"),
            "tools/stage4_report_diff.py",
            ("title_id", "host_class", "build_before", "build_after", "rows", "counts")),
    Emitter("boot_report",
            ("const", "include/blackwall/runtime/boot_report.h", "kBootReportSchema"),
            "src/runtime/boot_report.cpp",
            ("runner_version", "exit_class", "frames_presented", "frames_refused",
             "frames_missed", "frames_late", "fault_class", "fault", "fault_code",
             "device_lost", "device_lost_reason", "warm_cache", "stages", "switches"),
            ("max_frames_stops", "build", "last_stage", "swapchain",
             "armed_env_switches", "probe_slots")),
    Emitter("boot_plan",
            ("const", "include/blackwall/runtime/boot_plan.h", "kBootPlanSchema"),
            "src/runtime/boot_plan.cpp",
            ("runner_version", "stage", "package_root", "title_id", "profile", "mode",
             "safe_mode", "safe_mode_set", "package_drive", "switches",
             "command_line"),
            ("build",)),
    Emitter("playability_evidence",
            ("const", "include/blackwall/runtime/run_evidence.h", "kRunEvidenceSchema"),
            "src/runtime/run_evidence.cpp",
            ("title_id", "tier", "boot_report", "sustained", "input", "audio", "memory"),
            ("pacing", "save", "host_class", "adapter", "date", "runner_version", "build",
             "probe_slots"),
            fixture=("json", "tests/fixtures/playability-evidence-pass.json")),
    Emitter("playability_verdict",
            ("const", "include/blackwall/bench/playability.h", "kPlayabilityVerdictSchema"),
            "src/bench/playability.cpp",
            ("passed", "status", "title_id", "tier", "tier_floor_fps", "criteria",
             "missing_fields", "summary"), ("error",),
            fixture=("json", "tests/fixtures/compatibility-matrix/"
                             "synthetic-60fps-2026-12-18.verdict.json")),
    Emitter("run_evidence_dir",
            ("const", "include/blackwall/runtime/run_evidence.h",
             "kRunEvidenceDirectorySchema"),
            "src/runtime/run_evidence.cpp", ("title_id",)),
    Emitter("run_memory",
            ("const", "include/blackwall/runtime/run_evidence.h", "kRunEvidenceMemorySchema"),
            "src/runtime/run_evidence.cpp",
            ("measured", "peak_commit_bytes", "budget_bytes"),
            ("rss_bytes", "peak_rss_bytes", "commit_bytes", "tracked_gpu_bytes",
             "peak_tracked_gpu_bytes", "dedicated_video_memory_bytes", "growth")),
    Emitter("crash_evidence",
            ("const", "include/blackwall/runtime/crash_report.h", "kCrashEvidenceSchema"),
            "src/runtime/crash_report.cpp",
            ("phase", "timestamp_utc", "process_id", "exception", "fault",
             "dump_written", "frames", "boot_trace", "switches")),
    Emitter("diagnose",
            ("literal", "src/runtime/diagnose_report.cpp", "blackwall.diagnose/1"),
            "src/runtime/diagnose_report.cpp",
            ("package", "verdict", "boot", "artifacts", "pso_cache_summary",
             "stalled_compiles", "fault", "crash_evidence", "refusals",
             "unreleased_sync", "wait_chains", "stubs", "ranked_findings"),
            ("boot_report", "crash_classification", "unclean_end")),
    Emitter("matrix",
            ("literal", "src/runtime/matrix_report.cpp", "blackwall.matrix/1"),
            "src/runtime/matrix_report.cpp",
            ("package", "timeout_seconds", "sample_interval_ms", "frames", "baseline",
             "configs", "diff", "failure_mode_changing_toggles",
             "progress_changing_toggles")),
    Emitter("input_evidence",
            ("const", "include/blackwall/input/input_evidence.h", "kInputEvidenceSchema"),
            "src/runtime/input_evidence.cpp",
            ("present", "counts", "totals", "high_water", "latency_sample_count",
             "latency_samples", "change_events")),
    Emitter("save_evidence",
            ("const", "include/blackwall/runtime/save_evidence.h", "kSaveEvidenceSchema"),
            "src/runtime/save_roots.cpp",
            ("key", "present", "write_count", "readback_count", "bytes_written",
             "sequence", "readback_ok", "restart_ok"),
            ("restart_scope", "ledger_ignored")),
    Emitter("av_sync_evidence",
            ("const", "include/blackwall/audio/av_sync_harness.h", "kAvSyncEvidenceSchema"),
            "src/runtime/av_sync_harness.cpp",
            ("present", "within_budget", "video_hz", "sample_rate",
             "frames_per_audio_block", "audio_clock_skew_ppm", "frames_presented",
             "audio_callbacks", "samples_produced", "samples_played", "samples_dropped",
             "samples_missing", "underrun_events", "overrun_events",
             "max_queue_depth_samples", "max_abs_drift_samples", "worst_drift_samples",
             "worst_drift_frame", "worst_drift_sample", "budgets", "failure_count",
             "failures")),
    Emitter("bench_title",
            ("literal", "src/bench/title_json.cpp", "blackwall.bench.title/1"),
            "src/bench/title_json.cpp",
            ("title_id", "build", "host", "arms", "adapters", "arm_results",
             "comparison", "notes"), ("stage4", "gpu_time")),
    Emitter("frame_log",
            ("frame-log-header", "include/blackwall/runtime/frame_log.h"),
            "src/runtime/frame_log.cpp", ("frame", "session"), ("verdict",),
            first_member=None, fixture=("frame-log", "tests/fixtures/frame-log-baseline.log")),
    Emitter("frame_log_session_metadata",
            ("frame-log-session", "include/blackwall/runtime/frame_log.h"),
            "src/runtime/frame_log.cpp",
            ("build_id", "adapter", "resolution", "target_fps", "switches",
             "session_start_utc"), first_member="schema=1"),
    Emitter("unclean_end_marker",
            ("const", "include/blackwall/runtime/unclean_end_marker.h",
             "kUncleanEndMarkerSchema"),
            "src/runtime/unclean_end_marker.cpp",
            ("boot_id", "started_unix_ms", "safe_mode"),
            first_member="schema=blackwall.unclean-end/1"),
    Emitter("support_bundle_manifest",
            ("const", "tools/redaction_check.py", "SCHEMA"),
            "tools/redaction_check.py",
            ("rules_version", "dump_included", "files")),
    Emitter("warm_cache_coverage",
            ("literal", "include/blackwall/gpu/warm_manifest.h",
             "blackwall.warm-cache-coverage/1"),
            "src/gpu/warm_manifest.cpp",
            ("recorded_states", "hit_count", "miss_count", "corrupt_count",
             "blob_bytes", "coverage_pct", "missing_or_corrupt"), ("hotset_coverage",)),
    Emitter("warm_cache_hotset_coverage",
            ("literal", "include/blackwall/gpu/warm_manifest.h",
             "blackwall.warm-cache-hotset-coverage/1"),
            "src/gpu/warm_manifest.cpp",
            ("drawn_states", "covered_drawn_states", "uncovered_drawn_states",
             "absent_drawn_states", "corrupt_drawn_states", "missing_drawn_states",
             "key_mismatch_drawn_states", "coverage_pct", "uncovered_hashes")),
    Emitter("memory_hotspots",
            ("literal", "src/core/memory_hotspots.cpp", "blackwall.memory_hotspots/1"),
            "src/core/memory_hotspots.cpp",
            ("elapsed_ms", "dirty_pages_total", "dirty_takes_total",
             "dirty_regions_tracked", "dirty_regions_dropped", "top_dirty_regions",
             "copy", "stalls")),
    Emitter("run_report",
            ("literal", "src/loader/import_router.cpp", "blackwall.run-report.v1"),
            "src/loader/import_router.cpp", ("import_routing", "stub_calls", "stub_hits_total"),
            ("import_disagreements",)),
    Emitter("title_profile",
            ("const", "include/blackwall/runtime/title_profile.h", "kTitleProfileSchema"),
            TITLE_PROFILE_SOURCE,
            TITLE_PROFILE_KEYS,
            first_member="version",
            fixture=("title-profile", TITLE_PROFILE_FIXTURE)),
    Emitter("conformance_findings",
            ("const", "include/blackwall/gpu/conformance_findings.h", "kFindingsSchema"),
            "include/blackwall/gpu/conformance_findings.h",
            ("adapters",),
            fixture=("json", "tests/fixtures/conformance/baseline.json")),
    Emitter("ctest_skip_report",
            ("const", "tools/check_ctest_skips.py", "SKIP_REPORT_SCHEMA"),
            "tools/check_ctest_skips.py",
            ("logs", "expected", "blocks", "skip_parts", "skips", "summaries",
             "unexpected", "missing", "reason_mismatches", "failures", "verdict")),
    Emitter("ctest_duration_summary",
            ("const", "tools/check_ctest_skips.py", "DURATION_SUMMARY_SCHEMA"),
            "tools/check_ctest_skips.py",
            ("factor", "floor_seconds", "count", "tests", "slowest", "baseline",
             "regressions")),
)


def read_text(relative_path):
    return (REPO_ROOT / relative_path).read_text(encoding="utf-8")


def parse_constant(text, name):
    pattern = re.compile(
        r"\b" + re.escape(name) + r"(?:\s*\[\s*\])?\s*=\s*\"(blackwall[^\"]+)\""
    )
    match = pattern.search(text)
    if match is None:
        return None
    return match.group(1)


def resolve_tag(emitter):
    """Reads the declared schema tag from the emitter's source constant or literal."""
    kind = emitter.tag_source[0]
    if kind == "const":
        _, path, name = emitter.tag_source
        return parse_constant(read_text(path), name)
    if kind == "literal":
        _, path, tag = emitter.tag_source
        return tag if tag in read_text(path) else None
    if kind == "frame-log-header":
        _, path = emitter.tag_source
        text = read_text(path)
        prefix = re.search(r'kFrameLogHeaderPrefix\[\]\s*=\s*"([^"]+)"', text)
        version = re.search(r"\bkFrameLogVersion\s*=\s*([0-9]+)", text)
        if prefix is None or version is None:
            return None
        return "%s v%s" % (prefix.group(1), version.group(1))
    if kind == "frame-log-session":
        _, path = emitter.tag_source
        text = read_text(path)
        prefix = re.search(r'kFrameLogHeaderPrefix\[\]\s*=\s*"([^"]+)"', text)
        version = re.search(r"\bkFrameLogSessionMetadataVersion\s*=\s*([0-9]+)", text)
        if prefix is None or version is None:
            return None
        if ("# %s session" % prefix.group(1)) not in read_text(FRAME_LOG_SOURCE):
            return None
        return "%s session schema=%s" % (prefix.group(1), version.group(1))
    raise AssertionError("unknown tag source %r" % (emitter.tag_source,))


def first_member_of(emitter, tag):
    return tag if emitter.first_member is None else emitter.first_member


def harvest_source_tags():
    """Runs the recorded grep list over include/, src/ and tools/."""
    patterns = [
        (name, re.compile(pattern, PYTHON_CONSTANT_FLAGS if name == "python constant" else 0))
        for name, pattern in SCHEMA_GREPS
    ]
    found = {}
    for root in SOURCE_ROOTS:
        for path in sorted((REPO_ROOT / root).rglob("*")):
            if not path.is_file() or path.suffix not in SOURCE_SUFFIXES:
                continue
            text = path.read_text(encoding="utf-8", errors="ignore")
            for _, pattern in patterns:
                for match in pattern.finditer(text):
                    tag = match.group(1)
                    if VERSIONED_TAG.match(tag):
                        found.setdefault(tag, set()).add(path.relative_to(REPO_ROOT).as_posix())
    for emitter in EMITTERS:
        if emitter.tag_source[0] in ("frame-log-header", "frame-log-session"):
            tag = resolve_tag(emitter)
            if tag is not None:
                found.setdefault(tag, set()).add(FRAME_LOG_HEADER.as_posix())
    return found


def split_markdown_row(line):
    """Splits a Markdown table row on '|' outside backticks, as the C++ drift test does."""
    trimmed = line.strip()
    if len(trimmed) < 2 or trimmed[0] != "|" or trimmed[-1] != "|":
        return []
    columns = []
    current = []
    in_backticks = False
    for char in trimmed[1:-1]:
        if char == "`":
            in_backticks = not in_backticks
            current.append(char)
        elif char == "|" and not in_backticks:
            columns.append("".join(current).strip())
            current = []
        else:
            current.append(char)
    columns.append("".join(current).strip())
    return columns


def backtick_tokens(cell):
    return re.findall(r"`([^`]+)`", cell)


def parse_related_table(doc_text):
    """Returns the rows of the Related Versioned Schemas table as dicts."""
    lines = doc_text.splitlines()
    start = None
    for index, line in enumerate(lines):
        if TAG_ROW.match(line.strip()):
            start = index + 1
            break
    if start is None:
        return []
    rows = []
    seen_table = False
    header_seen = False
    for line in lines[start:]:
        stripped = line.strip()
        if stripped.startswith("|"):
            seen_table = True
            columns = split_markdown_row(stripped)
            if len(columns) != 4:
                continue
            if not header_seen:
                header_seen = True
                continue
            if all(char in ":- " for char in strip_backticks(columns[0])):
                continue
            rows.append({
                "tag_cell": columns[0],
                "tag": strip_backticks(columns[0]),
                "producer": columns[1],
                "reader": columns[2],
                "rule": columns[3],
                "line": line,
            })
            continue
        if seen_table:
            break
    return rows


def strip_backticks(text):
    return text.replace("`", "").strip()


def related_row_line(doc_text, tag):
    """Returns the related-schema table row line for tag, or None.

    Only a parsed row of the Related Versioned Schemas table is considered,
    so a heading or a prose line that names the tag before the table is never
    returned as the row.
    """
    for row in parse_related_table(doc_text):
        if row["tag"] == tag:
            return row["line"]
    return None


def mutate_related_row(doc_text, tag, transform):
    """Applies transform to the related-schema table row line for tag.

    transform returns the replacement row text, or None to delete the whole
    line. Returns the mutated document text, or None when the table has no
    row for the tag or the row line does not occur exactly once in the
    document.
    """
    row_line = related_row_line(doc_text, tag)
    if row_line is None:
        return None
    lines = doc_text.splitlines(keepends=True)
    matches = [
        index for index, line in enumerate(lines)
        if line.rstrip("\r\n") == row_line
    ]
    if len(matches) != 1:
        return None
    index = matches[0]
    replacement = transform(row_line)
    if replacement is None:
        del lines[index]
    else:
        lines[index] = replacement + lines[index][len(row_line):]
    return "".join(lines)


def validate_emitter_row(emitter, tag, row):
    """Checks one doc row's first-member rule against the emitter declaration."""
    errors = []
    tokens = backtick_tokens(row["rule"])
    if not tokens:
        return ["docs/SCHEMAS.md: row %s has no backticked member tokens" % tag]
    first = first_member_of(emitter, tag)
    if tokens[0] != first:
        errors.append(
            "docs/SCHEMAS.md: row %s first member is %r, expected %r"
            % (tag, tokens[0], first)
        )
    for member in emitter.required + emitter.optional:
        if member not in tokens:
            errors.append("docs/SCHEMAS.md: row %s is missing member %s" % (tag, member))
    present = [token for token in tokens[1:] if token in emitter.required]
    if present != list(emitter.required):
        errors.append(
            "docs/SCHEMAS.md: row %s required member order is %s, expected %s"
            % (tag, present, list(emitter.required))
        )
    return errors


def validate_table(doc_text, emitters):
    """Checks the related-schema table against every declared emitter."""
    errors = []
    rows = parse_related_table(doc_text)
    if not rows:
        return ["docs/SCHEMAS.md: Related Versioned Schemas table not found"]
    by_tag = {}
    for row in rows:
        tag_tokens = backtick_tokens(row["tag_cell"])
        if len(tag_tokens) != 1:
            errors.append(
                "docs/SCHEMAS.md: tag cell %r must hold one backticked tag" % row["tag_cell"]
            )
            continue
        if row["tag"] in by_tag:
            errors.append("docs/SCHEMAS.md: duplicate row for %s" % row["tag"])
        by_tag[row["tag"]] = row
    declared = set()
    for emitter in emitters:
        tag = resolve_tag(emitter)
        if tag is None:
            errors.append(
                "%s: declared schema tag not found in %s"
                % (emitter.key, emitter.tag_source[1])
            )
            continue
        declared.add(tag)
        row = by_tag.get(tag)
        if row is None:
            errors.append("docs/SCHEMAS.md: no row for %s (%s)" % (tag, emitter.key))
            continue
        errors.extend(validate_emitter_row(emitter, tag, row))
    for tag in by_tag:
        if tag not in declared:
            errors.append("docs/SCHEMAS.md: row %s names no declared emitter" % tag)
    return errors


def validate_source_grep(found, emitters):
    """Checks that the recorded grep list and the emitter declarations agree."""
    errors = []
    declared = set()
    for emitter in emitters:
        tag = resolve_tag(emitter)
        if tag is None:
            errors.append("%s: declared schema tag not found" % emitter.key)
        else:
            declared.add(tag)
    for tag in sorted(found):
        if tag not in declared and tag not in NON_SCHEMA_LITERALS:
            errors.append("source emits %s with no emitter declaration" % tag)
    for tag in sorted(declared):
        if tag not in found:
            errors.append("declared %s was not found by the recorded grep list" % tag)
    for tag in sorted(NON_SCHEMA_LITERALS):
        if tag not in found:
            errors.append("excluded literal %s is no longer in the source tree" % tag)
    return errors


def validate_producer_source(emitter, tag):
    """Checks that the declared member list matches the names the producer source uses."""
    errors = []
    try:
        text = read_text(emitter.producer_source)
    except OSError as exc:
        return ["%s: producer source unreadable: %s" % (emitter.key, exc)]
    first = first_member_of(emitter, tag)
    names = [first] if first.isidentifier() else []
    names += list(emitter.required) + list(emitter.optional)
    for name in names:
        pattern = r"(?<![A-Za-z0-9_])" + re.escape(name) + r"(?![A-Za-z0-9_])"
        if not re.search(pattern, text):
            errors.append(
                "%s: %s does not name member %s" % (emitter.key, emitter.producer_source, name)
            )
    return errors


def title_profile_parser_keys():
    """Reads the version 1 key set and order from the one profile parser source."""
    text = read_text(TITLE_PROFILE_SOURCE)
    apply_start = text.index("Status ApplyField(")
    apply_end = text.index("Status ParseProfileObject(", apply_start)
    apply_keys = re.findall(r'key == "([a-z0-9_]+)"', text[apply_start:apply_end])
    bindings = re.search(
        r"kClassBProfileBindings\[\]\s*=\s*\{(.*?)\n\};", text, re.DOTALL
    )
    if bindings is None:
        return []
    class_b_keys = re.findall(r'\{"([a-z0-9_]+)",\s*"BLACKWALL_', bindings.group(1))
    return ["version"] + apply_keys + class_b_keys


def parse_env_switches_class_b_keys(doc_text):
    """Returns the class B profile key list of the docs/ENV_SWITCHES.md paragraph."""
    marker = "optional boolean profile key"
    start = doc_text.find(marker)
    if start < 0:
        return []
    list_at = doc_text.find("lowercased:", start)
    if list_at < 0:
        return []
    list_at += len("lowercased:")
    end = doc_text.find(".", list_at)
    if end < 0:
        return []
    return re.findall(r"`([a-z0-9_]+)`", doc_text[list_at:end])


def parse_title_profile_key_table(doc_text):
    """Returns the key column of the docs section 10 title profile key table."""
    lines = doc_text.splitlines()
    start = None
    for index, line in enumerate(lines):
        if TITLE_PROFILE_SECTION.match(line.strip()):
            start = index + 1
            break
    if start is None:
        return []
    keys = []
    header_seen = False
    for line in lines[start:]:
        stripped = line.strip()
        if stripped.startswith("|"):
            columns = split_markdown_row(stripped)
            if len(columns) < 2:
                continue
            if not header_seen:
                header_seen = True
                continue
            tokens = backtick_tokens(columns[0])
            if tokens:
                keys.append(tokens[0])
            continue
        if header_seen:
            break
    return keys


def validate_fixture(emitter, tag):
    """Checks the emitter against its checked-in fixture, when it has one."""
    if emitter.fixture is None:
        return []
    kind, path = emitter.fixture
    errors = []
    first = first_member_of(emitter, tag)
    if kind == "title-profile":
        doc = json.loads(read_text(path))
        keys = list(doc.keys())
        if not keys or keys[0] != first:
            errors.append(
                "%s: first member is %r, expected %r"
                % (path, keys[0] if keys else None, first)
            )
        if doc.get("version") != 1:
            errors.append("%s: version is %r, expected 1" % (path, doc.get("version")))
        if keys[1:] != list(emitter.required):
            errors.append(
                "%s: key list %s does not match the declared version 1 key set %s"
                % (path, keys[1:], list(emitter.required))
            )
        legacy = json.loads(read_text(TITLE_PROFILE_LEGACY_FIXTURE))
        unknown = [
            key for key in legacy if key != "version" and key not in emitter.required
        ]
        if unknown:
            errors.append(
                "%s: unknown key(s) %s" % (TITLE_PROFILE_LEGACY_FIXTURE, sorted(unknown))
            )
        if legacy.get("version", 0) != 0:
            errors.append(
                "%s: version is %r, expected 0"
                % (TITLE_PROFILE_LEGACY_FIXTURE, legacy.get("version"))
            )
        return errors
    if kind == "json":
        doc = json.loads(read_text(path))
        keys = list(doc.keys())
        if not keys or keys[0] != first:
            errors.append(
                "%s: first member is %r, expected %r"
                % (path, keys[0] if keys else None, first)
            )
        if doc.get("schema") != tag:
            errors.append("%s: schema %r is not %r" % (path, doc.get("schema"), tag))
        for member in emitter.required:
            if member not in keys:
                errors.append("%s: fixture is missing required member %s" % (path, member))
        present = [key for key in keys[1:] if key in emitter.required]
        if present != list(emitter.required):
            errors.append(
                "%s: fixture required member order is %s, expected %s"
                % (path, present, list(emitter.required))
            )
        return errors
    if kind == "compatibility-matrix":
        tools_dir = str(REPO_ROOT / "tools")
        if tools_dir not in sys.path:
            sys.path.insert(0, tools_dir)
        import compatibility_matrix
        doc = compatibility_matrix.build_matrix(str(REPO_ROOT / path))
        keys = list(doc.keys())
        if not keys or keys[0] != first:
            errors.append(
                "%s: built matrix first member is %r, expected %r"
                % (path, keys[0] if keys else None, first)
            )
        if doc.get("schema") != tag:
            errors.append("%s: built matrix schema %r is not %r" % (path, doc.get("schema"), tag))
        for member in emitter.required:
            if member not in keys:
                errors.append("%s: built matrix is missing required member %s" % (path, member))
        return errors
    if kind == "frame-log":
        lines = read_text(path).splitlines()
        prefix = tag.split(" v")[0] + " v"
        if not lines or not lines[0].startswith(prefix):
            errors.append(
                "%s: first line %r does not start with %r"
                % (path, lines[0] if lines else None, prefix)
            )
        return errors
    raise AssertionError("unknown fixture kind %r" % (kind,))


class RelatedSchemaDocDriftTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.doc_text = SCHEMAS_DOC.read_text(encoding="utf-8")
        cls.rows = parse_related_table(cls.doc_text)
        cls.rows_by_tag = {row["tag"]: row for row in cls.rows}

    def test_related_table_is_complete_and_consistent(self):
        self.assertEqual(validate_table(self.doc_text, EMITTERS), [])

    def test_every_versioned_tag_in_source_has_a_row(self):
        found = harvest_source_tags()
        self.assertEqual(validate_source_grep(found, EMITTERS), [])
        document_tags = found.keys() - NON_SCHEMA_LITERALS.keys()
        self.assertEqual(sorted(self.rows_by_tag), sorted(document_tags))

    def test_grep_list_matches_the_versioned_tag_shape(self):
        found = harvest_source_tags()
        self.assertIn("blackwall.doctor/1", found)
        self.assertIn("blackwall.crash-evidence/1", found)
        # An unversioned tag is not a versioned schema tag and stays out.
        self.assertNotIn("blackwall-frame-log-compare", found)
        # A versioned identity format string is found and explicitly excluded.
        self.assertIn("blackwall.warm.identity/1", found)
        self.assertIn("blackwall.warm.identity/1", NON_SCHEMA_LITERALS)
        for tag in found:
            self.assertTrue(is_versioned_tag(tag), tag)

    def test_row_lookup_selects_the_table_row_not_a_heading_or_prose(self):
        tag = "blackwall.crash-evidence/1"
        row_line = related_row_line(self.doc_text, tag)
        self.assertIsNotNone(
            row_line, "docs/SCHEMAS.md related-schema table has no row for %s" % tag
        )
        self.assertTrue(row_line.lstrip().startswith("|"), row_line)
        columns = split_markdown_row(row_line.strip())
        self.assertEqual(len(columns), 4, row_line)
        self.assertEqual(strip_backticks(columns[0]), tag)
        # A heading and a prose line naming the tag before the table (the shape
        # main's section 3.1 has) must not be taken for the table row.
        synthetic = (
            "## 3.1 `%s` additive members\n\n"
            "The `%s` tag gained additive members in prose.\n\n"
            "## 9. Related Versioned Schemas\n\n"
            "| Schema tag | Producer | Reader | First member rule |\n"
            "| :--- | :--- | :--- | :--- |\n"
            "| `%s` | producer | reader | `schema` first. |\n"
        ) % (tag, tag, tag)
        self.assertEqual(
            related_row_line(synthetic, tag),
            "| `%s` | producer | reader | `schema` first. |" % tag,
        )
        self.assertIsNone(related_row_line(synthetic, "blackwall.doctor/1"))

    def test_title_profile_key_list_matches_parser_and_examples(self):
        expected = ["version"] + list(TITLE_PROFILE_KEYS)
        self.assertEqual(title_profile_parser_keys(), expected)
        self.assertEqual(parse_title_profile_key_table(self.doc_text), expected)
        row = self.rows_by_tag.get("blackwall.title-profile/1")
        self.assertIsNotNone(
            row, "docs/SCHEMAS.md related-schema table has no row for the title profile"
        )
        self.assertEqual(backtick_tokens(row["rule"]), expected)
        fixture_keys = list(json.loads(read_text(TITLE_PROFILE_FIXTURE)).keys())
        self.assertEqual(fixture_keys, expected)

    def test_title_profile_key_list_matches_env_switches_doc(self):
        class_b_keys = list(TITLE_PROFILE_KEYS[len(TITLE_PROFILE_NON_CLASS_B_KEYS):])
        self.assertEqual(list(TITLE_PROFILE_KEYS[:len(TITLE_PROFILE_NON_CLASS_B_KEYS)]),
                         list(TITLE_PROFILE_NON_CLASS_B_KEYS))
        env_doc = read_text(ENV_SWITCHES_DOC)
        self.assertEqual(parse_env_switches_class_b_keys(env_doc), class_b_keys)

    def test_drift_fails_when_a_doc_row_is_removed(self):
        tag = "blackwall.crash-evidence/1"
        row_line = related_row_line(self.doc_text, tag)
        self.assertIsNotNone(
            row_line, "docs/SCHEMAS.md related-schema table has no row for %s" % tag
        )
        self.assertTrue(row_line.lstrip().startswith("|"), row_line)
        mutated = mutate_related_row(self.doc_text, tag, lambda line: None)
        self.assertIsNotNone(mutated)
        self.assertNotIn(row_line, mutated)
        self.assertEqual(self.doc_text.count(tag), mutated.count(tag) + 1)
        self.assertEqual(len(self.doc_text.splitlines()), len(mutated.splitlines()) + 1)
        errors = validate_table(mutated, EMITTERS)
        self.assertTrue(errors)
        self.assertTrue(
            any("no row for blackwall.crash-evidence/1" in error for error in errors), errors
        )

    def test_drift_fails_when_a_tag_is_misspelled(self):
        tag = "blackwall.crash-evidence/1"
        row_line = related_row_line(self.doc_text, tag)
        self.assertIsNotNone(
            row_line, "docs/SCHEMAS.md related-schema table has no row for %s" % tag
        )
        self.assertTrue(row_line.lstrip().startswith("|"), row_line)
        mutated = mutate_related_row(
            self.doc_text, tag,
            lambda line: line.replace("`%s`" % tag, "`blackwall.crash-evidence/2`", 1),
        )
        self.assertIsNotNone(mutated)
        self.assertNotEqual(mutated, self.doc_text)
        self.assertNotIn(row_line, mutated)
        errors = validate_table(mutated, EMITTERS)
        self.assertTrue(errors)
        self.assertTrue(
            any("no row for blackwall.crash-evidence/1" in error for error in errors), errors
        )
        self.assertTrue(
            any("row blackwall.crash-evidence/2 names no declared emitter" in error
                for error in errors),
            errors,
        )

    def test_drift_fails_when_a_required_member_is_dropped(self):
        tag = "blackwall.crash-evidence/1"
        row_line = related_row_line(self.doc_text, tag)
        self.assertIsNotNone(
            row_line, "docs/SCHEMAS.md related-schema table has no row for %s" % tag
        )
        mutated = mutate_related_row(
            self.doc_text, tag, lambda line: line.replace("`boot_trace`, ", "", 1)
        )
        self.assertIsNotNone(mutated)
        self.assertNotEqual(mutated, self.doc_text)
        self.assertNotIn(row_line, mutated)
        errors = validate_table(mutated, EMITTERS)
        self.assertTrue(errors)
        self.assertTrue(
            any("is missing member boot_trace" in error for error in errors), errors
        )


def _make_emitter_test(emitter):
    def test(self):
        tag = resolve_tag(emitter)
        self.assertIsNotNone(tag, "%s: declared schema tag not found" % emitter.key)
        self.assertTrue(is_versioned_tag(tag), tag)
        self.assertEqual(validate_producer_source(emitter, tag), [])
        self.assertEqual(validate_fixture(emitter, tag), [])
        row = self.rows_by_tag.get(tag)
        self.assertIsNotNone(row, "docs/SCHEMAS.md has no row for %s" % tag)
        self.assertEqual(validate_emitter_row(emitter, tag, row), [])

    return test


for _emitter in EMITTERS:
    setattr(
        RelatedSchemaDocDriftTest,
        "test_emitter_%s" % _emitter.key,
        _make_emitter_test(_emitter),
    )
del _emitter


if __name__ == "__main__":
    unittest.main()
