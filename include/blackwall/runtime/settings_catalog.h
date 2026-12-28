// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace blackwall {

// One row of the settings catalog, mirroring a row of docs/ENV_SWITCHES.md.
struct SettingsCatalogRow {
    // The switch name, e.g. "BLACKWALL_ASYNC_SUBMIT".
    std::string name;
    // The value type: bool, enum, int, uint, bytes, path, hex, string.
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
std::string FormatSettingsCatalogJson();

// Issue #1201: one runner switch from the settings catalog that is set in the
// process environment, with its value as a short token. A path-valued switch
// carries the token "set" and never the path.
struct ArmedSettingsSwitch {
    std::string name;
    std::string value;
};

// Issue #1201: the armed runner environment switches the settings catalog
// knows, sorted by switch name. `total` is how many catalog switches are set
// in the process environment; `switches` holds at most
// kArmedSettingsSwitchLimit of them, so a bounded list never hides that more
// were set.
inline constexpr size_t kArmedSettingsSwitchLimit = 32;
inline constexpr size_t kArmedSettingsSwitchValueMax = 16;

struct ArmedSettingsSwitches {
    uint64_t total = 0;
    std::vector<ArmedSettingsSwitch> switches;
};

// Collects the catalog switches that are set to a non-empty value in the
// process environment when it is called.
ArmedSettingsSwitches CollectArmedSettingsSwitches();

}  // namespace blackwall
