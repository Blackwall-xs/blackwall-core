// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// M141: per-title runtime profiles. An optional, user-supplied
// `profiles/<title_id>.json` applies safe runtime knobs without any
// title-specific code in blackwall-core. CLI flags and environment variables
// take precedence over profile values, which take precedence over compiled-in
// defaults. No bundled game profiles, no title names, no personal paths.

#include "blackwall/runtime/title_profile.h"

#include "blackwall/runtime/virtual_drive.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace blackwall {

namespace {

// A minimal, dependency-free JSON parser sufficient for the profile schema:
// an object of string scalars, booleans and integers. Everything else is
// rejected. No heap scanner, no recursive descent beyond one level, no
// dependencies outside the standard library.

struct JsonToken {
    enum class Type : uint8_t { BraceOpen, BraceClose, Colon, Comma, String, True, False, Number, Null, Eof, Error };
    Type type = Type::Error;
    std::string text;
    size_t line = 1;
};

class JsonLexer {
public:
    explicit JsonLexer(std::string_view input) : input_(input), pos_(0), line_(1) {}

    JsonToken Next() {
        SkipWhitespace();
        if (pos_ >= input_.size()) {
            return {JsonToken::Type::Eof, {}, line_};
        }
        const char c = input_[pos_];
        if (c == '{') { ++pos_; return {JsonToken::Type::BraceOpen, "{", line_}; }
        if (c == '}') { ++pos_; return {JsonToken::Type::BraceClose, "}", line_}; }
        if (c == ':') { ++pos_; return {JsonToken::Type::Colon, ":", line_}; }
        if (c == ',') { ++pos_; return {JsonToken::Type::Comma, ",", line_}; }
        if (c == '"') return ReadString();
        if (c == 't' || c == 'f') return ReadKeyword();
        if (c == '-' || (c >= '0' && c <= '9')) return ReadNumber();
        return {JsonToken::Type::Error, std::string(1, c), line_};
    }

private:
    void SkipWhitespace() {
        while (pos_ < input_.size()) {
            const char c = input_[pos_];
            if (c == ' ' || c == '\t' || c == '\r') { ++pos_; continue; }
            if (c == '\n') { ++pos_; ++line_; continue; }
            break;
        }
    }

    JsonToken ReadString() {
        ++pos_;  // opening quote
        std::string out;
        while (pos_ < input_.size()) {
            const char c = input_[pos_++];
            if (c == '"') return {JsonToken::Type::String, std::move(out), line_};
            if (c == '\\') {
                if (pos_ >= input_.size()) break;
                const char e = input_[pos_++];
                switch (e) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    default: out.push_back(e); break;
                }
                continue;
            }
            out.push_back(c);
        }
        return {JsonToken::Type::Error, "unterminated string", line_};
    }

    JsonToken ReadKeyword() {
        size_t start = pos_;
        while (pos_ < input_.size() && std::isalpha(static_cast<unsigned char>(input_[pos_]))) ++pos_;
        const std::string word = std::string(input_.substr(start, pos_ - start));
        if (word == "true") return {JsonToken::Type::True, word, line_};
        if (word == "false") return {JsonToken::Type::False, word, line_};
        if (word == "null") return {JsonToken::Type::Null, word, line_};
        return {JsonToken::Type::Error, word, line_};
    }

    JsonToken ReadNumber() {
        size_t start = pos_;
        if (pos_ < input_.size() && input_[pos_] == '-') ++pos_;
        while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') ++pos_;
        if (pos_ < input_.size() && input_[pos_] == '.') {
            ++pos_;
            while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') ++pos_;
        }
        return {JsonToken::Type::Number, std::string(input_.substr(start, pos_ - start)), line_};
    }

    std::string_view input_;
    size_t pos_ = 0;
    size_t line_ = 1;
};

std::string TrimCopy(std::string s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    return s.substr(start, end - start);
}

// Title-id-safe filename characters. A title ID like "74B7FFFC" maps to
// `profiles/74B7FFFC.json`; anything else is rejected rather than building a
// path the user did not ask for.
bool TitleIdSafeForFilename(std::string_view id) {
    if (id.empty() || id.size() > 64) return false;
    for (const char c : id) {
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_')) return false;
    }
    return true;
}

bool ParseBool(const std::string& text, bool& out) {
    std::string lower = text;
    for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (lower == "true" || lower == "1") { out = true; return true; }
    if (lower == "false" || lower == "0") { out = false; return true; }
    return false;
}

