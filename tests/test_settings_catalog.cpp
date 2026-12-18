// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/preflight_doctor.h"
#include "blackwall/runtime/settings_catalog.h"
#include "sx_check.h"

#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace {

struct DocRow {
    std::string name;
    std::string default_value;
    std::string accepted;
    std::string reader;
};

std::string Trim(std::string_view sv) {
    size_t start = 0;
    while (start < sv.size() && std::isspace(static_cast<unsigned char>(sv[start]))) {
        ++start;
    }
    size_t end = sv.size();
    while (end > start && std::isspace(static_cast<unsigned char>(sv[end - 1]))) {
        --end;
    }
    return std::string(sv.substr(start, end - start));
}

std::string ReadFileText(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::vector<std::string> SplitMarkdownRow(std::string_view line) {
    std::string trimmed = Trim(line);
    std::vector<std::string> cols;
    if (trimmed.size() < 2 || trimmed.front() != '|' || trimmed.back() != '|') {
        return cols;
    }
    std::string cur;
    bool in_backticks = false;
    for (size_t i = 1; i + 1 < trimmed.size(); ++i) {
        char ch = trimmed[i];
        if (ch == '`') {
            in_backticks = !in_backticks;
            cur.push_back(ch);
        } else if (ch == '|' && !in_backticks) {
            cols.push_back(Trim(cur));
            cur.clear();
        } else {
            cur.push_back(ch);
        }
    }
    cols.push_back(Trim(cur));
    return cols;
}

std::vector<DocRow> ParseRunnerSwitchesDoc() {
    const std::filesystem::path doc_path =
        std::filesystem::path(BLACKWALL_SOURCE_DIR) / "docs" / "ENV_SWITCHES.md";
    const std::string text = ReadFileText(doc_path);
    SX_REQUIRE(!text.empty());

    const size_t runner_at = text.find("## Runner switches");
    const size_t test_at = text.find("## Test and synthetic-title switches");
    SX_REQUIRE(runner_at != std::string::npos);
    SX_REQUIRE(test_at != std::string::npos && test_at > runner_at);

    const std::string_view section(text.data() + runner_at, test_at - runner_at);
    std::vector<DocRow> rows;
    size_t pos = 0;
    while (pos < section.size()) {
        size_t nl = section.find('\n', pos);
        std::string_view line = (nl == std::string_view::npos)
            ? section.substr(pos)
            : section.substr(pos, nl - pos);
        pos = (nl == std::string_view::npos) ? section.size() : nl + 1;

        std::string trimmed = Trim(line);
        if (trimmed.rfind("| `BLACKWALL_", 0) != 0) continue;

        auto cols = SplitMarkdownRow(trimmed);
        SX_REQUIRE(cols.size() == 4);
        std::string name = cols[0];
        if (name.size() >= 2 && name.front() == '`' && name.back() == '`') {
            name = name.substr(1, name.size() - 2);
        }
        rows.push_back(DocRow{name, cols[1], cols[2], cols[3]});
    }
    return rows;
}

std::string StripBackticks(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char ch : s) {
        if (ch != '`') out.push_back(ch);
    }
    return out;
}

// Minimal strict JSON syntax validator so formatted output is guaranteed parseable.
struct JsonValidator {
    std::string_view s;
    size_t i = 0;

