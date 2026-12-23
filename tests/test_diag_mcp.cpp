// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define _CRT_SECURE_NO_WARNINGS

// F61 (issue #207): the built-in diagnostic stdio tool (`--diag-mcp`).
//
// The suite drives the same request/response code the stdio loop runs: a line
// in, a line out. The JSON-RPC envelope is checked against 2.0 (the id comes
// back, notifications stay silent, errors carry their codes) and every tool
// is asked for something it must answer, including the refusals.

#include "blackwall/runtime/diag_mcp.h"
#include "blackwall/runtime/thread_sampler.h"

#include "sx_check.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace {

using blackwall::diag::HandleRequestLine;
using blackwall::diag::Json;

std::string TempPath(const char* name) {
    // The system temp directory, with forward slashes so the path can ride
    // inside a JSON string literal without escaping the backslashes.
    std::string path = std::filesystem::temp_directory_path().generic_string();
    path += "/";
    path += name;
    return path;
}

bool WriteTextFile(const std::string& path, const std::string& content) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out << content;
    return out.good();
}

// Parses a response line into `holder` and answers the "result" member. The
// holder stays alive at the call site: the parsed tree owns what the pointer
// points into.
const Json* ResultOf(const std::string& response, Json& holder) {
    std::string error;
    SX_REQUIRE(Json::Parse(response, &holder, &error));
    const Json* result = holder.Find("result");
    SX_REQUIRE(result != nullptr);
    const Json* id = holder.Find("id");
    SX_REQUIRE(id != nullptr && id->type == Json::Type::kNumber);
    return result;
}

// The same for the "error" member. JSON-RPC echoes the request's id on every
// error it can attribute; only a parse error, where no id could be read,
// answers null.
const Json* ErrorOf(const std::string& response, int want_code, Json& holder) {
    std::string error;
    SX_REQUIRE(Json::Parse(response, &holder, &error));
    const Json* err = holder.Find("error");
    SX_REQUIRE(err != nullptr);
    const Json* code = err->Find("code");
    SX_REQUIRE(code != nullptr && code->type == Json::Type::kNumber &&
               static_cast<int>(code->number) == want_code);
    return err;
}

void TestJson() {
    std::string error;
    Json value;
    SX_REQUIRE(Json::Parse("{\"a\":1,\"b\":[true,null,\"x\\ny\"],\"c\":{\"d\":-2.5}}", &value,
                           &error));
    SX_REQUIRE(value.Find("a") != nullptr && value.Find("a")->number == 1.0);
    SX_REQUIRE(value.Find("b") != nullptr && value.Find("b")->array.size() == 3);
    SX_REQUIRE(value.Find("b")->array[2].text == "x\ny");
    SX_REQUIRE(value.Find("c")->Find("d")->number == -2.5);
    // Round trip.
    Json again;
    SX_REQUIRE(Json::Parse(value.Dump(), &again, &error));
    SX_REQUIRE(again.Dump() == value.Dump());
    // Escapes survive both ways.
    Json escaped;
    SX_REQUIRE(Json::Parse("\"\\u00e9\\\\\\\"\"", &escaped, &error));
    SX_REQUIRE(escaped.text.size() == 4);  // two UTF-8 bytes, a backslash, a quote
    // Refusals.
    SX_REQUIRE(!Json::Parse("{", &value, &error));
    SX_REQUIRE(!Json::Parse("[1,]", &value, &error));
    SX_REQUIRE(!Json::Parse("1 2", &value, &error));
    SX_REQUIRE(!Json::Parse("\"unterminated", &value, &error));
}

void TestEnvelope() {
    Json holder;
    // A parse error answers with a null id (no id could be read) and the 2.0
    // parse-error code.
    {
        Json parsed;
        std::string error;
        SX_REQUIRE(Json::Parse(HandleRequestLine("{not json"), &parsed, &error));
        SX_REQUIRE(parsed.Find("error") != nullptr &&
                   static_cast<int>(parsed.Find("error")->Find("code")->number) == -32700);
        SX_REQUIRE(parsed.Find("id") != nullptr && parsed.Find("id")->type == Json::Type::kNull);
    }
    // A non-object request is refused.
    ErrorOf(HandleRequestLine("[1]"), -32600, holder);
    // A request without a method is refused.
    ErrorOf(HandleRequestLine("{\"jsonrpc\":\"2.0\",\"id\":1}"), -32600, holder);
    // A notification gets no reply at all.
    SX_REQUIRE(HandleRequestLine("{\"jsonrpc\":\"2.0\",\"method\":\"ping\"}").empty());
    // Comments and blank lines get no reply either.
    SX_REQUIRE(HandleRequestLine("").empty());
    SX_REQUIRE(HandleRequestLine("   \t ").empty());
    SX_REQUIRE(HandleRequestLine("# a human may drive this by hand").empty());
    // An unknown method is named.
    ErrorOf(HandleRequestLine("{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"no/such\"}"),
            -32601, holder);
    // The id comes back exactly.
    {
        Json parsed;
        std::string error;
        SX_REQUIRE(Json::Parse(
            HandleRequestLine("{\"jsonrpc\":\"2.0\",\"id\":42,\"method\":\"ping\"}"), &parsed,
            &error));
        SX_REQUIRE(parsed.Find("id")->number == 42.0);
        SX_REQUIRE(parsed.Find("result") != nullptr);
    }
    // initialize names this server and what it can do.
    {
        const Json* result = ResultOf(
            HandleRequestLine("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\"}"),
            holder);
        const Json* info = result->Find("serverInfo");
        SX_REQUIRE(info != nullptr && info->Find("name") != nullptr &&
                   info->Find("name")->text == "blackwall-diag");
        SX_REQUIRE(result->Find("protocolVersion") != nullptr &&
                   result->Find("protocolVersion")->text == "2.0");
    }
}

void TestToolsList() {
    Json holder;
    const Json* result = ResultOf(
        HandleRequestLine("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}"), holder);
    const Json* tools = result->Find("tools");
    SX_REQUIRE(tools != nullptr && tools->type == Json::Type::kArray);
    SX_REQUIRE(tools->array.size() == 5);
    bool saw_symbolize = false;
    bool saw_memory_hotspots = false;
    for (const Json& tool : tools->array) {
        SX_REQUIRE(tool.Find("name") != nullptr && !tool.Find("name")->text.empty());
        SX_REQUIRE(tool.Find("description") != nullptr);
        SX_REQUIRE(tool.Find("inputSchema") != nullptr &&
                   tool.Find("inputSchema")->type == Json::Type::kObject);
        saw_symbolize = saw_symbolize || tool.Find("name")->text == "symbolize";
        saw_memory_hotspots =
            saw_memory_hotspots || tool.Find("name")->text == "memory_hotspots";
    }
    SX_REQUIRE(saw_symbolize);
    SX_REQUIRE(saw_memory_hotspots);
}

void TestUnknownTool() {
    Json holder;
    ErrorOf(HandleRequestLine(
                "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":"
                "{\"name\":\"no_such_tool\",\"arguments\":{}}}"),
            -32602, holder);
    // A tools/call without a name is a parameter error too.
    ErrorOf(HandleRequestLine(
                "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\",\"params\":{}}"),
            -32602, holder);
}

