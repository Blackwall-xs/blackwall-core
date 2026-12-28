#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""Unit and drift tests for tools/redaction_check.py (issue #780).

Standard library only: unittest + tempfile. No tracked file is mutated. The
drive-letter and rooted home-path spellings are built from parts so this test
file carries no path a hygiene gate would flag.
"""

import importlib.util
import json
import os
import re
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TOOLS_DIR = os.path.join(REPO_ROOT, "tools")
DOCS_DIR = os.path.join(REPO_ROOT, "docs")
FIXTURE_PATH = os.path.join(
    REPO_ROOT, "tests", "fixtures", "redaction", "support-bundle-fixture.log"
)
CONTENT_SAFETY_FIXTURE_PATH = os.path.join(
    REPO_ROOT, "tests", "fixtures", "redaction", "content_safety_fixture.py"
)
CRASH_DOC = os.path.join(DOCS_DIR, "CRASH_EVIDENCE.md")
FRAME_DOC = os.path.join(DOCS_DIR, "FRAME_LOG.md")
SCHEMAS_DOC = os.path.join(DOCS_DIR, "SCHEMAS.md")

sys.path.insert(0, TOOLS_DIR)

import check_gates  # noqa: E402
import redaction_check  # noqa: E402
import support_bundle  # noqa: E402

# Sensitive values the fixture carries. None is a real credential, account,
# mailbox or folder name.
FIXTURE_SECRETS = (
    "exampleuser",
    "synthetic-fixture-key-value",
    "not-a-real-password",
    "ghp_syntheticFixtureValue012345",
    "synthetic-bearer-value-12345",
    "c3ludGhldGljLWJhc2ljLXZhbHVl",
    "eyJhbGciOiJIUzI1NiJ9",
    "player.one@example.invalid",
    "2535410000000001",
)


def load_content_safety_fixture():
    spec = importlib.util.spec_from_file_location(
        "content_safety_fixture", CONTENT_SAFETY_FIXTURE_PATH
    )
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def read_text(path):
    with open(path, "r", encoding="utf-8", newline="") as handle:
        return handle.read().replace("\r\n", "\n")


def run_tool(*args):
    return subprocess.run(
        [sys.executable, os.path.join(TOOLS_DIR, "redaction_check.py")] + list(args),
        capture_output=True,
        text=True,
    )


def run_bundle(*args):
    return subprocess.run(
        [sys.executable, os.path.join(TOOLS_DIR, "support_bundle.py")] + list(args),
        capture_output=True,
        text=True,
    )


def write_tree(directory, files):
    """Write {relative path: text or bytes} under directory and return it."""
    for relative, content in files.items():
        path = os.path.join(directory, *relative.split("/"))
        parent = os.path.dirname(path)
        if parent:
            os.makedirs(parent, exist_ok=True)
        data = content if isinstance(content, bytes) else content.encode("utf-8")
        with open(path, "wb") as handle:
            handle.write(data)
    return directory


def parse_report(stdout):
    """Return (summary dict, list of (class, rule, count))."""
    summary = {}
    hits = []
    for line in stdout.splitlines():
        if line.startswith("redaction-check:"):
            for token in line.split()[1:]:
                if "=" in token:
                    key, value = token.split("=", 1)
                    summary[key] = value
        elif line.startswith("class="):
            fields = dict(token.split("=", 1) for token in line.split())
            hits.append((fields["class"], fields["rule"], int(fields["count"])))
        elif line.startswith("residual "):
            fields = dict(token.split("=", 1) for token in line.split()[1:])
            hits.append(("residual:" + fields["class"], fields["rule"], int(fields["count"])))
    return summary, hits


class TestRules(unittest.TestCase):
    def test_each_class_and_rule_matches(self):
        drive = "X" + ":" + "\\Users\\" + "alice" + "\\AppData\\Local"
        rooted = "\\Users\\" + "bob" + "\\docs"
        home = "/home" + "/" + "carol" + "/notes"
        cases = (
            ("home=" + drive, "user-folder", "user-folder-drive-path"),
            ("home=" + rooted, "user-folder", "user-folder-rooted-path"),
            ("home=" + home, "user-folder", "user-folder-rooted-path"),
            ("profile=%LOCALAPPDATA%\\Blackwall", "user-folder", "user-folder-env-reference"),
            ("api_key=abc123", "secret-shaped", "secret-assignment"),
            ("blob ghp_abcdefghijklmnop1234 seen", "secret-shaped", "secret-prefix"),
            ("Authorization: Bearer abcdef123456", "bearer-token", "bearer-header"),
            ("Authorization: Basic YWxsb3duYWJsZQ==", "bearer-token", "basic-header"),
            ("jwt eyJhbGciOiJIUzI1NiJ9.eyJzdWIiOiJ4In0.c2ln tail", "bearer-token", "jwt-token"),
            ("mail=player@example.invalid", "email", "email-address"),
            ("xuid=1234567890", "account-id", "account-id-field"),
        )
        for text, class_name, rule_id in cases:
            with self.subTest(rule=rule_id):
                redacted, counts = redaction_check.redact_text(text)
                self.assertEqual(counts[rule_id], 1, redacted)
                classes = redaction_check.class_counts(counts)
                self.assertEqual(classes[class_name], 1, redacted)
                self.assertIn(redaction_check.PLACEHOLDERS[class_name], redacted)
                self.assertEqual(redaction_check.total(redaction_check.residual_counts(redacted)), 0)

    def test_key_value_line_keeps_the_key(self):
        redacted, _ = redaction_check.redact_text("account_id=2535410000000001\n")
        self.assertEqual(redacted, "account_id=<redacted:account-id>\n")

    def test_whole_value_is_replaced_with_no_tail(self):
        cases = (
            ("gamertag=Some Gamertag\n", "gamertag=<redacted:account-id>\n", "account-id"),
            ("secret=a b c\n", "secret=<redacted:secret-shaped>\n", "secret-shaped"),
            ("password=abc,def\n", "password=<redacted:secret-shaped>\n", "secret-shaped"),
            ("api_key=abc;def\n", "api_key=<redacted:secret-shaped>\n", "secret-shaped"),
            (
                "Authorization: Bearer abc1234\n",
                "<redacted:bearer-token>\n",
                "bearer-token",
            ),
            ("Authorization: Basic YWJj\n", "<redacted:bearer-token>\n", "bearer-token"),
            (
                "token=Bearer abcdefghijklmno\n",
                "token=<redacted:secret-shaped>\n",
                "secret-shaped",
            ),
            (
                "secret=user@example.invalid\n",
                "secret=<redacted:secret-shaped>\n",
                "secret-shaped",
            ),
            (
                "account_token=abc123\n",
                "account_token=<redacted:secret-shaped>\n",
                "secret-shaped",
            ),
        )
        for text, expected, class_name in cases:
            with self.subTest(text=text):
                redacted, counts = redaction_check.redact_text(text)
                self.assertEqual(redacted, expected)
                classes = redaction_check.class_counts(counts)
                self.assertEqual(classes[class_name], 1)
                self.assertEqual(redaction_check.total(counts), 1)
                self.assertEqual(
                    redaction_check.total(redaction_check.residual_counts(redacted)), 0
                )

    def test_whitespace_separator_redacts_in_one_pass_with_no_residual(self):
        # Issue #780 review round 2, B4: the separator's trailing whitespace
        # used to backtrack past the placeholder guard, so the second pass
        # re-matched its own placeholder and reported a residual.
        cases = (
            (
                "password: hunter2\n",
                "password: <redacted:secret-shaped>\n",
                "secret-shaped",
            ),
            (
                "password = hunter2\n",
                "password = <redacted:secret-shaped>\n",
                "secret-shaped",
            ),
            (
                "password:   hunter2\n",
                "password:   <redacted:secret-shaped>\n",
                "secret-shaped",
            ),
            (
                "token: abc def\n",
                "token: <redacted:secret-shaped>\n",
                "secret-shaped",
            ),
            (
                "api_key: abc\n",
                "api_key: <redacted:secret-shaped>\n",
                "secret-shaped",
            ),
            (
                "secret:\tvalue\n",
                "secret:\t<redacted:secret-shaped>\n",
                "secret-shaped",
            ),
            (
                'password: "hunter2"\n',
                "password: <redacted:secret-shaped>\n",
                "secret-shaped",
            ),
            (
                "account_id: 12345\n",
                "account_id: <redacted:account-id>\n",
                "account-id",
            ),
            (
                "xuid: 2533274812345678\n",
                "xuid: <redacted:account-id>\n",
                "account-id",
            ),
            (
                "gamertag: Some Gamertag\n",
                "gamertag: <redacted:account-id>\n",
                "account-id",
            ),
        )
        for text, expected, class_name in cases:
            with self.subTest(text=text):
                redacted, counts = redaction_check.redact_text(text)
                self.assertEqual(redacted, expected)
                classes = redaction_check.class_counts(counts)
                self.assertEqual(classes[class_name], 1)
                self.assertEqual(redaction_check.total(counts), 1)
                self.assertEqual(
                    redaction_check.total(redaction_check.residual_counts(redacted)), 0
                )

    def test_authorization_none_is_secret_shaped_per_the_doc(self):
        # docs/CRASH_EVIDENCE.md: the secret-shaped class covers an
        # Authorization value that is not a bearer or basic header, and the
        # key and separator stay. None and a bare scheme word both take it.
        for text in (
            "Authorization: none\n",
            "Authorization: Bearer\n",
            "Authorization=none\n",
        ):
            with self.subTest(text=text):
                redacted, counts = redaction_check.redact_text(text)
                expected = "Authorization%s<redacted:secret-shaped>\n" % (
                    ": " if ": " in text else "="
                )
                self.assertEqual(redacted, expected)
                classes = redaction_check.class_counts(counts)
                self.assertEqual(classes["secret-shaped"], 1)
                self.assertEqual(classes["bearer-token"], 0)
                self.assertEqual(
                    redaction_check.total(redaction_check.residual_counts(redacted)), 0
                )

    def test_precedence_holds_with_a_whitespace_separator(self):
        # docs/CRASH_EVIDENCE.md: an email under an account key takes the
        # earlier email rule, and the colon rule must not consume the
        # placeholder that rule left behind.
        text = "account: user@example.invalid\n"
        redacted, counts = redaction_check.redact_text(text)
        self.assertEqual(redacted, "account: <redacted:email>\n")
        classes = redaction_check.class_counts(counts)
        self.assertEqual(classes["email"], 1)
        self.assertEqual(classes["account-id"], 0)
        self.assertEqual(redaction_check.total(counts), 1)
        self.assertEqual(
            redaction_check.total(redaction_check.residual_counts(redacted)), 0
        )

    def test_whitespace_separator_second_pass_is_byte_identical(self):
        texts = (
            "password: hunter2\n",
            "password = hunter2\r\n",
            "token: abc def\n",
            "account_id: 12345\n",
            "xuid: 2533274812345678\n",
            "gamertag: Some Gamertag\n",
            "api_key: abc\n",
            "secret:\tvalue\n",
            'password: "hunter2"\n',
            "Authorization: none\n",
            "Authorization: Bearer abc1234\n",
            "Authorization: Basic YWJj\n",
            "account: user@example.invalid\n",
        )
        for text in texts:
            with self.subTest(text=text):
                first, _ = redaction_check.redact_text(text)
                second, counts = redaction_check.redact_text(first)
                self.assertEqual(first, second)
                self.assertEqual(redaction_check.total(counts), 0, second)
                self.assertEqual(
                    redaction_check.total(redaction_check.residual_counts(second)), 0, second
                )

    def test_rule_order_puts_secret_before_email_and_account_id(self):
        order = [rule[0] for rule in redaction_check.RULES]
        self.assertLess(order.index("secret-assignment"), order.index("email-address"))
        self.assertLess(order.index("secret-assignment"), order.index("account-id-field"))
        self.assertLess(order.index("bearer-header"), order.index("secret-assignment"))
        for text, class_name in (
            ("secret=user@example.invalid\n", "secret-shaped"),
            ("account_token=abc123\n", "secret-shaped"),
            ("Authorization: Bearer abc1234\n", "bearer-token"),
        ):
            with self.subTest(text=text):
                redacted, counts = redaction_check.redact_text(text)
                self.assertEqual(redaction_check.class_counts(counts)[class_name], 1, redacted)

    def test_residual_scan_flags_a_value_tail(self):
        for text in (
            "gamertag=<redacted:account-id> Gamertag\n",
            "Authorization: <redacted:secret-shaped> abc1234\n",
            "token=<redacted:secret-shaped> abcdefghijklmno\n",
        ):
            with self.subTest(text=text):
                residual = redaction_check.residual_counts(text)
                self.assertGreater(residual.get("value-tail", 0), 0)
                self.assertGreater(redaction_check.total(residual), 0)

    def test_run_exits_1_when_a_matched_value_leaves_a_tail(self):
        original = redaction_check.redact_text

        def leaky(text):
            redacted, counts = original(text)
            return redacted.replace(
                "gamertag=<redacted:account-id>",
                "gamertag=<redacted:account-id> Gamertag",
            ), counts

        with tempfile.TemporaryDirectory() as directory:
            path = os.path.join(directory, "leaky.log")
            with open(path, "w", encoding="utf-8", newline="\n") as handle:
                handle.write("gamertag=Some Gamertag\n")
            redaction_check.redact_text = leaky
            try:
                self.assertEqual(redaction_check.run(path, None, None, 0), 1)
            finally:
                redaction_check.redact_text = original

    def test_benign_frame_log_lines_unchanged(self):
        text = (
            "frame=0 cpu_us=500 gpu_wait_us=0 gpu_us=1200 present_mode=software "
            "pacing_target_us=16667 flags=none\n"
            "# blackwall-frame-log session schema=1 build_id=cl-1234 adapter=Gen9 "
            "resolution=1920x1080 target_fps=60 switches=BLACKWALL_FRAME_LOG=1 "
            "session_start_utc=2026-12-19T00:00:00Z\n"
            "plain_key=ordinary value\n"
        )
        redacted, counts = redaction_check.redact_text(text)
        self.assertEqual(redacted, text)
        self.assertEqual(redaction_check.total(counts), 0)

    def test_prose_words_are_not_headers(self):
        for text in ("Bearer tokens are explained here.\n", "Basic information only.\n"):
            with self.subTest(text=text):
                redacted, counts = redaction_check.redact_text(text)
                self.assertEqual(redacted, text)
                self.assertEqual(redaction_check.total(counts), 0)

    def test_ambiguous_value_under_sensitive_key_is_hidden(self):
        redacted, counts = redaction_check.redact_text("password_hint=plaintext\n")
        self.assertEqual(redacted, "password_hint=<redacted:secret-shaped>\n")
        self.assertEqual(counts["secret-assignment"], 1)

    def test_second_pass_is_identical_and_reports_nothing(self):
        text = read_text(FIXTURE_PATH)
        first, _ = redaction_check.redact_text(text)
        second, counts = redaction_check.redact_text(first)
        self.assertEqual(first, second)
        self.assertEqual(redaction_check.total(counts), 0)

    def test_residual_scan_covers_every_class(self):
        text = read_text(FIXTURE_PATH)
        residual = redaction_check.residual_counts(text)
        self.assertEqual(
            {name for name, count in redaction_check.class_counts(residual).items() if count > 0},
            set(redaction_check.CLASSES),
        )
        redacted, _ = redaction_check.redact_text(text)
        self.assertEqual(
            redaction_check.total(redaction_check.residual_counts(redacted)), 0
        )


class TestFixtureCli(unittest.TestCase):
    def test_cli_redacts_every_class_and_names_the_rule(self):
        with tempfile.TemporaryDirectory() as directory:
            redacted_path = os.path.join(directory, "redacted.log")
            result = run_tool(FIXTURE_PATH, "--redacted-out", redacted_path)
            self.assertEqual(result.returncode, 0, result.stderr)
            summary, hits = parse_report(result.stdout)
            self.assertEqual(summary["classes"], "5")
            self.assertEqual(summary["residual"], "0")
            self.assertEqual(summary["rules_version"], "1")
            self.assertEqual(summary["values"], "10")
            class_hits = {name for name, _, _ in hits}
            self.assertEqual(class_hits, set(redaction_check.CLASSES))
            for _, rule_id, count in hits:
                self.assertIn(rule_id, redaction_check.RULES_BY_ID)
                self.assertGreaterEqual(count, 1)
            redacted = read_text(redacted_path)
            for secret in FIXTURE_SECRETS:
                self.assertNotIn(secret, redacted)
            for class_name in redaction_check.CLASSES:
                self.assertIn(redaction_check.PLACEHOLDERS[class_name], redacted)
            self.assertEqual(
                redaction_check.total(redaction_check.residual_counts(redacted)), 0
            )

    def test_cli_manifest_contract_and_determinism(self):
        with tempfile.TemporaryDirectory() as directory:
            first = os.path.join(directory, "first.json")
            second = os.path.join(directory, "second.json")
            self.assertEqual(run_tool(FIXTURE_PATH, "--manifest-out", first).returncode, 0)
            self.assertEqual(run_tool(FIXTURE_PATH, "--manifest-out", second).returncode, 0)
            first_text = read_text(first)
            self.assertEqual(first_text, read_text(second))
            manifest = json.loads(first_text)
            self.assertEqual(list(manifest)[0], "schema")
            self.assertEqual(manifest["schema"], redaction_check.SCHEMA)
            self.assertEqual(manifest["rules_version"], redaction_check.RULES_VERSION)
            self.assertFalse(manifest["dump_included"])
            self.assertEqual(len(manifest["files"]), 1)
            entry = manifest["files"][0]
            self.assertEqual(entry["name"], "support-bundle-fixture.log")
            self.assertEqual(entry["bytes"], os.path.getsize(FIXTURE_PATH))
            self.assertFalse(entry["truncated"])
            self.assertEqual(list(entry["classes_redacted"]), list(redaction_check.CLASSES))
            self.assertEqual(sum(entry["classes_redacted"].values()), 10)
            self.assertLessEqual(
                os.path.getsize(first), redaction_check.FILE_CAPS["manifest.json"]
            )

    def test_cli_second_pass_over_redacted_output(self):
        with tempfile.TemporaryDirectory() as directory:
            redacted_path = os.path.join(directory, "redacted.log")
            self.assertEqual(
                run_tool(FIXTURE_PATH, "--redacted-out", redacted_path).returncode, 0
            )
            result = run_tool(redacted_path)
            self.assertEqual(result.returncode, 0)
            summary, hits = parse_report(result.stdout)
            self.assertEqual(summary["classes"], "0")
            self.assertEqual(summary["values"], "0")
            self.assertEqual(hits, [])

    def test_cli_whitespace_separator_forms_exit_0_and_redact_twice_equal_once(self):
        source = (
            "password: hunter2\n"
            "Authorization: none\n"
            "account_id: 12345\n"
            "token: abc def\n"
        )
        expected = (
            "password: <redacted:secret-shaped>\n"
            "Authorization: <redacted:secret-shaped>\n"
            "account_id: <redacted:account-id>\n"
            "token: <redacted:secret-shaped>\n"
        )
        with tempfile.TemporaryDirectory() as directory:
            source_path = os.path.join(directory, "source.log")
            once_path = os.path.join(directory, "once.log")
            twice_path = os.path.join(directory, "twice.log")
            with open(source_path, "w", encoding="utf-8", newline="\n") as handle:
                handle.write(source)
            first = run_tool(source_path, "--redacted-out", once_path)
            self.assertEqual(first.returncode, 0, first.stderr)
            summary, hits = parse_report(first.stdout)
            self.assertEqual(summary["classes"], "2")
            self.assertEqual(summary["values"], "4")
            self.assertEqual(summary["residual"], "0")
            self.assertEqual([hit for hit in hits if hit[0].startswith("residual:")], [])
            self.assertEqual(read_text(once_path), expected)
            second = run_tool(once_path, "--redacted-out", twice_path)
            self.assertEqual(second.returncode, 0, second.stderr)
            summary, hits = parse_report(second.stdout)
            self.assertEqual(summary["classes"], "0")
            self.assertEqual(summary["values"], "0")
            self.assertEqual(summary["residual"], "0")
            self.assertEqual(hits, [])
            self.assertEqual(read_text(twice_path), read_text(once_path))

    def test_cli_max_bytes_truncates_and_marks_it(self):
        with tempfile.TemporaryDirectory() as directory:
            redacted_path = os.path.join(directory, "redacted.log")
            manifest_path = os.path.join(directory, "manifest.json")
            result = run_tool(
                FIXTURE_PATH,
                "--max-bytes",
                "200",
                "--redacted-out",
                redacted_path,
                "--manifest-out",
                manifest_path,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            manifest = json.loads(read_text(manifest_path))
            entry = manifest["files"][0]
            self.assertEqual(entry["bytes"], 200)
            self.assertTrue(entry["truncated"])
            self.assertLessEqual(os.path.getsize(redacted_path), 200)

    def test_cli_list_rules_matches_constants(self):
        result = run_tool("--list-rules")
        self.assertEqual(result.returncode, 0)
        output = result.stdout
        for rule in redaction_check.RULES:
            self.assertIn("class=%s rule=%s" % (rule[1], rule[0]), output)
        caps = dict(
            re.findall(r"^file=(\S+) cap-bytes=(\d+)$", output, flags=re.MULTILINE)
        )
        self.assertEqual(
            {name: int(value) for name, value in caps.items()},
            redaction_check.FILE_CAPS,
        )
        self.assertIn("newest-runs=%d" % redaction_check.MAX_RUNS, output)
        self.assertIn("bundle-cap-bytes=%d" % redaction_check.BUNDLE_CAP_BYTES, output)
        self.assertIn(
            "opt-in-dump-cap-bytes=%d" % redaction_check.OPT_IN_DUMP_CAP_BYTES, output
        )
        self.assertIn("opt-in-dump-default=excluded", output)

    def test_cli_usage_errors_exit_2(self):
        self.assertEqual(run_tool().returncode, 2)
        self.assertEqual(
            run_tool(os.path.join(REPO_ROOT, "no-such-redaction-input.log")).returncode, 2
        )
        self.assertEqual(run_tool(FIXTURE_PATH, "--max-bytes", "-1").returncode, 2)

    def test_tracked_files_pass_g1(self):
        files = [
            os.path.join(TOOLS_DIR, "redaction_check.py"),
            os.path.join(TOOLS_DIR, "support_bundle.py"),
            os.path.abspath(__file__),
            FIXTURE_PATH,
            CRASH_DOC,
            FRAME_DOC,
        ]
        self.assertEqual(check_gates.gate_g1_hits(files), [])


class TestDocDrift(unittest.TestCase):
    def setUp(self):
        self.doc = read_text(CRASH_DOC)

    def _section(self, heading, following):
        start = self.doc.index(heading)
        end = self.doc.index(following, start)
        return self.doc[start:end]

    def test_class_table_matches_checker_classes(self):
        section = self._section("### Redaction classes", "### Never collected")
        rows = []
        for line in section.splitlines():
            match = re.match(r"^\| `([a-z-]+)` \|", line)
            if match:
                rows.append(match.group(1))
        self.assertEqual(rows, list(redaction_check.CLASSES))

    def test_rule_ids_in_doc_table_match_checker_rules_in_order(self):
        section = self._section("### Redaction classes", "### Never collected")
        documented = []
        for line in section.splitlines():
            match = re.match(r"^\| `([a-z-]+)` \|.*\| (.*) \| `<redacted:", line)
            if match:
                documented.extend(re.findall(r"`([a-z-]+)`", match.group(2)))
        self.assertEqual(documented, [rule[0] for rule in redaction_check.RULES])
        self.assertEqual(set(documented), set(redaction_check.RULES_BY_ID))

    def test_bundle_layout_caps_match_checker_constants(self):
        section = self._section("### Support bundle layout and caps", "### `blackwall.support-bundle-manifest/1`")
        rows = {}
        for line in section.splitlines():
            match = re.match(r"^\| `([^`]+)` \|.*\| (\d+) \|$", line)
            if match:
                rows[match.group(1)] = int(match.group(2))
        expected = dict(redaction_check.FILE_CAPS)
        expected["minidump.dmp"] = redaction_check.OPT_IN_DUMP_CAP_BYTES
        self.assertEqual(rows, expected)
        flat = re.sub(r"\s+", " ", section)
        self.assertIn("At most %d runs are kept" % redaction_check.MAX_RUNS, flat)
        self.assertIn(str(redaction_check.BUNDLE_CAP_BYTES), flat)
        self.assertIn(str(redaction_check.OPT_IN_DUMP_CAP_BYTES), flat)
        self.assertIn("excluded by default", flat)
        self.assertIn("opt-in", section)
        self.assertIn("no automatic upload", self.doc.lower())
        self.assertIn("nothing in this contract uploads", self.doc.lower())

    def test_manifest_example_matches_schema_constants(self):
        section = self._section("### `blackwall.support-bundle-manifest/1`", "### The optional checker")
        match = re.search(r"```json\n(.*?)\n```", section, flags=re.DOTALL)
        self.assertIsNotNone(match)
        example = json.loads(match.group(1))
        self.assertEqual(list(example)[0], "schema")
        self.assertEqual(example["schema"], redaction_check.SCHEMA)
        self.assertEqual(example["rules_version"], redaction_check.RULES_VERSION)
        self.assertEqual(example["dump_included"], redaction_check.OPT_IN_DUMP_DEFAULT)
        self.assertEqual(
            list(example["files"][0]["classes_redacted"]), list(redaction_check.CLASSES)
        )

    def test_cross_document_links_exist(self):
        frame = read_text(FRAME_DOC)
        self.assertIn(
            "CRASH_EVIDENCE.md#log-redaction-rules-and-the-local-support-bundle-issue-780",
            frame,
        )
        self.assertIn("tools/redaction_check.py", frame)
        self.assertIn("tools/redaction_check.py", self.doc)
        self.assertIn("tests/fixtures/redaction/support-bundle-fixture.log", self.doc)
        self.assertTrue(os.path.isfile(FIXTURE_PATH))
        self.assertTrue(os.path.isfile(os.path.join(TOOLS_DIR, "redaction_check.py")))


BUNDLE_LAYOUT_NAMES = (
    "frame-log.txt",
    "boot-report.json",
    "diagnose.txt",
    "crash-evidence.json",
    "crash-report.log",
)


def synthetic_run(tag, secret=False):
    frame = "# blackwall-frame-log session schema=1 build_id=cl-%s\nframe=0 cpu_us=500\n" % tag
    diagnose = "**Verdict.** ok run=%s\n" % tag
    if secret:
        drive = "X" + ":" + "\\Users\\" + "alice"
        frame += (
            "home=" + drive + "\n"
            "Authorization: Bearer synthetic-bearer-value-12345\n"
            "api_key=synthetic-fixture-key-value\n"
            "mail=player.one@example.invalid\n"
            "xuid=2535410000000001\n"
        )
        diagnose += "token=synthetic-diagnose-token\n"
    return {
        "frame-log.txt": frame,
        "boot-report.json": '{"schema": "blackwall.boot-report/1", "run": "%s"}\n' % tag,
        "diagnose.txt": diagnose,
        "crash-evidence.json": '{"schema": "blackwall.crash-evidence/1", "run": "%s"}\n' % tag,
        "crash-report.log": "context: run %s\n" % tag,
    }


class TestSupportBundleAssembler(unittest.TestCase):
    def _runs_dir(self, directory, tags, secret_tag=None):
        runs = os.path.join(directory, "runs")
        os.makedirs(runs)
        for index, tag in enumerate(tags):
            run_dir = write_tree(
                os.path.join(runs, tag), synthetic_run(tag, secret=(tag == secret_tag))
            )
            stamp = 1000 + index * 10
            for root, _, names in os.walk(run_dir):
                for name in names:
                    os.utime(os.path.join(root, name), (stamp, stamp))
        return runs

    def test_builds_bundle_from_newest_three_runs(self):
        with tempfile.TemporaryDirectory() as directory:
            runs = self._runs_dir(
                directory, ["oldest", "third", "second", "newest"], secret_tag="newest"
            )
            bundle = os.path.join(directory, "bundle")
            result = run_bundle(runs, "--out", bundle)
            self.assertEqual(result.returncode, 0, result.stderr)
            lines = [line for line in result.stdout.splitlines() if line.strip()]
            self.assertEqual(len(lines), 1)
            summary = dict(
                token.split("=", 1) for token in lines[0].split()[1:] if "=" in token
            )
            self.assertEqual(summary["rules_version"], "1")
            self.assertEqual(summary["runs"], "3")
            self.assertEqual(summary["files"], "15")
            self.assertEqual(summary["residual"], "0")
            self.assertEqual(summary["dump"], "excluded")
            manifest_path = os.path.join(bundle, "manifest.json")
            manifest_text = read_text(manifest_path)
            manifest = json.loads(manifest_text)
            self.assertEqual(list(manifest)[0], "schema")
            self.assertEqual(manifest["schema"], redaction_check.SCHEMA)
            self.assertEqual(manifest["rules_version"], redaction_check.RULES_VERSION)
            self.assertFalse(manifest["dump_included"])
            expected = [
                "run-%d/%s" % (index, name)
                for index in (1, 2, 3)
                for name in BUNDLE_LAYOUT_NAMES
            ]
            self.assertEqual([entry["name"] for entry in manifest["files"]], expected)
            self.assertNotIn("run-4", manifest_text)
            for index, tag in ((1, "newest"), (2, "second"), (3, "third")):
                text = read_text(os.path.join(bundle, "run-%d" % index, "frame-log.txt"))
                self.assertIn("cl-" + tag, text)
                self.assertNotIn("cl-oldest", text)
            for entry in manifest["files"]:
                path = os.path.join(bundle, *entry["name"].split("/"))
                self.assertEqual(entry["bytes"], os.path.getsize(path))
                self.assertFalse(entry["truncated"])
                self.assertEqual(list(entry["classes_redacted"]), list(redaction_check.CLASSES))
            self.assertEqual(
                manifest["files"][0]["classes_redacted"],
                {
                    "user-folder": 1,
                    "bearer-token": 1,
                    "secret-shaped": 1,
                    "email": 1,
                    "account-id": 1,
                },
            )
            total = 0
            for root, _, names in os.walk(bundle):
                for name in names:
                    path = os.path.join(root, name)
                    total += os.path.getsize(path)
                    data = read_text(path)
                    for secret in ("exampleuser", "synthetic-bearer-value", "alice", "player.one@example.invalid", "2535410000000001"):
                        self.assertNotIn(secret, data)
            self.assertEqual(summary["bytes"], str(total))
            self.assertLessEqual(total, redaction_check.BUNDLE_CAP_BYTES)
            second = os.path.join(directory, "bundle-second")
            self.assertEqual(run_bundle(runs, "--out", second).returncode, 0)
            self.assertEqual(read_text(os.path.join(second, "manifest.json")), manifest_text)
            for entry in manifest["files"]:
                parts = entry["name"].split("/")
                self.assertEqual(
                    read_text(os.path.join(second, *parts)),
                    read_text(os.path.join(bundle, *parts)),
                )

    def test_oversize_file_is_truncated_at_cap_and_marked(self):
        cap = redaction_check.FILE_CAPS["frame-log.txt"]
        with tempfile.TemporaryDirectory() as directory:
            runs = os.path.join(directory, "runs")
            write_tree(os.path.join(runs, "r"), {
                "frame-log.txt": ("frame=0 cpu_us=500\n" * ((cap // 18) + 4)).encode("utf-8")[: cap + 4096],
                "boot-report.json": '{"schema": "blackwall.boot-report/1"}\n',
            })
            bundle = os.path.join(directory, "bundle")
            result = run_bundle(runs, "--out", bundle)
            self.assertEqual(result.returncode, 0, result.stderr)
            manifest = json.loads(read_text(os.path.join(bundle, "manifest.json")))
            entries = {entry["name"]: entry for entry in manifest["files"]}
            frame = entries["run-1/frame-log.txt"]
            self.assertTrue(frame["truncated"])
            self.assertEqual(frame["bytes"], cap)
            self.assertEqual(
                os.path.getsize(os.path.join(bundle, "run-1", "frame-log.txt")), cap
            )
            self.assertFalse(entries["run-1/boot-report.json"]["truncated"])

    def test_file_that_exceeds_bundle_cap_is_left_out(self):
        with tempfile.TemporaryDirectory() as directory:
            runs = self._runs_dir(directory, ["older", "newer"])
            first = os.path.join(directory, "bundle")
            self.assertEqual(run_bundle(runs, "--out", first).returncode, 0)
            manifest_path = os.path.join(first, "manifest.json")
            manifest = json.loads(read_text(manifest_path))
            total = sum(entry["bytes"] for entry in manifest["files"]) + os.path.getsize(
                manifest_path
            )
            last = manifest["files"][-1]["name"]
            saved = support_bundle.BUNDLE_CAP_BYTES
            support_bundle.BUNDLE_CAP_BYTES = total - 1
            try:
                second = os.path.join(directory, "bundle-capped")
                summary = support_bundle.assemble(runs, second, False)
            finally:
                support_bundle.BUNDLE_CAP_BYTES = saved
            capped = json.loads(read_text(os.path.join(second, "manifest.json")))
            names = [entry["name"] for entry in capped["files"]]
            self.assertNotIn(last, names)
            self.assertEqual(names, [entry["name"] for entry in manifest["files"][:-1]])
            self.assertFalse(os.path.exists(os.path.join(second, *last.split("/"))))
            capped_total = sum(entry["bytes"] for entry in capped["files"]) + os.path.getsize(
                os.path.join(second, "manifest.json")
            )
            self.assertLessEqual(capped_total, total - 1)
            self.assertIn("files=%d" % len(names), summary)

    def test_residual_secret_refuses_bundle(self):
        import io
        from contextlib import redirect_stderr

        with tempfile.TemporaryDirectory() as directory:
            runs = os.path.join(directory, "runs")
            write_tree(os.path.join(runs, "r"), synthetic_run("leaky", secret=True))
            clean = os.path.join(directory, "bundle-clean")
            self.assertEqual(run_bundle(runs, "--out", clean).returncode, 0)
            out = os.path.join(directory, "bundle")
            original = support_bundle.redact_text

            def leaky(text):
                _, counts = original(text)
                return text, counts

            support_bundle.redact_text = leaky
            stderr = io.StringIO()
            try:
                with redirect_stderr(stderr):
                    code = support_bundle.main([runs, "--out", out])
            finally:
                support_bundle.redact_text = original
            self.assertEqual(code, 1)
            self.assertIn("bundle refused", stderr.getvalue())
            self.assertFalse(os.path.exists(out))

    def test_minidump_excluded_by_default_and_with_opt_in(self):
        dump = b"SYNTHETIC-DUMP-DATA-0123456789"
        with tempfile.TemporaryDirectory() as directory:
            files = synthetic_run("dump")
            del files["crash-evidence.json"]
            files["blackwall-crash-evidence-1-100-guest.json"] = '{"old": true}\n'
            files["blackwall-crash-evidence-2-200-unhandled.json"] = '{"newer": true}\n'
            files["dumps/blackwall-minidump-123-456-guest.dmp"] = dump
            run_dir = write_tree(os.path.join(directory, "runs", "r"), files)
            os.utime(os.path.join(run_dir, "blackwall-crash-evidence-1-100-guest.json"), (100, 100))
            os.utime(os.path.join(run_dir, "blackwall-crash-evidence-2-200-unhandled.json"), (200, 200))
            runs = os.path.join(directory, "runs")
            default = os.path.join(directory, "bundle-default")
            result = run_bundle(runs, "--out", default)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("dump=excluded", result.stdout)
            manifest = json.loads(read_text(os.path.join(default, "manifest.json")))
            self.assertFalse(manifest["dump_included"])
            names = [entry["name"] for entry in manifest["files"]]
            self.assertEqual([name for name in names if name.endswith(".dmp")], [])
            self.assertFalse(os.path.exists(os.path.join(default, "run-1", "minidump.dmp")))
            self.assertIn(
                "newer", read_text(os.path.join(default, "run-1", "crash-evidence.json"))
            )
            opted = os.path.join(directory, "bundle-opted")
            result = run_bundle(runs, "--out", opted, "--include-dump")
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("dump=included", result.stdout)
            manifest = json.loads(read_text(os.path.join(opted, "manifest.json")))
            self.assertTrue(manifest["dump_included"])
            entries = {entry["name"]: entry for entry in manifest["files"]}
            self.assertIn("run-1/minidump.dmp", entries)
            self.assertEqual(entries["run-1/minidump.dmp"]["bytes"], len(dump))
            self.assertFalse(entries["run-1/minidump.dmp"]["truncated"])
            self.assertEqual(list(entries["run-1/minidump.dmp"]["classes_redacted"]), list(redaction_check.CLASSES))
            self.assertEqual(sum(entries["run-1/minidump.dmp"]["classes_redacted"].values()), 0)
            with open(os.path.join(opted, "run-1", "minidump.dmp"), "rb") as handle:
                self.assertEqual(handle.read(), dump)

    def test_wer_dump_pattern_included_only_with_opt_in(self):
        dump = b"WER-SYNTHETIC-DUMP-DATA-0123456789"
        with tempfile.TemporaryDirectory() as directory:
            files = synthetic_run("wer")
            files["dumps/blackwall.exe.4242.dmp"] = dump
            write_tree(os.path.join(directory, "runs", "r"), files)
            runs = os.path.join(directory, "runs")
            default = os.path.join(directory, "bundle-default")
            result = run_bundle(runs, "--out", default)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("dump=excluded", result.stdout)
            manifest = json.loads(read_text(os.path.join(default, "manifest.json")))
            self.assertFalse(manifest["dump_included"])
            names = [entry["name"] for entry in manifest["files"]]
            self.assertEqual([name for name in names if name.endswith(".dmp")], [])
            self.assertFalse(os.path.exists(os.path.join(default, "run-1", "minidump.dmp")))
            opted = os.path.join(directory, "bundle-opted")
            result = run_bundle(runs, "--out", opted, "--include-dump")
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("dump=included", result.stdout)
            manifest = json.loads(read_text(os.path.join(opted, "manifest.json")))
            self.assertTrue(manifest["dump_included"])
            entries = {entry["name"]: entry for entry in manifest["files"]}
            self.assertIn("run-1/minidump.dmp", entries)
            self.assertEqual(entries["run-1/minidump.dmp"]["bytes"], len(dump))
            with open(os.path.join(opted, "run-1", "minidump.dmp"), "rb") as handle:
                self.assertEqual(handle.read(), dump)

    def test_newest_dump_pattern_wins(self):
        older = b"OLD-MINIDUMP-DATA"
        newer = b"NEW-WER-DUMP-DATA"
        with tempfile.TemporaryDirectory() as directory:
            files = synthetic_run("both-dumps")
            files["dumps/blackwall-minidump-1-2-guest.dmp"] = older
            files["blackwall.exe.4242.dmp"] = newer
            run_dir = write_tree(os.path.join(directory, "runs", "r"), files)
            os.utime(os.path.join(run_dir, "dumps", "blackwall-minidump-1-2-guest.dmp"), (100, 100))
            os.utime(os.path.join(run_dir, "blackwall.exe.4242.dmp"), (200, 200))
            runs = os.path.join(directory, "runs")
            opted = os.path.join(directory, "bundle-opted")
            result = run_bundle(runs, "--out", opted, "--include-dump")
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("dump=included", result.stdout)
            with open(os.path.join(opted, "run-1", "minidump.dmp"), "rb") as handle:
                self.assertEqual(handle.read(), newer)

    def test_usage_errors_exit_2(self):
        with tempfile.TemporaryDirectory() as directory:
            runs = os.path.join(directory, "runs")
            write_tree(os.path.join(runs, "r"), synthetic_run("one"))
            out = os.path.join(directory, "bundle")
            self.assertEqual(run_bundle("--out", out).returncode, 2)
            self.assertEqual(
                run_bundle(os.path.join(directory, "missing"), "--out", out).returncode, 2
            )
            occupied = write_tree(os.path.join(directory, "occupied"), {"keep.txt": "x"})
            self.assertEqual(run_bundle(runs, "--out", occupied).returncode, 2)
            self.assertTrue(os.path.isfile(os.path.join(occupied, "keep.txt")))
            empty = os.path.join(directory, "empty-runs")
            os.makedirs(empty)
            self.assertEqual(run_bundle(empty, "--out", out).returncode, 2)

    def test_constants_match_checker_contract(self):
        self.assertEqual(support_bundle.SCHEMA, redaction_check.SCHEMA)
        self.assertEqual(support_bundle.RULES_VERSION, redaction_check.RULES_VERSION)
        self.assertEqual(support_bundle.CLASSES, redaction_check.CLASSES)
        self.assertEqual(support_bundle.MAX_RUNS, redaction_check.MAX_RUNS)
        self.assertEqual(support_bundle.FILE_CAPS, redaction_check.FILE_CAPS)
        self.assertEqual(support_bundle.BUNDLE_CAP_BYTES, redaction_check.BUNDLE_CAP_BYTES)
        self.assertEqual(
            support_bundle.OPT_IN_DUMP_CAP_BYTES, redaction_check.OPT_IN_DUMP_CAP_BYTES
        )

    def test_doc_names_command_and_no_upload_statement(self):
        doc = read_text(CRASH_DOC)
        self.assertIn("### The support bundle assembler", doc)
        self.assertIn(
            "python tools/support_bundle.py RUNS_DIR --out BUNDLE_DIR [--include-dump]", doc
        )
        section = doc[doc.index("### The support bundle assembler"):]
        self.assertIn("../tools/support_bundle.py", section)
        self.assertIn("never uploads", section.lower())
        self.assertIn("--include-dump", section)


class TestContentSafety(unittest.TestCase):
    def setUp(self):
        self.fixture = load_content_safety_fixture()
        self.section = self.fixture.synthetic_section()
        self.names = self.fixture.LEGITIMATE_NAMES

    def test_seeded_clean_report_passes(self):
        for seed in (self.fixture.SEED, self.fixture.SEED + 1, self.fixture.SEED + 7):
            with self.subTest(seed=seed):
                section = self.fixture.synthetic_section(seed)
                report = self.fixture.clean_report(seed)
                windows = redaction_check.content_safety_windows(section, self.names)
                self.assertGreater(len(windows), 0)
                findings = redaction_check.content_safety_findings(report, section, self.names)
                self.assertEqual(findings, [])
                self.assertTrue(
                    redaction_check.content_safety_clean(report, section, self.names)
                )
                summary = redaction_check.format_content_safety_report(
                    report, section, self.names
                )
                first = summary.splitlines()[0]
                self.assertEqual(
                    first,
                    "content-safety: window_bytes=8 windows=%d violations=0"
                    % len(windows),
                )

    def test_tampered_reports_fail(self):
        for kind in self.fixture.TAMPER_KINDS:
            with self.subTest(kind=kind):
                report = self.fixture.tampered_report(kind)
                findings = redaction_check.content_safety_findings(
                    report, self.section, self.names
                )
                self.assertGreaterEqual(len(findings), 1)
                self.assertFalse(
                    redaction_check.content_safety_clean(report, self.section, self.names)
                )
                self.assertTrue(
                    any(finding.spelling == "hex" for finding in findings)
                    or kind == "copied-section-string"
                )
                summary = redaction_check.format_content_safety_report(
                    report, self.section, self.names
                )
                self.assertIn("violations=", summary)
                self.assertNotIn("violations=0", summary)

    def test_copied_section_string_is_flagged_raw(self):
        raw = self.fixture.raw_window(self.section)
        report = self.fixture.tampered_report("copied-section-string")
        findings = redaction_check.content_safety_findings(report, self.section, self.names)
        self.assertEqual(len(findings), 1)
        self.assertEqual(findings[0].spelling, "raw")
        self.assertEqual(findings[0].window, raw)
        self.assertEqual(
            report[findings[0].offset:findings[0].offset + len(raw)], raw.decode("ascii")
        )

    def test_hex_spellings_are_flagged_with_case_and_separators(self):
        window = self.fixture.seeded_window(self.section)
        for spelling in self.fixture.hex_spellings(window):
            with self.subTest(spelling=spelling):
                report = self.fixture.clean_report() + "hex_dump=%s\n" % spelling
                findings = redaction_check.content_safety_findings(
                    report, self.section, self.names
                )
                self.assertIn(("hex", window), [(f.spelling, f.window) for f in findings])

    def test_json_field_tamper_is_flagged(self):
        report = self.fixture.tampered_report("json-field")
        document = json.loads(report)
        self.assertIn("leaked_field", document)
        findings = redaction_check.content_safety_findings(report, self.section, self.names)
        self.assertGreaterEqual(len(findings), 1)
        self.assertTrue(all(finding.spelling == "hex" for finding in findings))

    def test_legitimate_name_string_is_exempt_only_when_declared(self):
        name = self.fixture.LEGITIMATE_NAMES[0]
        report = "section=%s\n" % name
        self.assertTrue(
            redaction_check.content_safety_clean(report, self.section, self.names)
        )
        self.assertFalse(redaction_check.content_safety_clean(report, self.section))

    def test_low_entropy_padding_windows_are_exempt(self):
        for byte in redaction_check.CONTENT_SAFETY_PADDING_BYTES:
            with self.subTest(byte=byte):
                hex_padding = " ".join(["%02x" % byte] * 8)
                report = "padding_run=%s\n" % hex_padding
                self.assertTrue(
                    redaction_check.content_safety_clean(report, self.section, self.names)
                )
                self.assertEqual(
                    redaction_check.content_safety_findings(report, self.section),
                    [],
                )

    def test_non_padding_repeated_byte_is_not_exempt(self):
        for byte in (0x41, 0x7A, 0x01):
            with self.subTest(byte=byte):
                section = bytes((byte,)) * 16
                report = "repeated=%s\n" % (("%02x" % byte) * 8)
                self.assertEqual(len(redaction_check.content_safety_windows(section)), 1)
                self.assertFalse(redaction_check.content_safety_clean(report, section))

    def test_short_section_has_no_windows(self):
        self.assertEqual(redaction_check.content_safety_windows(b"1234567"), set())
        self.assertTrue(redaction_check.content_safety_clean("1234567", b"1234567"))

    def test_cli_content_safety_clean_tampered_and_usage_errors(self):
        with tempfile.TemporaryDirectory() as directory:
            section_path = os.path.join(directory, "section.bin")
            with open(section_path, "wb") as handle:
                handle.write(self.section)
            clean_path = os.path.join(directory, "clean.md")
            with open(clean_path, "w", encoding="utf-8", newline="\n") as handle:
                handle.write(self.fixture.clean_report())
            command = [
                "--content-safety",
                clean_path,
                "--section-data",
                section_path,
            ]
            for name in self.names:
                command.extend(["--section-name", name])
            clean = run_tool(*command)
            self.assertEqual(clean.returncode, 0, clean.stderr)
            self.assertIn("violations=0", clean.stdout)
            for kind in self.fixture.TAMPER_KINDS:
                with self.subTest(kind=kind):
                    tampered_path = os.path.join(directory, "%s.md" % kind)
                    with open(tampered_path, "w", encoding="utf-8", newline="\n") as handle:
                        handle.write(self.fixture.tampered_report(kind))
                    result = run_tool(
                        "--content-safety",
                        tampered_path,
                        "--section-data",
                        section_path,
                        "--section-name",
                        self.names[0],
                        "--section-name",
                        self.names[1],
                    )
                    self.assertEqual(result.returncode, 1, result.stderr)
                    self.assertNotIn("violations=0", result.stdout)
                    self.assertIn("violation spelling=", result.stdout)
            self.assertEqual(run_tool("--content-safety", clean_path).returncode, 2)
            self.assertEqual(
                run_tool(
                    "--content-safety",
                    clean_path,
                    "--section-data",
                    os.path.join(directory, "missing.bin"),
                ).returncode,
                2,
            )

    def test_list_rules_names_content_safety_constants(self):
        result = run_tool("--list-rules")
        self.assertEqual(result.returncode, 0)
        self.assertIn(
            "content-safety-window-bytes=%d" % redaction_check.CONTENT_SAFETY_WINDOW_BYTES,
            result.stdout,
        )
        self.assertIn(
            "content-safety-padding-bytes=%s"
            % ",".join("%02x" % byte for byte in redaction_check.CONTENT_SAFETY_PADDING_BYTES),
            result.stdout,
        )

    def test_crash_evidence_doc_carries_the_contract_and_test_line(self):
        doc = read_text(CRASH_DOC)
        flat = re.sub(r"\s+", " ", doc)
        self.assertIn("### The report content-safety checker (issue #1230)", doc)
        self.assertIn(
            "no eight-byte window of supplied section data may appear in a report", flat
        )
        self.assertIn("tests/test_redaction_check.py", doc)
        self.assertIn("TestContentSafety", doc)
        self.assertIn("--content-safety", doc)
        self.assertIn("low-entropy padding", doc)

    def test_content_safety_files_pass_g1(self):
        files = [
            os.path.join(TOOLS_DIR, "redaction_check.py"),
            os.path.abspath(__file__),
            CONTENT_SAFETY_FIXTURE_PATH,
            CRASH_DOC,
        ]
        self.assertEqual(check_gates.gate_g1_hits(files), [])


if __name__ == "__main__":
    unittest.main()
