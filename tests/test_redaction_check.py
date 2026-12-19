#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""Unit and drift tests for tools/redaction_check.py (issue #780).

Standard library only: unittest + tempfile. No tracked file is mutated. The
drive-letter and rooted home-path spellings are built from parts so this test
file carries no path a hygiene gate would flag.
"""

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
CRASH_DOC = os.path.join(DOCS_DIR, "CRASH_EVIDENCE.md")
FRAME_DOC = os.path.join(DOCS_DIR, "FRAME_LOG.md")
SCHEMAS_DOC = os.path.join(DOCS_DIR, "SCHEMAS.md")

sys.path.insert(0, TOOLS_DIR)

import check_gates  # noqa: E402
import redaction_check  # noqa: E402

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


def read_text(path):
    with open(path, "r", encoding="utf-8", newline="") as handle:
        return handle.read().replace("\r\n", "\n")


def run_tool(*args):
    return subprocess.run(
        [sys.executable, os.path.join(TOOLS_DIR, "redaction_check.py")] + list(args),
        capture_output=True,
        text=True,
    )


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


if __name__ == "__main__":
    unittest.main()