void TestSymbolize() {
    // Address zero: no module owns it, and the answer says so rather than
    // guessing. The envelope carries the structured answer and the text form.
    {
        Json parsed;
        std::string error;
        SX_REQUIRE(Json::Parse(
            HandleRequestLine(
                "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/call\",\"params\":"
                "{\"name\":\"symbolize\",\"arguments\":{\"address\":\"0x0\"}}}"),
            &parsed, &error));
        const Json& result = *parsed.Find("result");
        SX_REQUIRE(result.Find("isError")->boolean == false);
        const Json& data = *result.Find("data");
        SX_REQUIRE(data.Find("address")->text == "0x0000000000000000");
        SX_REQUIRE(data.Find("module") != nullptr);
        SX_REQUIRE(data.Find("text")->text.find("(unresolved)") != std::string::npos);
        // The text block carries the same answer for a human reader.
        SX_REQUIRE(result.Find("content")->array.size() == 1);
        SX_REQUIRE(!result.Find("content")->array[0].Find("text")->text.empty());
    }
    // A malformed address is a tool error, not a guess.
    {
        Json parsed;
        std::string error;
        SX_REQUIRE(Json::Parse(
            HandleRequestLine(
                "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"tools/call\",\"params\":"
                "{\"name\":\"symbolize\",\"arguments\":{\"address\":\"nope\"}}}"),
            &parsed, &error));
        SX_REQUIRE(parsed.Find("result")->Find("isError")->boolean == true);
    }
    // A missing address argument is the same refusal.
    {
        Json parsed;
        std::string error;
        SX_REQUIRE(Json::Parse(
            HandleRequestLine(
                "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/call\",\"params\":"
                "{\"name\":\"symbolize\",\"arguments\":{}}}"),
            &parsed, &error));
        SX_REQUIRE(parsed.Find("result")->Find("isError")->boolean == true);
    }
}

void TestBootTraceScan() {
    // The in-process form always answers, even with the trace off.
    {
        Json parsed;
        std::string error;
        SX_REQUIRE(Json::Parse(
            HandleRequestLine(
                "{\"jsonrpc\":\"2.0\",\"id\":8,\"method\":\"tools/call\",\"params\":"
                "{\"name\":\"boot_trace_scan\",\"arguments\":{}}}"),
            &parsed, &error));
        const Json& data = *parsed.Find("result")->Find("data");
        SX_REQUIRE(data.Find("source")->text == "in-process");
        SX_REQUIRE(data.Find("enabled") != nullptr);
        SX_REQUIRE(data.Find("files_opened") != nullptr);
    }
    // The file form scans lines and reports the matches with their numbers.
    const std::string path = TempPath("blackwall_diag_scan.log");
    SX_REQUIRE(WriteTextFile(path,
                             "boot ok\n"
                             "warning: slow import\n"
                             "crash in guest code\n"
                             "boot trace armed\n"
                             "crash again\n"));
    {
        Json parsed;
        std::string error;
        SX_REQUIRE(Json::Parse(
            HandleRequestLine(
                "{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"tools/call\",\"params\":"
                "{\"name\":\"boot_trace_scan\",\"arguments\":{\"path\":\"" + path +
                "\",\"pattern\":\"crash\"}}}"),
            &parsed, &error));
        const Json& data = *parsed.Find("result")->Find("data");
        SX_REQUIRE(data.Find("source")->text == "file");
        SX_REQUIRE(data.Find("total_lines")->number == 5.0);
        SX_REQUIRE(data.Find("match_count")->number == 2.0);
        SX_REQUIRE(data.Find("matches")->array.size() == 2);
        SX_REQUIRE(data.Find("matches")->array[0].Find("line")->number == 3.0);
        SX_REQUIRE(data.Find("matches")->array[0].Find("text")->text == "crash in guest code");
        SX_REQUIRE(data.Find("matches")->array[1].Find("line")->number == 5.0);
        SX_REQUIRE(data.Find("truncated")->boolean == false);
    }
    // max_matches bounds the returned rows but the count still reports all.
    {
        Json parsed;
        std::string error;
        SX_REQUIRE(Json::Parse(
            HandleRequestLine(
                "{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"tools/call\",\"params\":"
                "{\"name\":\"boot_trace_scan\",\"arguments\":{\"path\":\"" + path +
                "\",\"pattern\":\"crash\",\"max_matches\":1}}}"),
            &parsed, &error));
        const Json& data = *parsed.Find("result")->Find("data");
        SX_REQUIRE(data.Find("match_count")->number == 2.0);
        SX_REQUIRE(data.Find("matches")->array.size() == 1);
        SX_REQUIRE(data.Find("truncated")->boolean == true);
    }
    // A missing file is a tool error that names the path.
    {
        Json parsed;
        std::string error;
        SX_REQUIRE(Json::Parse(
            HandleRequestLine(
                "{\"jsonrpc\":\"2.0\",\"id\":11,\"method\":\"tools/call\",\"params\":"
                "{\"name\":\"boot_trace_scan\",\"arguments\":{\"path\":\"Z:/no/such/file.log\"}}}"),
            &parsed, &error));
        SX_REQUIRE(parsed.Find("result")->Find("isError")->boolean == true);
        SX_REQUIRE(parsed.Find("result")->Find("data")->Find("error") != nullptr);
    }
    std::remove(path.c_str());
}

void TestShaderSummary() {
    // A file that is not a DXBC container is summarized honestly: the report
    // is empty and the container flag says so, without an error.
    const std::string path = TempPath("blackwall_diag_shader.bin");
    SX_REQUIRE(WriteTextFile(path, "not a shader at all"));
    {
        Json parsed;
        std::string error;
        SX_REQUIRE(Json::Parse(
            HandleRequestLine(
                "{\"jsonrpc\":\"2.0\",\"id\":12,\"method\":\"tools/call\",\"params\":"
                "{\"name\":\"shader_summary\",\"arguments\":{\"path\":\"" + path + "\"}}}"),
            &parsed, &error));
        const Json& data = *parsed.Find("result")->Find("data");
        SX_REQUIRE(parsed.Find("result")->Find("isError")->boolean == false);
        SX_REQUIRE(data.Find("is_dxbc_container")->boolean == false);
        const std::string content = "not a shader at all";
        SX_REQUIRE(data.Find("bytes")->number == static_cast<double>(content.size()));
        SX_REQUIRE(data.Find("unsupported_opcodes")->array.size() == 0);
    }
    std::remove(path.c_str());
    // A missing file is a tool error.
    {
        Json parsed;
        std::string error;
        SX_REQUIRE(Json::Parse(
            HandleRequestLine(
                "{\"jsonrpc\":\"2.0\",\"id\":13,\"method\":\"tools/call\",\"params\":"
                "{\"name\":\"shader_summary\",\"arguments\":{\"path\":\"Z:/no/such.dxbc\"}}}"),
            &parsed, &error));
        SX_REQUIRE(parsed.Find("result")->Find("isError")->boolean == true);
    }
    // A missing path argument is refused before any file is opened.
    {
        Json parsed;
        std::string error;
        SX_REQUIRE(Json::Parse(
            HandleRequestLine(
                "{\"jsonrpc\":\"2.0\",\"id\":14,\"method\":\"tools/call\",\"params\":"
                "{\"name\":\"shader_summary\",\"arguments\":{}}}"),
            &parsed, &error));
        SX_REQUIRE(parsed.Find("result")->Find("isError")->boolean == true);
    }
}