bool ParseInt(const std::string& text, int32_t& out) {
    char* end = nullptr;
    const long value = std::strtol(text.c_str(), &end, 10);
    if (end == text.c_str() || *end != '\0') return false;
    if (value < INT32_MIN || value > INT32_MAX) return false;
    out = static_cast<int32_t>(value);
    return true;
}

bool ParseEnvironmentBool(const char* text, bool& out) {
    if (text == nullptr || *text == '\0') return false;
    std::string lower(text);
    for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (lower == "1" || lower == "true" || lower == "on" || lower == "yes") {
        out = true;
        return true;
    }
    if (lower == "0" || lower == "false" || lower == "off" || lower == "no") {
        out = false;
        return true;
    }
    return false;
}

bool ResolveModeFlag(const std::optional<bool>& explicit_value, bool default_value,
                     const std::optional<bool>& profile_value, const char* env_name) {
    if (explicit_value.has_value()) return *explicit_value;
    bool env_value = false;
    if (ParseEnvironmentBool(std::getenv(env_name), env_value)) return env_value;
    if (profile_value.has_value()) return *profile_value;
    return default_value;
}

// Issues #750 and #940: the class B profile keys, in the runner table order
// of docs/ENV_SWITCHES.md. One table feeds the parser, the publisher and the
// public key list, so the three cannot drift apart. The drift test in
// tests/test_title_profile.cpp enumerates the boolean exact-1 switches from
// the switch table and the settings catalog and fails when one of them has
// neither a binding in this table nor an explicit exemption.
struct ClassBProfileBinding {
    const char* profile_key;
    const char* env_switch;
    std::optional<bool> TitleProfile::*member;
};

constexpr ClassBProfileBinding kClassBProfileBindings[] = {
    {"capture_frames", "BLACKWALL_CAPTURE_FRAMES", &TitleProfile::capture_frames},
    {"d3d12x_extended_slots", "BLACKWALL_D3D12X_EXTENDED_SLOTS", &TitleProfile::d3d12x_extended_slots},
    {"d3d12x_format_parity", "BLACKWALL_D3D12X_FORMAT_PARITY", &TitleProfile::d3d12x_format_parity},
    {"d3d12x_translate", "BLACKWALL_D3D12X_TRANSLATE", &TitleProfile::d3d12x_translate},
    {"deferred_cmd_lists", "BLACKWALL_DEFERRED_CMD_LISTS", &TitleProfile::deferred_cmd_lists},
    {"deferred_release_queue", "BLACKWALL_DEFERRED_RELEASE_QUEUE", &TitleProfile::deferred_release_queue},
    {"descriptor_mirror", "BLACKWALL_DESCRIPTOR_MIRROR", &TitleProfile::descriptor_mirror},
    {"frame_log_gpu_us", "BLACKWALL_FRAME_LOG_GPU_US", &TitleProfile::frame_log_gpu_us},
    {"gpu_state_shadow", "BLACKWALL_GPU_STATE_SHADOW", &TitleProfile::gpu_state_shadow},
    {"hud", "BLACKWALL_HUD", &TitleProfile::hud},
    {"input_device_slots", "BLACKWALL_INPUT_DEVICE_SLOTS", &TitleProfile::input_device_slots},
    {"memory_wait_watcher", "BLACKWALL_MEMORY_WAIT_WATCHER", &TitleProfile::memory_wait_watcher},
    {"mip_residency_guard", "BLACKWALL_MIP_RESIDENCY_GUARD", &TitleProfile::mip_residency_guard},
    {"net_host_sockets", "BLACKWALL_NET_HOST_SOCKETS", &TitleProfile::net_host_sockets},
    {"pipeline_faulted_list", "BLACKWALL_PIPELINE_FAULTED_LIST", &TitleProfile::pipeline_faulted_list},
    {"pso_evict", "BLACKWALL_PSO_EVICT", &TitleProfile::pso_evict},
    {"residency_priority_policy", "BLACKWALL_RESIDENCY_PRIORITY_POLICY", &TitleProfile::residency_priority_policy},
    {"shader_heap_ceiling", "BLACKWALL_SHADER_HEAP_CEILING", &TitleProfile::shader_heap_ceiling},
    {"spill_arena", "BLACKWALL_SPILL_ARENA", &TitleProfile::spill_arena},
    {"split_submissions", "BLACKWALL_SPLIT_SUBMISSIONS", &TitleProfile::split_submissions},
    {"thread_placement", "BLACKWALL_THREAD_PLACEMENT", &TitleProfile::thread_placement},
    {"trim_spare_heap", "BLACKWALL_TRIM_SPARE_HEAP", &TitleProfile::trim_spare_heap},
    {"vram_slabs", "BLACKWALL_VRAM_SLABS", &TitleProfile::vram_slabs},
    {"xmem_filebacked", "BLACKWALL_XMEM_FILEBACKED", &TitleProfile::xmem_filebacked},
    {"xmem_open_heap", "BLACKWALL_XMEM_OPEN_HEAP", &TitleProfile::xmem_open_heap},
    {"xmem_veh_watch", "BLACKWALL_XMEM_VEH_WATCH", &TitleProfile::xmem_veh_watch},
};

