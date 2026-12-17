// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace blackwall {

// One row of the settings catalog, mirroring a row of docs/ENV_SWITCHES.md.
struct SettingsCatalogRow {
    // The switch name, e.g. "BLACKWALL_ASYNC_SUBMIT".
    std::string name;
    // The value type: bool, enum, uint, bytes, path, hex, string.
    std::string type;
    // The effective default when the variable is unset, as spelled in the doc.
    std::string default_value;
    // Accepted spellings or range, as spelled in the doc.
    std::string accepted;
    // Clamp behaviour: "none" or a description of the clamping applied.
    std::string clamp;
    // Stage applicability: when in the run the switch is consulted.
    std::string stage;
    // Reader site: the file(s) that read the switch.
    std::string reader;
};

// The settings catalog: one row per runner switch listed in docs/ENV_SWITCHES.md,
// in the same order as that table.
class SettingsCatalog {
public:
    // All rows, in docs/ENV_SWITCHES.md order.
    static const std::vector<SettingsCatalogRow>& Rows();

    // The schema tag this catalog is emitted under.
    static constexpr const char* kSchema = "blackwall.settings-catalog/1";

    // Returns true only for the expected settings-catalog schema tag; unknown
    // tags are refused.
    static bool IsKnownSchemaTag(const char* tag);
};

// Renders the catalog as one pretty-printed JSON document under schema
// blackwall.settings-catalog/1, one member per line.
std::string FormatSettingsCatalogJson(const SettingsCatalog& catalog);

}  // namespace blackwall