void TestPsoSummary() {
    // A book in the format AppendPipelineBook writes, two entries of the two
    // kinds, one root signature shared, one entry carrying shader blobs.
    const std::string path = TempPath("blackwall_diag_book.pipelines");
    SX_REQUIRE(WriteTextFile(
        path,
        "{\"v\":1,\"key\":\"aabbccdd\",\"kind\":\"graphics\",\"vs\":\"11\",\"ps\":\"22\","
        "\"rs\":\"33\",\"bytes\":1024,\"rtv\":10,\"samples\":1,\"vs_blob\":\"vs_0.bin\","
        "\"ps_blob\":\"ps_0.bin\"}\n"
        "{\"v\":1,\"key\":\"eeff0011\",\"kind\":\"compute\",\"vs\":\"0\",\"ps\":\"44\","
        "\"rs\":\"33\",\"bytes\":2048,\"rtv\":0,\"samples\":1,\"vs_blob\":\"\","
        "\"ps_blob\":\"\"}\n"));
    {
        Json parsed;
        std::string error;
        SX_REQUIRE(Json::Parse(
            HandleRequestLine(
                "{\"jsonrpc\":\"2.0\",\"id\":15,\"method\":\"tools/call\",\"params\":"
                "{\"name\":\"pso_summary\",\"arguments\":{\"path\":\"" + path + "\"}}}"),
            &parsed, &error));
        const Json& data = *parsed.Find("result")->Find("data");
        SX_REQUIRE(parsed.Find("result")->Find("isError")->boolean == false);
        SX_REQUIRE(data.Find("entries")->number == 2.0);
        SX_REQUIRE(data.Find("kinds")->Find("graphics")->number == 1.0);
        SX_REQUIRE(data.Find("kinds")->Find("compute")->number == 1.0);
        SX_REQUIRE(data.Find("distinct_root_signatures")->number == 1.0);
        SX_REQUIRE(data.Find("total_shader_bytes")->number == 3072.0);
        SX_REQUIRE(data.Find("entries_with_shader_blobs")->number == 1.0);
        SX_REQUIRE(data.Find("text")->text.find("2 entries") != std::string::npos);
    }
    std::remove(path.c_str());
    // An unreadable book is a tool error, not an empty success.
    {
        Json parsed;
        std::string error;
        SX_REQUIRE(Json::Parse(
            HandleRequestLine(
                "{\"jsonrpc\":\"2.0\",\"id\":16,\"method\":\"tools/call\",\"params\":"
                "{\"name\":\"pso_summary\",\"arguments\":{\"path\":\"Z:/no/such.book\"}}}"),
            &parsed, &error));
        SX_REQUIRE(parsed.Find("result")->Find("isError")->boolean == true);
    }
}

void TestCallToolDirect() {
    // The dispatch the stdio loop uses is the dispatch a test can call.
    bool is_error = true;
    const std::string payload = blackwall::diag::CallTool("symbolize", "{\"address\":\"0x10\"}",
                                                          &is_error);
    SX_REQUIRE(!is_error);
    Json parsed;
    std::string error;
    SX_REQUIRE(Json::Parse(payload, &parsed, &error));
    SX_REQUIRE(parsed.Find("address")->text == "0x0000000000000010");
    // Unknown tools refuse through the same door.
    SX_REQUIRE(blackwall::diag::CallTool("nope", "{}", &is_error).find("unknown tool") !=
               std::string::npos);
    SX_REQUIRE(is_error);
}

// ---------------------------------------------------------------------------
// Issue #1010: the live IPC control endpoint and the wait-holder probe
// ---------------------------------------------------------------------------

std::string ReadEnvText(const char* name) {
    const char* text = std::getenv(name);
    return text != nullptr ? std::string(text) : std::string();
}

void WriteEnvText(const char* name, const std::string& value) {
#if defined(_WIN32)
    _putenv_s(name, value.c_str());
#else
    if (value.empty()) {
        unsetenv(name);
    } else {
        setenv(name, value.c_str(), 1);
    }
#endif
}

// Restores one environment variable however the test body leaves.
class EnvVarGuard {
public:
    explicit EnvVarGuard(const char* name) : name_(name), previous_(ReadEnvText(name)) {}
    ~EnvVarGuard() { WriteEnvText(name_.c_str(), previous_); }
    EnvVarGuard(const EnvVarGuard&) = delete;
    EnvVarGuard& operator=(const EnvVarGuard&) = delete;

    void Set(const std::string& value) { WriteEnvText(name_.c_str(), value); }

private:
    std::string name_;
    std::string previous_;
};

using blackwall::diag::ControlAnswer;
using blackwall::diag::HandleControlRequest;

ControlAnswer ControlRequest(const std::string& line) { return HandleControlRequest(line); }

Json ParseControlAnswer(const std::string& line) {
    Json parsed;
    std::string error;
    SX_REQUIRE(Json::Parse(line, &parsed, &error));
    return parsed;
}