// Applies one key of the version 1 schema. An unknown key is refused by name;
// a value of the wrong shape is refused by key.
Status ApplyField(const std::string& key, const std::string& value, TitleProfile& profile) {
    auto invalid = [&key]() {
        return Status::Error(StatusCode::ParseError,
                             "invalid title profile value for key '" + key + "'");
    };
    if (key == "prefer_warp") {
        bool parsed = false;
        if (!ParseBool(value, parsed)) return invalid();
        profile.prefer_warp = parsed;
        return Status::Ok();
    }
    if (key == "gpu_backend") { profile.gpu_backend = value; return Status::Ok(); }
    if (key == "shader_override_dir") { profile.shader_override_dir = value; return Status::Ok(); }
    if (key == "cache_dir") { profile.cache_dir = value; return Status::Ok(); }
    if (key == "skip_bink") {
        bool parsed = false;
        if (!ParseBool(value, parsed)) return invalid();
        profile.skip_bink = parsed;
        return Status::Ok();
    }
    if (key == "frame_rate") {
        int32_t parsed = 0;
        if (!ParseInt(value, parsed)) return invalid();
        profile.frame_rate = parsed;
        return Status::Ok();
    }
    if (key == "hdr10") {
        bool parsed = false;
        if (!ParseBool(value, parsed)) return invalid();
        profile.hdr10 = parsed;
        return Status::Ok();
    }
    if (key == "present_vsync") {
        bool parsed = false;
        if (!ParseBool(value, parsed)) return invalid();
        profile.present_vsync = parsed;
        return Status::Ok();
    }
    if (key == "in_process") {
        bool parsed = false;
        if (!ParseBool(value, parsed)) return invalid();
        profile.in_process = parsed;
        return Status::Ok();
    }
    if (key == "import_routing") {
        bool parsed = false;
        if (!ParseBool(value, parsed)) return invalid();
        profile.import_routing = parsed;
        return Status::Ok();
    }
    if (key == "tls_slot0_redirect") {
        bool parsed = false;
        if (!ParseBool(value, parsed)) return invalid();
        profile.tls_slot0_redirect = parsed;
        return Status::Ok();
    }
    if (key == "headless") {
        bool parsed = false;
        if (!ParseBool(value, parsed)) return invalid();
        profile.headless = parsed;
        return Status::Ok();
    }
    if (key == "guest_cpu_topology") {
        profile.guest_cpu_topology = value;
        return Status::Ok();
    }
    if (key == "package_drive") {
        const char letter = vfs::ParsePackageDriveLetter(value);
        if (letter == 0) return invalid();
        profile.package_drive = letter;
        return Status::Ok();
    }
    if (key == "require_drive") {
        bool parsed = false;
        if (!ParseBool(value, parsed)) return invalid();
        profile.require_drive = parsed;
        return Status::Ok();
    }
    if (key == "safe_mode") {
        bool parsed = false;
        if (!ParseBool(value, parsed)) return invalid();
        profile.safe_mode = parsed;
        return Status::Ok();
    }
    for (const ClassBProfileBinding& binding : kClassBProfileBindings) {
        if (key == binding.profile_key) {
            bool parsed = false;
            if (!ParseBool(value, parsed)) return invalid();
            profile.*(binding.member) = parsed;
            return Status::Ok();
        }
    }
    return Status::Error(StatusCode::ParseError, "unknown title profile key '" + key + "'");
}