    void SkipWs() {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) {
            ++i;
        }
    }

    bool ParseString() {
        if (i >= s.size() || s[i] != '"') return false;
        ++i;
        while (i < s.size()) {
            unsigned char ch = static_cast<unsigned char>(s[i++]);
            if (ch == '"') return true;
            if (ch < 0x20) return false;
            if (ch == '\\') {
                if (i >= s.size()) return false;
                char esc = s[i++];
                if (esc == '"' || esc == '\\' || esc == '/' || esc == 'b' ||
                    esc == 'f' || esc == 'n' || esc == 'r' || esc == 't') {
                    continue;
                }
                if (esc == 'u') {
                    if (i + 4 > s.size()) return false;
                    for (int k = 0; k < 4; ++k) {
                        if (!std::isxdigit(static_cast<unsigned char>(s[i++]))) return false;
                    }
                    continue;
                }
                return false;
            }
        }
        return false;
    }

    bool ParseNumber() {
        if (i < s.size() && s[i] == '-') ++i;
        if (i >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i]))) return false;
        if (s[i] == '0') {
            ++i;
        } else {
            while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
        }
        if (i < s.size() && s[i] == '.') {
            ++i;
            if (i >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i]))) return false;
            while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
        }
        if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
            ++i;
            if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
            if (i >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i]))) return false;
            while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
        }
        return true;
    }

    bool ParseLiteral(std::string_view lit) {
        if (s.substr(i, lit.size()) != lit) return false;
        i += lit.size();
        return true;
    }

    bool ParseValue() {
        SkipWs();
        if (i >= s.size()) return false;
        char ch = s[i];
        if (ch == '"') return ParseString();
        if (ch == '{') return ParseObject();
        if (ch == '[') return ParseArray();
        if (ch == 't') return ParseLiteral("true");
        if (ch == 'f') return ParseLiteral("false");
        if (ch == 'n') return ParseLiteral("null");
        if (ch == '-' || std::isdigit(static_cast<unsigned char>(ch))) return ParseNumber();
        return false;
    }

    bool ParseArray() {
        if (i >= s.size() || s[i] != '[') return false;
        ++i;
        SkipWs();
        if (i < s.size() && s[i] == ']') {
            ++i;
            return true;
        }
        while (true) {
            if (!ParseValue()) return false;
            SkipWs();
            if (i < s.size() && s[i] == ',') {
                ++i;
                continue;
            }
            if (i < s.size() && s[i] == ']') {
                ++i;
                return true;
            }
            return false;
        }
    }

    bool ParseObject() {
        if (i >= s.size() || s[i] != '{') return false;
        ++i;
        SkipWs();
        if (i < s.size() && s[i] == '}') {
            ++i;
            return true;
        }
        while (true) {
            SkipWs();
            if (!ParseString()) return false;
            SkipWs();
            if (i >= s.size() || s[i] != ':') return false;
            ++i;
            if (!ParseValue()) return false;
            SkipWs();
            if (i < s.size() && s[i] == ',') {
                ++i;
                continue;
            }
            if (i < s.size() && s[i] == '}') {
                ++i;
                return true;
            }
            return false;
        }
    }

    bool Validate() {
        if (!ParseValue()) return false;
        SkipWs();
        return i == s.size();
    }
};

bool IsValidType(std::string_view type) {
    return type == "bool" || type == "enum" || type == "int" ||
           type == "uint" || type == "bytes" || type == "path" ||
           type == "hex" || type == "string";
}

bool HasBacktick(std::string_view s) {
    return s.find('`') != std::string_view::npos;
}

bool IsValidBoolDefault(std::string_view dflt) {
    return dflt.rfind("on", 0) == 0 || dflt.rfind("off", 0) == 0 ||
           dflt.rfind("unset", 0) == 0 || dflt.rfind("0", 0) == 0;
}

bool ValidateCatalogAgainstDoc(
    const std::vector<blackwall::SettingsCatalogRow>& catalog_rows,
    const std::vector<DocRow>& doc_rows,
    std::string* error) {
    if (doc_rows.empty()) {
        if (error) *error = "doc_rows is empty";
        return false;
    }
    if (catalog_rows.size() != doc_rows.size()) {
        if (error) *error = "row count mismatch";
        return false;
    }

    std::set<std::string> seen_names;
    for (size_t i = 0; i < doc_rows.size(); ++i) {
        const auto& d = doc_rows[i];
        const auto& c = catalog_rows[i];
        if (!seen_names.insert(d.name).second) {
            if (error) *error = "duplicate switch name: " + d.name;
            return false;
        }
        if (c.name != d.name) {
            if (error) *error = "name mismatch at index " + std::to_string(i);
            return false;
        }
        if (HasBacktick(c.name) || HasBacktick(c.type) || HasBacktick(c.default_value) ||
            HasBacktick(c.accepted) || HasBacktick(c.clamp) || HasBacktick(c.stage) ||
            HasBacktick(c.reader)) {
            if (error) *error = "raw markdown backtick in row: " + c.name;
            return false;
        }
        if (c.default_value != StripBackticks(d.default_value)) {
            if (error) *error = "default mismatch for " + c.name;
            return false;
        }
        if (c.accepted != StripBackticks(d.accepted)) {
            if (error) *error = "accepted mismatch for " + c.name;
            return false;
        }
        if (c.reader != StripBackticks(d.reader)) {
            if (error) *error = "reader mismatch for " + c.name;
            return false;
        }
        if (!IsValidType(c.type)) {
            if (error) *error = "invalid type '" + c.type + "' for " + c.name;
            return false;
        }
        if (c.clamp.empty() || c.clamp == "clamped") {
            if (error) *error = "missing or unbounded clamp for " + c.name;
            return false;
        }
        if (c.stage.empty()) {
            if (error) *error = "empty stage for " + c.name;
            return false;
        }
        if (c.type == "bool" && !IsValidBoolDefault(c.default_value)) {
            if (error) *error = "bool row has non-bool default for " + c.name;
            return false;
        }
    }
    return true;
}

