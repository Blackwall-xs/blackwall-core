// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/preflight_doctor.h"
#include "blackwall/runtime/settings_catalog.h"
#include "sx_check.h"

#include <cctype>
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
    return type == "bool" || type == "enum" || type == "uint" ||
           type == "bytes" || type == "path" || type == "hex" ||
           type == "string";
}

void TestCatalogMatchesEnvSwitchesDoc() {
    const std::vector<DocRow> doc_rows = ParseRunnerSwitchesDoc();
    const std::vector<blackwall::SettingsCatalogRow>& catalog_rows =
        blackwall::SettingsCatalog::Rows();

    SX_REQUIRE(!doc_rows.empty());
    SX_REQUIRE(catalog_rows.size() == doc_rows.size());

    std::set<std::string> seen_names;
    for (size_t i = 0; i < doc_rows.size(); ++i) {
        const auto& d = doc_rows[i];
        const auto& c = catalog_rows[i];
        SX_REQUIRE(seen_names.insert(d.name).second);
        SX_REQUIRE(c.name == d.name);
        SX_REQUIRE(c.default_value == d.default_value);
        SX_REQUIRE(c.accepted == d.accepted);
        SX_REQUIRE(c.reader == d.reader);
        SX_REQUIRE(IsValidType(c.type));
        SX_REQUIRE(!c.clamp.empty());
        SX_REQUIRE(!c.stage.empty());
    }
}

void TestSettingsCatalogJsonFormat() {
    blackwall::SettingsCatalog catalog;
    const std::string json = blackwall::FormatSettingsCatalogJson(catalog);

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

}  // namespace

int main() {
    TestCatalogMatchesEnvSwitchesDoc();
    TestSettingsCatalogJsonFormat();
    TestDoctorSchemaAndTagValidation();
    return 0;
}