Status ParseProfileObject(std::string_view json, TitleProfile& profile) {
    JsonLexer lexer(json);
    JsonToken tok = lexer.Next();
    if (tok.type != JsonToken::Type::BraceOpen) {
        return Status::Error(StatusCode::ParseError, "profile JSON must be an object");
    }
    struct Entry {
        std::string key;
        std::string value;
        bool is_number = false;
    };
    std::vector<Entry> entries;
    tok = lexer.Next();
    if (tok.type == JsonToken::Type::BraceClose) {
        profile.schema_version = kTitleProfileMinVersion;
        return Status::Ok();  // {}
    }
    bool closed = false;
    while (true) {
        if (tok.type != JsonToken::Type::String) {
            return Status::Error(StatusCode::ParseError, "malformed profile object");
        }
        const std::string key = tok.text;
        tok = lexer.Next();
        if (tok.type != JsonToken::Type::Colon) {
            return Status::Error(StatusCode::ParseError, "expected ':' after profile key '" + key + "'");
        }
        tok = lexer.Next();
        Entry entry;
        entry.key = key;
        switch (tok.type) {
            case JsonToken::Type::String: entry.value = tok.text; break;
            case JsonToken::Type::True: entry.value = "true"; break;
            case JsonToken::Type::False: entry.value = "false"; break;
            case JsonToken::Type::Number: entry.value = tok.text; entry.is_number = true; break;
            default:
                return Status::Error(StatusCode::ParseError,
                                     "unsupported JSON value for profile key '" + key + "'");
        }
        entries.push_back(std::move(entry));
        tok = lexer.Next();
        if (tok.type == JsonToken::Type::Comma) {
            tok = lexer.Next();
            continue;
        }
        if (tok.type == JsonToken::Type::BraceClose) {
            closed = true;
            break;
        }
        return Status::Error(StatusCode::ParseError, "expected ',' or '}' in profile object");
    }
    if (!closed) {
        return Status::Error(StatusCode::ParseError, "malformed profile object");
    }

    // Issue #588: the schema version is read first. An absent version key is
    // the legacy schema 0; version 1 is current; both are validated against
    // the version 1 key set below and anything else is refused by value.
    int version = kTitleProfileMinVersion;
    bool saw_version = false;
    for (const Entry& entry : entries) {
        if (entry.key != "version") continue;
        if (saw_version) {
            return Status::Error(StatusCode::ParseError, "duplicate title profile key 'version'");
        }
        saw_version = true;
        if (!entry.is_number) {
            return Status::Error(StatusCode::ParseError,
                                 "title profile version must be a JSON number, got '" +
                                     entry.value + "'");
        }
        int32_t parsed = 0;
        if (!ParseInt(entry.value, parsed)) {
            return Status::Error(StatusCode::ParseError,
                                 "title profile version must be a plain integer, got '" +
                                     entry.value + "'");
        }
        if (parsed < kTitleProfileMinVersion || parsed > kTitleProfileVersion) {
            return Status::Error(StatusCode::ParseError,
                                 "unsupported title profile version " + entry.value +
                                     " (supported: " + std::to_string(kTitleProfileMinVersion) +
                                     " to " + std::to_string(kTitleProfileVersion) + ")");
        }
        version = parsed;
    }
    profile.schema_version = version;

    std::vector<std::string> seen_keys;
    for (const Entry& entry : entries) {
        if (entry.key == "version") continue;
        bool duplicate = false;
        for (const std::string& seen : seen_keys) {
            if (seen == entry.key) { duplicate = true; break; }
        }
        if (duplicate) {
            return Status::Error(StatusCode::ParseError,
                                 "duplicate title profile key '" + entry.key + "'");
        }
        seen_keys.push_back(entry.key);
        const Status applied = ApplyField(entry.key, entry.value, profile);
        if (!applied.ok()) return applied;
    }
    return Status::Ok();
}

}  // namespace

const std::vector<ClassBProfileKey>& ClassBProfileKeys() {
    static const std::vector<ClassBProfileKey> kKeys = [] {
        std::vector<ClassBProfileKey> keys;
        keys.reserve(sizeof(kClassBProfileBindings) / sizeof(kClassBProfileBindings[0]));
        for (const ClassBProfileBinding& binding : kClassBProfileBindings) {
            keys.push_back({binding.profile_key, binding.env_switch});
        }
        return keys;
    }();
    return kKeys;
}

bool ResolveClassBSwitch(const std::optional<bool>& explicit_value,
                         const std::optional<bool>& profile_value,
                         const char* env_name, bool default_value) {
    return ResolveModeFlag(explicit_value, default_value, profile_value, env_name);
}

Status LoadTitleProfile(const std::string& path, TitleProfile& out, bool* loaded) {
    if (loaded != nullptr) *loaded = false;
    std::ifstream file(path, std::ios::binary);
    if (!file) return Status::Ok();  // optional: missing file is not an error
    std::ostringstream contents;
    contents << file.rdbuf();
    const Status status = ParseProfileObject(contents.str(), out);
    if (status.ok() && loaded != nullptr) *loaded = true;
    return status;
}

