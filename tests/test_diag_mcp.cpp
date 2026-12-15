// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// F61 (issue #207): the built-in diagnostic stdio tool (`--diag-mcp`).
//
// The suite drives the same request/response code the stdio loop runs: a line
// in, a line out. The JSON-RPC envelope is checked against 2.0 (the id comes
// back, notifications stay silent, errors carry their codes) and every tool
// is asked for something it must answer, including the refusals.

#include "blackwall/runtime/diag_mcp.h"

#include "sx_check.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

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
    std::puts("test_diag_mcp: all checks passed");
    return 0;
}