void TestControlCommands() {
    // Blank lines and comments get no reply, the same as the stdio protocol.
    SX_REQUIRE(ControlRequest("").body.empty());
    SX_REQUIRE(ControlRequest("   \t ").body.empty());
    SX_REQUIRE(ControlRequest("# a human may drive this too").body.empty());
    // Malformed and shapeless requests answer a named refusal.
    SX_REQUIRE(ParseControlAnswer(ControlRequest("{not json").body).Find("ok")->boolean == false);
    SX_REQUIRE(ParseControlAnswer(ControlRequest("[1]").body).Find("error") != nullptr);
    SX_REQUIRE(ParseControlAnswer(ControlRequest("{\"name\":\"x\"}").body)
                   .Find("error") != nullptr);
    {
        const Json reply =
            ParseControlAnswer(ControlRequest("{\"cmd\":\"no_such\"}").body);
        SX_REQUIRE(reply.Find("ok")->boolean == false);
        SX_REQUIRE(reply.Find("cmd")->text == "no_such");
        SX_REQUIRE(reply.Find("error")->text.find("unknown command") != std::string::npos);
    }

    EnvVarGuard control_switch("BLACKWALL_DIAG_IPC_CONTROL");
    EnvVarGuard capture_frames("BLACKWALL_CAPTURE_FRAMES");

    // get: an unknown or non-switch name is refused before any read.
    SX_REQUIRE(ParseControlAnswer(
                   ControlRequest("{\"cmd\":\"get\",\"name\":\"BLACKWALL_NOPE\"}").body)
                   .Find("ok")->boolean == false);
    SX_REQUIRE(ParseControlAnswer(
                   ControlRequest("{\"cmd\":\"get\",\"name\":\"PATH\"}").body)
                   .Find("ok")->boolean == false);
    SX_REQUIRE(ParseControlAnswer(ControlRequest("{\"cmd\":\"get\"}").body)
                   .Find("error") != nullptr);

    // get: an unset switch answers an empty value and set false.
    WriteEnvText("BLACKWALL_DIAG_IPC_CONTROL", "");
    {
        const Json reply = ParseControlAnswer(
            ControlRequest("{\"cmd\":\"get\",\"name\":\"BLACKWALL_DIAG_IPC_CONTROL\"}")
                .body);
        SX_REQUIRE(reply.Find("ok")->boolean == true);
        SX_REQUIRE(reply.Find("cmd")->text == "get");
        SX_REQUIRE(reply.Find("value")->text.empty());
        SX_REQUIRE(reply.Find("set")->boolean == false);
        SX_REQUIRE(reply.Find("type")->text == "bool");
        SX_REQUIRE(reply.Find("default") != nullptr);
    }

    // set: the value lands in the environment and get reads it back.
    {
        const Json reply = ParseControlAnswer(
            ControlRequest("{\"cmd\":\"set\",\"name\":\"BLACKWALL_DIAG_IPC_CONTROL\","
                           "\"value\":\"1\"}")
                .body);
        SX_REQUIRE(reply.Find("ok")->boolean == true);
        SX_REQUIRE(reply.Find("name")->text == "BLACKWALL_DIAG_IPC_CONTROL");
        SX_REQUIRE(reply.Find("value")->text == "1");
        SX_REQUIRE(reply.Find("changed")->boolean == true);
        SX_REQUIRE(ReadEnvText("BLACKWALL_DIAG_IPC_CONTROL") == "1");
        const Json read_back = ParseControlAnswer(
            ControlRequest("{\"cmd\":\"get\",\"name\":\"BLACKWALL_DIAG_IPC_CONTROL\"}")
                .body);
        SX_REQUIRE(read_back.Find("value")->text == "1");
        SX_REQUIRE(read_back.Find("set")->boolean == true);
    }
    // set: the same value again answers changed false.
    {
        const Json reply = ParseControlAnswer(
            ControlRequest("{\"cmd\":\"set\",\"name\":\"BLACKWALL_DIAG_IPC_CONTROL\","
                           "\"value\":\"1\"}")
                .body);
        SX_REQUIRE(reply.Find("ok")->boolean == true);
        SX_REQUIRE(reply.Find("previous")->text == "1");
        SX_REQUIRE(reply.Find("changed")->boolean == false);
    }
    // set: a number and a boolean are carried as their text forms.
    {
        const Json reply = ParseControlAnswer(
            ControlRequest("{\"cmd\":\"set\",\"name\":\"BLACKWALL_CAPTURE_FRAMES\","
                           "\"value\":3}")
                .body);
        SX_REQUIRE(reply.Find("ok")->boolean == true);
        SX_REQUIRE(reply.Find("value")->text == "3");
        SX_REQUIRE(ReadEnvText("BLACKWALL_CAPTURE_FRAMES") == "3");
    }
    {
        const Json reply = ParseControlAnswer(
            ControlRequest("{\"cmd\":\"set\",\"name\":\"BLACKWALL_CAPTURE_FRAMES\","
                           "\"value\":false}")
                .body);
        SX_REQUIRE(reply.Find("ok")->boolean == true);
        SX_REQUIRE(reply.Find("value")->text == "0");
    }
    // set: unknown switch and malformed value are refused.
    SX_REQUIRE(ParseControlAnswer(
                   ControlRequest("{\"cmd\":\"set\",\"name\":\"BLACKWALL_NOPE\","
                                  "\"value\":\"1\"}")
                       .body)
                   .Find("ok")->boolean == false);
    SX_REQUIRE(ParseControlAnswer(
                   ControlRequest("{\"cmd\":\"set\",\"name\":\"BLACKWALL_DIAG_IPC_CONTROL\"}")
                       .body)
                   .Find("ok")->boolean == false);
    SX_REQUIRE(ParseControlAnswer(
                   ControlRequest("{\"cmd\":\"set\",\"name\":\"BLACKWALL_DIAG_IPC_CONTROL\","
                                  "\"value\":[1]}")
                       .body)
                   .Find("ok")->boolean == false);

    // measure: idle when no window is open.
    {
        const Json reply = ParseControlAnswer(ControlRequest("{\"cmd\":\"measure\"}").body);
        SX_REQUIRE(reply.Find("ok")->boolean == true);
        SX_REQUIRE(reply.Find("state")->text == "idle");
        SX_REQUIRE(reply.Find("elapsed_ms")->number == 0.0);
    }
    // measure: open, refuse a second window, then close with the bounded
    // summary the window collected.
    {
        const Json opened = ParseControlAnswer(
            ControlRequest("{\"cmd\":\"measure\",\"window_ms\":250}").body);
        SX_REQUIRE(opened.Find("ok")->boolean == true);
        SX_REQUIRE(opened.Find("state")->text == "open");
        SX_REQUIRE(opened.Find("window_ms")->number == 250.0);
        SX_REQUIRE(opened.Find("clamped")->boolean == false);
        const Json refused = ParseControlAnswer(
            ControlRequest("{\"cmd\":\"measure\",\"window_ms\":250}").body);
        SX_REQUIRE(refused.Find("ok")->boolean == false);
        SX_REQUIRE(refused.Find("error") != nullptr);
        const Json closed =
            ParseControlAnswer(ControlRequest("{\"cmd\":\"measure\"}").body);
        SX_REQUIRE(closed.Find("ok")->boolean == true);
        SX_REQUIRE(closed.Find("state")->text == "closed");
        SX_REQUIRE(closed.Find("window_ms")->number == 250.0);
        SX_REQUIRE(closed.Find("expired")->boolean == false);
        SX_REQUIRE(closed.Find("elapsed_ms")->number >= 0.0);
        SX_REQUIRE(closed.Find("wait_edges")->number >= 0.0);
        SX_REQUIRE(closed.Find("dirty_pages")->number >= 0.0);
        SX_REQUIRE(closed.Find("copy_bytes")->number >= 0.0);
        SX_REQUIRE(closed.Find("stall_total_ns")->number >= 0.0);
        // A second close has no window to close.
        SX_REQUIRE(ParseControlAnswer(ControlRequest("{\"cmd\":\"measure\"}").body)
                       .Find("state")->text == "idle");
    }
    // measure: the window is clamped to its ceiling, a non-positive window is
    // refused, and an expired window is replaced by the next open.
    {
        const Json clamped = ParseControlAnswer(
            ControlRequest("{\"cmd\":\"measure\",\"window_ms\":999999}").body);
        SX_REQUIRE(clamped.Find("ok")->boolean == true);
        SX_REQUIRE(clamped.Find("window_ms")->number == 60000.0);
        SX_REQUIRE(clamped.Find("clamped")->boolean == true);
        SX_REQUIRE(ParseControlAnswer(ControlRequest("{\"cmd\":\"measure\"}").body)
                       .Find("state")->text == "closed");
        SX_REQUIRE(ParseControlAnswer(
                       ControlRequest("{\"cmd\":\"measure\",\"window_ms\":0}").body)
                       .Find("ok")->boolean == false);
        SX_REQUIRE(ParseControlAnswer(
                       ControlRequest("{\"cmd\":\"measure\",\"window_ms\":-5}").body)
                       .Find("ok")->boolean == false);
        SX_REQUIRE(ParseControlAnswer(
                       ControlRequest("{\"cmd\":\"measure\",\"window_ms\":\"5\"}").body)
                       .Find("ok")->boolean == false);
        // A one millisecond window is expired by the time the next opens.
        SX_REQUIRE(ParseControlAnswer(
                       ControlRequest("{\"cmd\":\"measure\",\"window_ms\":1}").body)
                       .Find("state")->text == "open");
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        const Json replaced = ParseControlAnswer(
            ControlRequest("{\"cmd\":\"measure\",\"window_ms\":5}").body);
        SX_REQUIRE(replaced.Find("ok")->boolean == true);
        SX_REQUIRE(replaced.Find("state")->text == "open");
        SX_REQUIRE(replaced.Find("window_ms")->number == 5.0);
        SX_REQUIRE(ParseControlAnswer(ControlRequest("{\"cmd\":\"measure\"}").body)
                       .Find("state")->text == "closed");
    }

    // memory: the hotspot snapshot rides in the answer.
    {
        const Json reply = ParseControlAnswer(ControlRequest("{\"cmd\":\"memory\"}").body);
        SX_REQUIRE(reply.Find("ok")->boolean == true);
        const Json* snapshot = reply.Find("snapshot");
        SX_REQUIRE(snapshot != nullptr && snapshot->type == Json::Type::kObject);
        SX_REQUIRE(snapshot->Find("elapsed_ms") != nullptr);
        SX_REQUIRE(snapshot->Find("copy") != nullptr);
    }

    // quit: the answer carries the stop flag.
    {
        const ControlAnswer answer = ControlRequest("{\"cmd\":\"quit\"}");
        SX_REQUIRE(answer.quit == true);
        const Json reply = ParseControlAnswer(answer.body);
        SX_REQUIRE(reply.Find("ok")->boolean == true);
        SX_REQUIRE(reply.Find("cmd")->text == "quit");
        SX_REQUIRE(reply.Find("quitting")->boolean == true);
    }
    // Any other request leaves the endpoint serving.
    SX_REQUIRE(ControlRequest("{\"cmd\":\"memory\"}").quit == false);
}