Status LoadTitleProfile(const std::string& path, TitleProfile& out) {
    return LoadTitleProfile(path, out, nullptr);
}

Status ParseTitleProfileJson(std::string_view json, TitleProfile& out, int* schema_version) {
    if (schema_version != nullptr) *schema_version = kTitleProfileMinVersion;
    TitleProfile parsed;
    const Status status = ParseProfileObject(json, parsed);
    if (!status.ok()) return status;
    if (schema_version != nullptr) *schema_version = parsed.schema_version;
    out = std::move(parsed);
    return Status::Ok();
}

Status ValidateTitleProfileFile(const std::string& path, int* schema_version) {
    if (schema_version != nullptr) *schema_version = kTitleProfileMinVersion;
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return Status::Error(StatusCode::ParseError,
                             "cannot read title profile file '" + path + "'");
    }
    std::ostringstream contents;
    contents << file.rdbuf();
    TitleProfile profile;
    return ParseTitleProfileJson(contents.str(), profile, schema_version);
}

int RunProfileValidateCli(int argc, char** argv, std::string* out, std::string* err) {
    // Issue #860: one result line and one exit code per outcome. A usage error
    // writes nothing to stdout, a valid file writes one line to stdout and a
    // refused file writes the parser reason to stderr. Nothing here reads a
    // package or starts a boot.
    const std::string usage = "[profile] usage: blackwall profile validate <profile.json>\n";
    if (argc < 2 || argv[1] == nullptr || std::string(argv[1]) != "validate") {
        if (err != nullptr) *err += usage;
        return 2;
    }
    if (argc != 3 || argv[2] == nullptr || argv[2][0] == '\0') {
        if (err != nullptr) *err += usage;
        return 2;
    }
    const std::string path = argv[2];
    int version = kTitleProfileMinVersion;
    const Status status = ValidateTitleProfileFile(path, &version);
    if (!status.ok()) {
        if (err != nullptr) *err += "[profile] refused: " + status.message + "\n";
        return 1;
    }
    if (out != nullptr) {
        *out += "[profile] valid: " + path + " schema=" + std::string(kTitleProfileSchema) +
                " version=" + std::to_string(version) + "\n";
    }
    return 0;
}

Status LoadTitleProfileForTitleId(const std::string& title_id, TitleProfile& out,
                                  bool* loaded) {
    if (loaded != nullptr) *loaded = false;
    if (!TitleIdSafeForFilename(title_id)) {
        return Status::Ok();  // unsafe title id: no profile, not an error
    }
#if defined(_WIN32)
    const char* local = std::getenv("LOCALAPPDATA");
    std::string root = local ? local : ".";
    const std::string path = root + "\\Blackwall\\profiles\\" + std::string(title_id) + ".json";
#else
    const char* home = std::getenv("HOME");
    std::string root = home ? home : ".";
    const std::string path = root + "/.config/blackwall/profiles/" + std::string(title_id) + ".json";
#endif
    return LoadTitleProfile(path, out, loaded);
}

Status LoadTitleProfileForTitleId(const std::string& title_id, TitleProfile& out) {
    return LoadTitleProfileForTitleId(title_id, out, nullptr);
}

