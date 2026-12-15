// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// F61 (issue #207): the built-in diagnostic stdio tool (`--diag-mcp`).
//
// Bringing a title up means reading three things over and over: what the
// boot trace recorded before a crash, what a faulting address points at, and
// what the shaders and pipeline states a run built actually were. Today each
// of those is a different path through the tree; an agent driving bring-up
// wants one pipe it can ask.
//
// This is that pipe: a JSON-RPC 2.0 server on stdin/stdout, one request per
// line, one response per line, no framing headers and no dependencies. It is
// opt-in (`blackwall --diag-mcp`), speaks the tool shapes MCP clients expect
// (`initialize`, `tools/list`, `tools/call` with `content` text blocks) and
// serves these read-only tools:
//
//   * `boot_trace_scan` - scan a log file for matching lines, or read the
//     in-process boot trace when no path is given,
//   * `symbolize` - resolve one address against the guest module registry and
//     the host's module list (the same resolution a crash report gets),
//   * `shader_summary` - summarize a lifted DXBC container's own report,
//   * `pso_summary` - summarize a pipeline book's entries,
//   * `memory_hotspots` - summarize the process's dirty-page, shadow-copy and
//     lock/syscall stall hotspots (issue #425).
//
// The request/response handling is separated from the stdio loop so a test
// drives the same code the server runs (tests/test_diag_mcp.cpp): a line in,
// a line out, no I/O of its own.

#include <string>
#include <vector>

namespace blackwall::diag {

// ---------------------------------------------------------------------------
// Minimal JSON, just enough for the requests and answers above.
// ---------------------------------------------------------------------------
// Objects keep their members in insertion order so the responses read the
// same way every time; numbers are doubles; there is no integer type because
// every integer this tool ships fits one exactly.

class Json {
public:
    enum class Type { kNull, kBool, kNumber, kString, kArray, kObject };

    Type type = Type::kNull;
    bool boolean = false;
    double number = 0.0;
    std::string text;
    std::vector<Json> array;
    std::vector<std::pair<std::string, Json>> members;

    static Json MakeBool(bool value);
    static Json MakeNumber(double value);
    static Json MakeString(std::string value);
    static Json MakeArray();
    static Json MakeObject();

    void Set(std::string key, Json value);       // object member, last wins
    void Push(Json value);                       // array element

    // The first member named `key`, or null when this is not an object or the
    // key is absent.
    const Json* Find(const std::string& key) const;

    // Parses one JSON document. Answers false and names the reason in `error`
    // when the text is not one.
    static bool Parse(const std::string& input, Json* out, std::string* error);

    // The document as one line of JSON, strings escaped.
    std::string Dump() const;
};

// ---------------------------------------------------------------------------
// The tools
// ---------------------------------------------------------------------------

struct DiagTool {
    const char* name;
    const char* description;
    const char* input_schema;  // a JSON schema object, as one line
};

// The tools this server serves, in listing order.
const std::vector<DiagTool>& Tools();

// Runs one tool call directly: `name` and the tool's arguments as a JSON
// object text. Answers the MCP `result` body (the `content` blocks), and sets
// `is_error` when the tool failed its task (a missing file, an unreadable
// address). Unknown tools answer false in `is_error` and name the mistake.
std::string CallTool(const std::string& name, const std::string& arguments_json, bool* is_error);

// ---------------------------------------------------------------------------
// The JSON-RPC 2.0 line protocol
// ---------------------------------------------------------------------------

// Handles one request line and answers the response line, without the trailing
// newline. An empty answer means the line was a notification or a comment and
// gets no reply. Malformed JSON answers a parse-error response with a null id.
std::string HandleRequestLine(const std::string& line);

// The stdio server: one request per stdin line, one response per stdout line,
// until stdin closes. Answers the process exit code.
int RunDiagMcpStdio();

}  // namespace blackwall::diag