// Polls the endpoint's running flag down after a quit, bounded so a failure
// does not hang the suite.
bool WaitControlIpcStopped() {
    for (int attempt = 0; attempt < 200; ++attempt) {
        if (!blackwall::diag::DiagControlIpcRunning()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return !blackwall::diag::DiagControlIpcRunning();
}

// A raw client that connects to the control endpoint and then stays idle,
// holding the one connection the server is parked on.
class IdleControlClient {
public:
    ~IdleControlClient() { Close(); }
    IdleControlClient() = default;
    IdleControlClient(const IdleControlClient&) = delete;
    IdleControlClient& operator=(const IdleControlClient&) = delete;

    bool Open(const std::string& endpoint) {
#if defined(_WIN32)
        const std::string prefix = "\\\\.\\pipe\\";
        const std::string path =
            endpoint.rfind(prefix, 0) == 0 ? endpoint : prefix + endpoint;
        for (int attempt = 0; attempt < 200; ++attempt) {
            handle_ = CreateFileA(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                  OPEN_EXISTING, 0, nullptr);
            if (handle_ != INVALID_HANDLE_VALUE) return true;
            if (GetLastError() != ERROR_PIPE_BUSY) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            } else {
                WaitNamedPipeA(path.c_str(), 50);
            }
        }
        return false;
#else
        const std::string path =
            !endpoint.empty() && endpoint.front() == '/' ? endpoint
                                                         : "/tmp/" + endpoint + ".sock";
        for (int attempt = 0; attempt < 200; ++attempt) {
            const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
            if (fd < 0) return false;
            sockaddr_un address{};
            address.sun_family = AF_UNIX;
            if (path.size() >= sizeof(address.sun_path)) {
                close(fd);
                return false;
            }
            std::strncpy(address.sun_path, path.c_str(), sizeof(address.sun_path) - 1);
            if (connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0) {
                fd_ = fd;
                return true;
            }
            close(fd);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
#endif
    }

    void Close() {
#if defined(_WIN32)
        if (handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
            handle_ = INVALID_HANDLE_VALUE;
        }
#else
        if (fd_ >= 0) {
            close(fd_);
            fd_ = -1;
        }
#endif
    }

private:
#if defined(_WIN32)
    HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
    int fd_ = -1;
#endif
};

void TestStopWithIdleClientConnected() {
    EnvVarGuard endpoint("BLACKWALL_DIAG_IPC_ENDPOINT");
    const std::string endpoint_name =
        "blackwall-test-diag-idle-" + std::to_string(blackwall::runtime::WaitHolderProcessId());
    endpoint.Set(endpoint_name);
    blackwall::diag::SetControlIpcArmed(true);
    SX_REQUIRE(blackwall::diag::StartDiagControlIpc() == true);
    SX_REQUIRE(blackwall::diag::DiagControlIpcRunning() == true);
    IdleControlClient client;
    SX_REQUIRE(client.Open(endpoint_name));

    std::atomic<bool> stopped{false};
    const auto started_at = std::chrono::steady_clock::now();
    std::thread stopper([&] {
        blackwall::diag::StopDiagControlIpc();
        stopped.store(true, std::memory_order_release);
    });
    for (int attempt = 0;
         attempt < 600 && !stopped.load(std::memory_order_acquire); ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const bool returned = stopped.load(std::memory_order_acquire);
    if (returned) {
        stopper.join();
    } else {
        stopper.detach();
    }
    const auto elapsed = std::chrono::steady_clock::now() - started_at;
    client.Close();
    SX_REQUIRE(returned);
    SX_REQUIRE(elapsed < std::chrono::seconds(3));
    SX_REQUIRE(blackwall::diag::DiagControlIpcRunning() == false);
    // A fresh start after the forced stop serves without waiting on the old
    // endpoint's teardown.
    SX_REQUIRE(blackwall::diag::StartDiagControlIpc() == true);
    blackwall::diag::StopDiagControlIpc();
    SX_REQUIRE(blackwall::diag::DiagControlIpcRunning() == false);
    blackwall::diag::SetControlIpcArmed(false);
}

void TestLiveControlEndpoint() {
    EnvVarGuard endpoint("BLACKWALL_DIAG_IPC_ENDPOINT");
    EnvVarGuard control_switch("BLACKWALL_DIAG_IPC_CONTROL");
    EnvVarGuard demo_switch("BLACKWALL_CAPTURE_FRAMES");
    const std::string endpoint_name =
        "blackwall-test-diag-" + std::to_string(blackwall::runtime::WaitHolderProcessId());
    endpoint.Set(endpoint_name);
    SX_REQUIRE(blackwall::diag::ControlEndpointName() == endpoint_name);

    // With the switch off nothing is opened and nothing answers.
    blackwall::diag::SetControlIpcArmed(false);
    SX_REQUIRE(blackwall::diag::StartDiagControlIpc() == false);
    SX_REQUIRE(blackwall::diag::DiagControlIpcRunning() == false);
    {
        std::string answer;
        SX_REQUIRE(blackwall::diag::ControlIpcRoundTrip(endpoint_name, "{\"cmd\":\"memory\"}",
                                                        &answer) == false);
        SX_REQUIRE(!blackwall::diag::RunDiagControlIpcServer());
    }

    // Armed, the endpoint serves a harness over the real pipe or socket.
    blackwall::diag::SetControlIpcArmed(true);
    SX_REQUIRE(blackwall::diag::StartDiagControlIpc() == true);
    SX_REQUIRE(blackwall::diag::DiagControlIpcRunning() == true);
    // Starting again while it runs keeps the one endpoint.
    SX_REQUIRE(blackwall::diag::StartDiagControlIpc() == true);

    std::string answer;
    auto round_trip = [&](const std::string& request) {
        SX_REQUIRE(blackwall::diag::ControlIpcRoundTrip(endpoint_name, request, &answer));
        return ParseControlAnswer(answer);
    };

    // set then get over the endpoint.
    {
        const Json set_reply = round_trip(
            "{\"cmd\":\"set\",\"name\":\"BLACKWALL_CAPTURE_FRAMES\",\"value\":2}");
        SX_REQUIRE(set_reply.Find("ok")->boolean == true);
        SX_REQUIRE(set_reply.Find("value")->text == "2");
        const Json get_reply = round_trip(
            "{\"cmd\":\"get\",\"name\":\"BLACKWALL_CAPTURE_FRAMES\"}");
        SX_REQUIRE(get_reply.Find("ok")->boolean == true);
        SX_REQUIRE(get_reply.Find("value")->text == "2");
        SX_REQUIRE(get_reply.Find("set")->boolean == true);
    }
    // measure open and close over the endpoint.
    {
        const Json opened = round_trip("{\"cmd\":\"measure\",\"window_ms\":100}");
        SX_REQUIRE(opened.Find("ok")->boolean == true);
        SX_REQUIRE(opened.Find("state")->text == "open");
        const Json closed = round_trip("{\"cmd\":\"measure\"}");
        SX_REQUIRE(closed.Find("ok")->boolean == true);
        SX_REQUIRE(closed.Find("state")->text == "closed");
        SX_REQUIRE(closed.Find("elapsed_ms")->number >= 0.0);
    }
    // memory over the endpoint.
    {
        const Json memory = round_trip("{\"cmd\":\"memory\"}");
        SX_REQUIRE(memory.Find("ok")->boolean == true);
        SX_REQUIRE(memory.Find("snapshot") != nullptr);
        SX_REQUIRE(memory.Find("snapshot")->Find("dirty_pages_total") != nullptr);
    }
    // A malformed request over the wire is answered, not dropped.
    {
        const Json refused = round_trip("{not json");
        SX_REQUIRE(refused.Find("ok")->boolean == false);
        SX_REQUIRE(refused.Find("error") != nullptr);
    }
    // quit ends the endpoint.
    {
        const Json quit = round_trip("{\"cmd\":\"quit\"}");
        SX_REQUIRE(quit.Find("ok")->boolean == true);
        SX_REQUIRE(quit.Find("quitting")->boolean == true);
    }
    SX_REQUIRE(WaitControlIpcStopped());
    blackwall::diag::StopDiagControlIpc();

    // A second start after the quit serves again, and Stop ends it.
    SX_REQUIRE(blackwall::diag::StartDiagControlIpc() == true);
    blackwall::diag::StopDiagControlIpc();
    SX_REQUIRE(blackwall::diag::DiagControlIpcRunning() == false);

    // A round trip to a name nothing serves answers false.
    {
        std::string missing;
        SX_REQUIRE(blackwall::diag::ControlIpcRoundTrip(
                       "blackwall-no-such-endpoint-" +
                           std::to_string(blackwall::runtime::WaitHolderProcessId()),
                       "{\"cmd\":\"memory\"}", &missing) == false);
    }
    blackwall::diag::SetControlIpcArmed(false);
}

void TestWaitHolderProbe() {
    using blackwall::runtime::ParseWaitEdgeKind;
    using blackwall::runtime::RecordWaitEdge;
    using blackwall::runtime::SharedWaitHolderRing;
    using blackwall::runtime::WaitEdge;
    using blackwall::runtime::WaitEdgeKind;
    using blackwall::runtime::WaitEdgeKindName;
    using blackwall::runtime::WaitHolderAttribution;
    using blackwall::runtime::WaitHolderProcessId;
    using blackwall::runtime::WaitHolderRing;

    // Wait kind names and their parser.
    SX_REQUIRE(std::string(WaitEdgeKindName(WaitEdgeKind::kMutex)) == "mutex");
    SX_REQUIRE(std::string(WaitEdgeKindName(WaitEdgeKind::kCondvar)) == "condvar");
    SX_REQUIRE(std::string(WaitEdgeKindName(WaitEdgeKind::kFence)) == "fence");
    SX_REQUIRE(std::string(WaitEdgeKindName(WaitEdgeKind::kLimiter)) == "limiter");
    SX_REQUIRE(std::string(WaitEdgeKindName(WaitEdgeKind::kIo)) == "io");
    {
        WaitEdgeKind parsed = WaitEdgeKind::kIo;
        SX_REQUIRE(ParseWaitEdgeKind("condvar", &parsed));
        SX_REQUIRE(parsed == WaitEdgeKind::kCondvar);
        SX_REQUIRE(!ParseWaitEdgeKind("Mutex", &parsed));
        SX_REQUIRE(!ParseWaitEdgeKind("", &parsed));
        SX_REQUIRE(parsed == WaitEdgeKind::kCondvar);
    }

    // With the probe off nothing is mapped and no edge is recorded.
    blackwall::runtime::SetWaitHolderProbeArmed(false);
    SX_REQUIRE(!SharedWaitHolderRing().valid());
    RecordWaitEdge(WaitEdgeKind::kMutex, 11, 0xAA, 12, 0x111, 0x222, 5);
    SX_REQUIRE(!SharedWaitHolderRing().valid());

    // A named shared ring: two mappings over the same name see the same bytes.
    const std::string ring_name =
        "blackwall-wait-holder-test-" + std::to_string(WaitHolderProcessId());
    WaitHolderRing writer;
    WaitHolderRing reader;
    SX_REQUIRE(!writer.Open("", 8));
    SX_REQUIRE(!writer.Open(ring_name, 1));
    SX_REQUIRE(!writer.Open(ring_name, 5000));
    SX_REQUIRE(writer.Open(ring_name, 8));
    SX_REQUIRE(writer.valid());
    SX_REQUIRE(writer.slots() == 8);
    SX_REQUIRE(writer.shared_name() == ring_name);
    SX_REQUIRE(reader.Open(ring_name, 8));
    SX_REQUIRE(reader.slots() == 8);
    // A second mapping with a different slot count is refused.
    {
        WaitHolderRing mismatch;
        SX_REQUIRE(!mismatch.Open(ring_name, 16));
    }

    // The five wait kinds, each linking a blocked waiter to its holder.
    writer.Record(WaitEdgeKind::kMutex, 900, 0xABCD, 700, 0x1000, 0x2000, 250);
    writer.Record(WaitEdgeKind::kFence, 901, 0xBEEF, 701, 0x1100, 0x2100, 900);
    writer.Record(WaitEdgeKind::kCondvar, 902, 0xC0DE, 0, 0, 0x2200, 40);
    writer.Record(WaitEdgeKind::kLimiter, 903, 0xD00D, 702, 0x1200, 0x2300, 15);
    writer.Record(WaitEdgeKind::kIo, 904, 0xF00D, 703, 0x1300, 0x2400, 7000);
    SX_REQUIRE(writer.Recorded() == 5);
    SX_REQUIRE(writer.Dropped() == 0);

    // The reader mapping attributes the blocked waiter to its active holder.
    {
        WaitHolderAttribution attribution;
        SX_REQUIRE(reader.Attribute(900, &attribution));
        SX_REQUIRE(attribution.waiter_tid == 900);
        SX_REQUIRE(attribution.holder_tid == 700);
        SX_REQUIRE(attribution.kind == WaitEdgeKind::kMutex);
        SX_REQUIRE(attribution.lock_id == 0xABCD);
        SX_REQUIRE(attribution.holder_rva == 0x1000);
        SX_REQUIRE(attribution.waiter_rva == 0x2000);
        SX_REQUIRE(attribution.waited_us == 250);
        SX_REQUIRE(attribution.sequence == 1);
    }
    // A fence wait attributes its holder too.
    {
        WaitHolderAttribution attribution;
        SX_REQUIRE(reader.Attribute(901, &attribution));
        SX_REQUIRE(attribution.holder_tid == 701);
        SX_REQUIRE(attribution.kind == WaitEdgeKind::kFence);
        SX_REQUIRE(attribution.holder_rva == 0x1100);
        SX_REQUIRE(attribution.waited_us == 900);
    }
    // An unattributed wait and an unknown waiter have no holder.
    {
        WaitHolderAttribution attribution;
        SX_REQUIRE(!reader.Attribute(902, &attribution));
        SX_REQUIRE(!reader.Attribute(12345, &attribution));
        SX_REQUIRE(!reader.Attribute(0, &attribution));
    }
    // One holder, several blocked waiters, one of each kind.
    {
        WaitHolderAttribution rows[8];
        SX_REQUIRE(reader.WaitersOf(700, rows, 8) == 1);
        SX_REQUIRE(rows[0].waiter_tid == 900);
        SX_REQUIRE(rows[0].kind == WaitEdgeKind::kMutex);
        SX_REQUIRE(reader.WaitersOf(0, rows, 8) == 0);
        SX_REQUIRE(reader.WaitersOf(999, rows, 8) == 0);
    }

    // A newer wait from the same waiter to another holder moves the
    // attribution; the waiter leaves the old holder's set.
    writer.Record(WaitEdgeKind::kFence, 900, 0xBEEF, 701, 0x1100, 0x3000, 12);
    {
        WaitHolderAttribution attribution;
        SX_REQUIRE(reader.Attribute(900, &attribution));
        SX_REQUIRE(attribution.holder_tid == 701);
        SX_REQUIRE(attribution.kind == WaitEdgeKind::kFence);
        SX_REQUIRE(attribution.sequence == 6);
        WaitHolderAttribution rows[8];
        SX_REQUIRE(reader.WaitersOf(700, rows, 8) == 0);
        SX_REQUIRE(reader.WaitersOf(701, rows, 8) == 2);
        SX_REQUIRE(rows[0].waiter_tid == 900);
        SX_REQUIRE(rows[1].waiter_tid == 901);
    }

    // Snapshot answers the ring oldest first, bounded by the caller's cap.
    {
        WaitEdge edges[8];
        SX_REQUIRE(reader.Snapshot(edges, 8) == 6);
        SX_REQUIRE(edges[0].sequence == 1);
        SX_REQUIRE(edges[0].waiter_tid == 900);
        SX_REQUIRE(edges[0].held == 1);
        SX_REQUIRE(edges[1].kind == static_cast<uint32_t>(WaitEdgeKind::kFence));
        SX_REQUIRE(edges[2].kind == static_cast<uint32_t>(WaitEdgeKind::kCondvar));
        SX_REQUIRE(edges[2].held == 0);
        SX_REQUIRE(edges[2].holder_rva == 0);
        SX_REQUIRE(edges[3].kind == static_cast<uint32_t>(WaitEdgeKind::kLimiter));
        SX_REQUIRE(edges[4].kind == static_cast<uint32_t>(WaitEdgeKind::kIo));
        SX_REQUIRE(edges[5].sequence == 6);
        SX_REQUIRE(edges[5].holder_rva == 0x1100);
        WaitEdge last_two[2];
        SX_REQUIRE(reader.Snapshot(last_two, 2) == 2);
        SX_REQUIRE(last_two[0].sequence == 5);
        SX_REQUIRE(last_two[1].sequence == 6);
        SX_REQUIRE(reader.Snapshot(edges, 0) == 0);
    }

    // The ring rotates past its slot count, counting what rotated out.
    for (uint32_t i = 0; i < 4; ++i) {
        writer.Record(WaitEdgeKind::kIo, 1000 + i, 0x100 + i, 700, 0x4000, 0x5000, 3);
    }
    SX_REQUIRE(writer.Recorded() == 10);
    SX_REQUIRE(writer.Dropped() == 2);
    {
        WaitEdge edges[8];
        SX_REQUIRE(reader.Snapshot(edges, 8) == 8);
        SX_REQUIRE(edges[0].sequence == 3);
        SX_REQUIRE(edges[7].sequence == 10);
        // The newest attributed edge of waiter 900 is still the fence wait.
        WaitHolderAttribution attribution;
        SX_REQUIRE(reader.Attribute(900, &attribution));
        SX_REQUIRE(attribution.sequence == 6);
    }
    writer.Close();
    SX_REQUIRE(!writer.valid());
    // The reader's mapping keeps the region readable after the writer left.
    {
        WaitHolderAttribution attribution;
        SX_REQUIRE(reader.Attribute(900, &attribution));
        SX_REQUIRE(attribution.holder_tid == 701);
    }
    reader.Close();

    // The process-wide probe: armed, the record entry point lands edges in the
    // shared ring, and a separate mapping of the same name resolves them.
    blackwall::runtime::SetWaitHolderProbeArmed(true);
    RecordWaitEdge(WaitEdgeKind::kFence, 1100, 0x7777, 701, 0x1234, 0x5678, 42);
    SX_REQUIRE(SharedWaitHolderRing().valid());
    SX_REQUIRE(SharedWaitHolderRing().Recorded() == 1);
    SX_REQUIRE(SharedWaitHolderRing().slots() ==
               blackwall::runtime::kDefaultWaitHolderRingSlots);
    {
        WaitHolderAttribution attribution;
        SX_REQUIRE(SharedWaitHolderRing().Attribute(1100, &attribution));
        SX_REQUIRE(attribution.holder_tid == 701);
        SX_REQUIRE(attribution.holder_rva == 0x1234);
        SX_REQUIRE(attribution.waiter_rva == 0x5678);
        SX_REQUIRE(attribution.waited_us == 42);
        WaitHolderRing external;
        const std::string shared_name =
            "blackwall-wait-holder-" + std::to_string(WaitHolderProcessId());
        SX_REQUIRE(external.Open(shared_name,
                                 blackwall::runtime::kDefaultWaitHolderRingSlots));
        WaitHolderAttribution from_external;
        SX_REQUIRE(external.Attribute(1100, &from_external));
        SX_REQUIRE(from_external.holder_tid == 701);
        SX_REQUIRE(from_external.holder_rva == 0x1234);
        WaitHolderAttribution rows[4];
        SX_REQUIRE(external.WaitersOf(701, rows, 4) == 1);
        SX_REQUIRE(rows[0].waiter_tid == 1100);
    }
    // Off again: the record entry point is a no-op and no edge is added.
    blackwall::runtime::SetWaitHolderProbeArmed(false);
    const uint64_t before = SharedWaitHolderRing().Recorded();
    RecordWaitEdge(WaitEdgeKind::kMutex, 1200, 0x8888, 701, 0x1234, 0x9999, 7);
    SX_REQUIRE(SharedWaitHolderRing().Recorded() == before);
}

// Issue #1064: many producers writing one shared ring while a reader copies
// snapshots, attributes waiters and lists a holder's waiters. Every row a
// reader sees must come from a single record: a torn field mix fails the
// encoded consistency checks below.
void TestWaitHolderRingConcurrentProducers() {
    using blackwall::runtime::WaitEdge;
    using blackwall::runtime::WaitEdgeKind;
    using blackwall::runtime::WaitHolderAttribution;
    using blackwall::runtime::WaitHolderProcessId;
    using blackwall::runtime::WaitHolderRing;
    using blackwall::runtime::kWaitEdgeKindCount;

    constexpr uint32_t kSlots = 8;
    constexpr int kWriters = 8;
    constexpr uint64_t kPerWriter = 800;
    WaitHolderRing writer;
    WaitHolderRing reader;
    const std::string ring_name =
        "blackwall-wait-holder-stress-" + std::to_string(WaitHolderProcessId());
    SX_REQUIRE(writer.Open(ring_name, kSlots));
    SX_REQUIRE(reader.Open(ring_name, kSlots));

    auto valid_edge = [](const WaitEdge& edge) {
        if (edge.waiter_tid < 100 || edge.sequence == 0) return false;
        const uint64_t expected_lock =
            (static_cast<uint64_t>(edge.waiter_tid) << 32) | 0x5A5AULL;
        return edge.lock_id == expected_lock && edge.holder_tid == edge.waiter_tid + 1 &&
               edge.held == 1 &&
               edge.kind == edge.waiter_tid % kWaitEdgeKindCount &&
               edge.waiter_rva == static_cast<uint64_t>(edge.waiter_tid) * 5 &&
               edge.holder_rva == static_cast<uint64_t>(edge.waiter_tid) * 3 &&
               edge.waited_us == static_cast<uint64_t>(edge.waiter_tid);
    };
    auto valid_attribution = [](const WaitHolderAttribution& row) {
        if (row.waiter_tid < 100 || row.sequence == 0) return false;
        const uint64_t expected_lock =
            (static_cast<uint64_t>(row.waiter_tid) << 32) | 0x5A5AULL;
        return row.lock_id == expected_lock && row.holder_tid == row.waiter_tid + 1 &&
               row.kind == static_cast<WaitEdgeKind>(row.waiter_tid % kWaitEdgeKindCount) &&
               row.waiter_rva == static_cast<uint64_t>(row.waiter_tid) * 5 &&
               row.holder_rva == static_cast<uint64_t>(row.waiter_tid) * 3 &&
               row.waited_us == static_cast<uint64_t>(row.waiter_tid);
    };

    std::atomic<bool> done{false};
    std::atomic<uint64_t> torn{0};
    std::atomic<uint64_t> snapshots{0};
    std::thread reader_thread([&] {
        WaitEdge edges[16];
        WaitHolderAttribution attribution;
        WaitHolderAttribution rows[16];
        uint64_t spin = 0;
        while (!done.load(std::memory_order_acquire)) {
            const size_t count = reader.Snapshot(edges, 16);
            if (count > 0) snapshots.fetch_add(1, std::memory_order_relaxed);
            for (size_t i = 0; i < count; ++i) {
                if (!valid_edge(edges[i])) torn.fetch_add(1, std::memory_order_relaxed);
            }
            const uint32_t probe_waiter = static_cast<uint32_t>(
                100 + (spin % kWriters) * 100000 + (spin % kPerWriter));
            if (reader.Attribute(probe_waiter, &attribution)) {
                if (attribution.waiter_tid != probe_waiter ||
                    !valid_attribution(attribution)) {
                    torn.fetch_add(1, std::memory_order_relaxed);
                }
            }
            const uint32_t probe_holder = static_cast<uint32_t>(
                100 + ((spin / 3) % kWriters) * 100000 + ((spin / 7) % kPerWriter) + 1);
            const size_t row_count = reader.WaitersOf(probe_holder, rows, 16);
            for (size_t i = 0; i < row_count; ++i) {
                if (rows[i].holder_tid != probe_holder || !valid_attribution(rows[i])) {
                    torn.fetch_add(1, std::memory_order_relaxed);
                }
            }
            ++spin;
        }
    });

    std::vector<std::thread> producers;
    for (int w = 0; w < kWriters; ++w) {
        producers.emplace_back([&writer, w] {
            const uint32_t base = static_cast<uint32_t>(100 + w * 100000);
            for (uint64_t i = 0; i < kPerWriter; ++i) {
                const uint32_t waiter = base + static_cast<uint32_t>(i);
                const WaitEdgeKind kind =
                    static_cast<WaitEdgeKind>(waiter % kWaitEdgeKindCount);
                writer.Record(kind, waiter,
                              (static_cast<uint64_t>(waiter) << 32) | 0x5A5AULL, waiter + 1,
                              static_cast<uint64_t>(waiter) * 3,
                              static_cast<uint64_t>(waiter) * 5,
                              static_cast<uint64_t>(waiter));
            }
        });
    }
    for (std::thread& producer : producers) producer.join();
    done.store(true, std::memory_order_release);
    reader_thread.join();

    SX_REQUIRE(torn.load() == 0);
    SX_REQUIRE(snapshots.load() > 0);
    const uint64_t total = static_cast<uint64_t>(kWriters) * kPerWriter;
    SX_REQUIRE(writer.Recorded() == total);
    SX_REQUIRE(writer.Dropped() == total - kSlots);
    WaitEdge final_edges[kSlots];
    SX_REQUIRE(writer.Snapshot(final_edges, kSlots) == kSlots);
    for (uint32_t i = 0; i < kSlots; ++i) {
        SX_REQUIRE(final_edges[i].sequence == total - kSlots + 1 + i);
        SX_REQUIRE(valid_edge(final_edges[i]));
    }
    reader.Close();
    writer.Close();
}

}  // namespace

int main() {
    TestJson();
    TestEnvelope();
    TestToolsList();
    TestUnknownTool();
    TestSymbolize();
    TestBootTraceScan();
    TestShaderSummary();
    TestPsoSummary();
    TestCallToolDirect();
    TestControlCommands();
    TestLiveControlEndpoint();
    TestStopWithIdleClientConnected();
    TestWaitHolderProbe();
    TestWaitHolderRingConcurrentProducers();
    std::puts("test_diag_mcp: all checks passed");
    return 0;
}