void PublishProfileEnvironment(const TitleProfile& profile) noexcept {
    auto set_if_absent = [](const char* key, std::optional<std::string> value) {
        if (!value.has_value()) return;
#if defined(_WIN32)
        if (GetEnvironmentVariableA(key, nullptr, 0) != 0) return;
        _putenv_s(key, value->c_str());
#else
        if (getenv(key) != nullptr) return;
        setenv(key, value->c_str(), 1);
#endif
    };
    if (profile.prefer_warp.has_value()) {
        set_if_absent("BLACKWALL_PREFER_WARP",
                      std::optional<std::string>(*profile.prefer_warp ? "1" : "0"));
    }
    if (profile.gpu_backend.has_value()) set_if_absent("BLACKWALL_GPU_BACKEND", profile.gpu_backend);
    if (profile.shader_override_dir.has_value()) set_if_absent("BLACKWALL_SHADER_OVERRIDE_DIR", *profile.shader_override_dir);
    if (profile.skip_bink.has_value()) {
        set_if_absent("BLACKWALL_SKIP_BINK",
                      std::optional<std::string>(*profile.skip_bink ? "1" : "0"));
    }
    if (profile.frame_rate.has_value()) {
        set_if_absent("BLACKWALL_FCAP", std::optional<std::string>(std::to_string(*profile.frame_rate)));
    }
    if (profile.hdr10.has_value()) {
        set_if_absent("BLACKWALL_HDR10",
                      std::optional<std::string>(*profile.hdr10 ? "1" : "0"));
    }
    if (profile.present_vsync.has_value()) {
        set_if_absent("BLACKWALL_PRESENT_VSYNC",
                      std::optional<std::string>(*profile.present_vsync ? "1" : "0"));
    }
    if (profile.in_process.has_value()) {
        set_if_absent("BLACKWALL_IN_PROCESS",
                      std::optional<std::string>(*profile.in_process ? "1" : "0"));
    }
    if (profile.import_routing.has_value()) {
        set_if_absent("BLACKWALL_IMPORT_ROUTING",
                      std::optional<std::string>(*profile.import_routing ? "1" : "0"));
    }
    if (profile.tls_slot0_redirect.has_value()) {
        set_if_absent("BLACKWALL_TLS_SLOT0_REDIRECT",
                      std::optional<std::string>(*profile.tls_slot0_redirect ? "1" : "0"));
    }
    if (profile.headless.has_value()) {
        set_if_absent("BLACKWALL_HEADLESS",
                      std::optional<std::string>(*profile.headless ? "1" : "0"));
    }
    if (profile.guest_cpu_topology.has_value()) {
        set_if_absent("BLACKWALL_GUEST_CPU_TOPOLOGY", profile.guest_cpu_topology);
    }
    if (profile.package_drive.has_value()) {
        set_if_absent("BLACKWALL_PACKAGE_DRIVE",
                      std::optional<std::string>(std::string(1, *profile.package_drive)));
    }
    if (profile.safe_mode.has_value()) {
        set_if_absent("BLACKWALL_SAFE_MODE",
                      std::optional<std::string>(*profile.safe_mode ? "1" : "0"));
    }
    for (const ClassBProfileBinding& binding : kClassBProfileBindings) {
        const std::optional<bool>& value = profile.*(binding.member);
        if (value.has_value()) {
            set_if_absent(binding.env_switch,
                          std::optional<std::string>(*value ? "1" : "0"));
        }
    }
}

std::string ResolveWarmCacheDirectory(const TitleProfile& profile,
                                      const std::string& run_dir) {
    const char* env_value = std::getenv("BLACKWALL_PIPELINE_BOOK");
    if (env_value != nullptr && env_value[0] != '\0') return std::string(env_value);
    if (profile.cache_dir.has_value() && !profile.cache_dir->empty()) {
        return *profile.cache_dir;
    }
    if (!run_dir.empty()) return run_dir;
    return std::string();
}

bool PublishWarmCacheDirectory(const TitleProfile& profile,
                               const std::string& run_dir) noexcept {
    const std::string resolved = ResolveWarmCacheDirectory(profile, run_dir);
    if (resolved.empty()) return false;
#if defined(_WIN32)
    if (GetEnvironmentVariableA("BLACKWALL_PIPELINE_BOOK", nullptr, 0) != 0) return false;
    _putenv_s("BLACKWALL_PIPELINE_BOOK", resolved.c_str());
#else
    if (getenv("BLACKWALL_PIPELINE_BOOK") != nullptr) return false;
    setenv("BLACKWALL_PIPELINE_BOOK", resolved.c_str(), 1);
#endif
    return true;
}

BootModeSettings ResolveBootModeSettings(const EmulatorConfig& config,
                                         const TitleProfile& profile) {
    const BootModeSettings defaults = BootModeDefaults(kDefaultBootMode);
    BootModeSettings settings;
    settings.headless = ResolveModeFlag(config.headless, defaults.headless, profile.headless,
                                        "BLACKWALL_HEADLESS");
    settings.in_process = ResolveModeFlag(config.in_process, defaults.in_process,
                                          profile.in_process, "BLACKWALL_IN_PROCESS");
    settings.import_routing = ResolveModeFlag(config.import_routing, defaults.import_routing,
                                              profile.import_routing, "BLACKWALL_IMPORT_ROUTING");
    settings.tls_slot0_redirect = ResolveModeFlag(config.tls_slot0_redirect,
                                                  defaults.tls_slot0_redirect,
                                                  profile.tls_slot0_redirect,
                                                  "BLACKWALL_TLS_SLOT0_REDIRECT");
    return settings;
}

}  // namespace blackwall