void TestCatalogMatchesEnvSwitchesDoc() {
    const std::vector<DocRow> doc_rows = ParseRunnerSwitchesDoc();
    const std::vector<blackwall::SettingsCatalogRow>& catalog_rows =
        blackwall::SettingsCatalog::Rows();

    std::string error;
    const bool ok = ValidateCatalogAgainstDoc(catalog_rows, doc_rows, &error);
    if (!ok) {
        std::fprintf(stderr, "Catalog validation failed: %s\n", error.c_str());
    }
    SX_REQUIRE(ok);
}

void TestTypeAndClampConsistency() {
    const std::vector<blackwall::SettingsCatalogRow>& rows =
        blackwall::SettingsCatalog::Rows();
    SX_REQUIRE(!rows.empty());
    for (const auto& r : rows) {
        SX_REQUIRE(IsValidType(r.type));
        SX_REQUIRE(!r.clamp.empty());
        SX_REQUIRE(r.clamp != "clamped");
        SX_REQUIRE(!r.stage.empty());
        SX_REQUIRE(!HasBacktick(r.default_value));
        SX_REQUIRE(!HasBacktick(r.accepted));
        SX_REQUIRE(!HasBacktick(r.reader));
        if (r.type == "bool") {
            SX_REQUIRE(IsValidBoolDefault(r.default_value));
        }
    }
}

void TestSettingsCatalogJsonFormat() {
    const std::string json = blackwall::FormatSettingsCatalogJson();

    JsonValidator validator{json};
    SX_REQUIRE(validator.Validate());

    SX_REQUIRE(json.find("\"schema\": \"blackwall.settings-catalog/1\"") != std::string::npos);
    SX_REQUIRE(json.find("\"rows\": [") != std::string::npos);
    for (const auto& row : blackwall::SettingsCatalog::Rows()) {
        SX_REQUIRE(json.find("\"name\": \"" + row.name + "\"") != std::string::npos);
    }
}

void TestDoctorSchemaAndTagValidation() {
    blackwall::PreflightDoctorReport report{};
    const std::string json = blackwall::FormatPreflightDoctorReportJson(report);

    JsonValidator validator{json};
    SX_REQUIRE(validator.Validate());
    SX_REQUIRE(json.find("\"schema\": \"blackwall.doctor/1\"") != std::string::npos);

    SX_REQUIRE(blackwall::SettingsCatalog::IsKnownSchemaTag("blackwall.settings-catalog/1"));
    SX_REQUIRE(!blackwall::SettingsCatalog::IsKnownSchemaTag(nullptr));
    SX_REQUIRE(!blackwall::SettingsCatalog::IsKnownSchemaTag(""));
    SX_REQUIRE(!blackwall::SettingsCatalog::IsKnownSchemaTag("blackwall.settings-catalog/0"));
    SX_REQUIRE(!blackwall::SettingsCatalog::IsKnownSchemaTag("blackwall.settings-catalog/2"));
    SX_REQUIRE(!blackwall::SettingsCatalog::IsKnownSchemaTag("blackwall.doctor/1"));
    SX_REQUIRE(!blackwall::SettingsCatalog::IsKnownSchemaTag("unknown"));

    SX_REQUIRE(blackwall::IsKnownPreflightDoctorSchemaTag("blackwall.doctor/1"));
    SX_REQUIRE(!blackwall::IsKnownPreflightDoctorSchemaTag(nullptr));
    SX_REQUIRE(!blackwall::IsKnownPreflightDoctorSchemaTag(""));
    SX_REQUIRE(!blackwall::IsKnownPreflightDoctorSchemaTag("blackwall.doctor/2"));
    SX_REQUIRE(!blackwall::IsKnownPreflightDoctorSchemaTag("blackwall.settings-catalog/1"));
    SX_REQUIRE(!blackwall::IsKnownPreflightDoctorSchemaTag("unknown"));
}

void TestCatalogDriftFailsWhenMismatched() {
    const std::vector<DocRow> doc_rows = ParseRunnerSwitchesDoc();
    const std::vector<blackwall::SettingsCatalogRow>& catalog_rows =
        blackwall::SettingsCatalog::Rows();
    std::string error;
    SX_REQUIRE(ValidateCatalogAgainstDoc(catalog_rows, doc_rows, &error));

    // Mutate default_value -> must fail drift detection.
    {
        auto mutated = catalog_rows;
        mutated[0].default_value = "__deliberate_mismatch__";
        SX_REQUIRE(!ValidateCatalogAgainstDoc(mutated, doc_rows, &error));
        SX_REQUIRE(error.find("default mismatch") != std::string::npos);
    }
    // Drop a row -> must fail count check.
    {
        auto truncated = catalog_rows;
        truncated.pop_back();
        SX_REQUIRE(!ValidateCatalogAgainstDoc(truncated, doc_rows, &error));
    }
    // Bare "clamped" without bounds -> must fail clamp check.
    {
        auto bad_clamp = catalog_rows;
        bad_clamp[0].clamp = "clamped";
        SX_REQUIRE(!ValidateCatalogAgainstDoc(bad_clamp, doc_rows, &error));
    }
    // Raw backtick -> must fail hygiene check.
    {
        auto with_backtick = catalog_rows;
        with_backtick[0].reader = "`" + with_backtick[0].reader + "`";
        SX_REQUIRE(!ValidateCatalogAgainstDoc(with_backtick, doc_rows, &error));
    }
}

struct ProcessOutput {
    int exit_code = -1;
    std::string stdout_text;
};

ProcessOutput RunCliCommand(const std::string& args) {
    ProcessOutput res;
    const std::string cmd = "\"" + std::string(BLACKWALL_CLI_PATH) + "\" " + args;
#ifdef _WIN32
    FILE* pipe = _popen(cmd.c_str(), "rb");
#else
    FILE* pipe = popen(cmd.c_str(), "r");
#endif
    if (!pipe) return res;
    char buf[4096];
    while (size_t n = std::fread(buf, 1, sizeof(buf), pipe)) {
        res.stdout_text.append(buf, n);
    }
#ifdef _WIN32
    res.exit_code = _pclose(pipe);
#else
    res.exit_code = pclose(pipe);
#endif
    std::string normalized;
    normalized.reserve(res.stdout_text.size());
    for (size_t i = 0; i < res.stdout_text.size(); ++i) {
        if (res.stdout_text[i] == '\r' && i + 1 < res.stdout_text.size() &&
            res.stdout_text[i + 1] == '\n') {
            continue;
        }
        normalized.push_back(res.stdout_text[i]);
    }
    res.stdout_text = std::move(normalized);
    return res;
}

void TestCliDispatchOutputs() {
    // 1) blackwall settings-catalog -> exit 0, valid JSON, matches FormatSettingsCatalogJson()
    const ProcessOutput catalog_proc = RunCliCommand("settings-catalog");
    SX_REQUIRE(catalog_proc.exit_code == 0);
    JsonValidator catalog_validator{catalog_proc.stdout_text};
    SX_REQUIRE(catalog_validator.Validate());
    SX_REQUIRE(catalog_proc.stdout_text.find("\"schema\": \"blackwall.settings-catalog/1\"") !=
               std::string::npos);
    SX_REQUIRE(catalog_proc.stdout_text == blackwall::FormatSettingsCatalogJson());

    // 2) blackwall settings-catalog --unexpected -> exit 2
    const ProcessOutput bad_catalog_proc = RunCliCommand("settings-catalog --unexpected");
    SX_REQUIRE(bad_catalog_proc.exit_code != 0);

    // 3) blackwall --doctor --json -> exit 0 or 1, valid JSON, schema first member
    const ProcessOutput doctor_proc = RunCliCommand("--doctor --json");
    SX_REQUIRE(doctor_proc.exit_code == 0 || doctor_proc.exit_code == 1);
    JsonValidator doctor_validator{doctor_proc.stdout_text};
    SX_REQUIRE(doctor_validator.Validate());
    const size_t schema_pos = doctor_proc.stdout_text.find("\"schema\": \"blackwall.doctor/1\"");
    SX_REQUIRE(schema_pos != std::string::npos);
    SX_REQUIRE(schema_pos < doctor_proc.stdout_text.find("\"gpu\""));
}

}  // namespace

int main() {
    TestCatalogMatchesEnvSwitchesDoc();
    TestTypeAndClampConsistency();
    TestCatalogDriftFailsWhenMismatched();
    TestSettingsCatalogJsonFormat();
    TestDoctorSchemaAndTagValidation();
    TestCliDispatchOutputs();
    return 0;
}
