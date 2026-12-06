#include "kova/obs/mcp_bridge.hpp"

#include "kova/common/json.hpp"
#include "kova/obs/agent_stream.hpp"
#include "kova/ui/agent_bridge.hpp"

#include <algorithm>
#include <istream>
#include <ostream>

namespace kova::obs {
namespace {

using common::Json;

enum class Operation { Snapshot, Query, Act, Commands };

struct Tool {
    Operation operation;
    std::string_view name;
    std::string_view description;
    std::string_view input_schema;
    ui::AgentToolHints hints;
};

constexpr std::string_view query_schema =
    R"({"type":"object","additionalProperties":false,"properties":{)"
    R"("text":{"type":"string"},"kind":{"type":"string"},)"
    R"("within":{"oneOf":[{"type":"string"},{"type":"object","required":["idx","generation"],)"
    R"("additionalProperties":false,"properties":{"idx":{"type":"integer","minimum":0},)"
    R"("generation":{"type":"integer","minimum":0}}}]},)"
    R"("from":{"type":"integer","minimum":0},"probe_closed":{"type":"boolean"},"closed":{"type":"boolean"}}})";
constexpr std::string_view act_schema =
    R"({"type":"object","additionalProperties":false,"required":["steps"],"properties":{)"
    R"("steps":{"type":"array","items":{"type":"object","required":["ref","action","args"],)"
    R"("additionalProperties":false,"properties":{"ref":{"oneOf":[{"type":"string"},)"
    R"({"type":"object","required":["idx","generation"],"additionalProperties":false,)"
    R"("properties":{"idx":{"type":"integer","minimum":0},"generation":{"type":"integer","minimum":0}}}]},)"
    R"("action":{"type":"string"},"args":{"type":"array"}}}}}})";

constexpr Tool tools[]{
    {Operation::Snapshot, "ui.snapshot", "Read the current Kova view",
     R"({"type":"object","additionalProperties":false})", ui::AgentBridge::snapshot_hints},
    {Operation::Query, "ui.query", "Search the Kova view, including offscreen or closed content",
     query_schema, ui::AgentBridge::query_hints},
    {Operation::Act, "ui.act", "Apply semantic actions to the Kova view",
     act_schema, ui::AgentBridge::act_hints},
    {Operation::Commands, "ui.commands", "Find enabled agent-accessible commands in the active focus scope",
     R"({"type":"object","additionalProperties":false,"properties":{"text":{"type":"string"}}})",
     ui::AgentBridge::snapshot_hints},
};

const char* json_bool(bool value) { return value ? "true" : "false"; }

std::string response(std::string_view id, std::string_view member, std::string_view body) {
    return "{\"jsonrpc\":\"2.0\",\"id\":" + std::string(id) + ',' + json_quote(member) + ':' + std::string(body) + '}';
}

std::string error(std::string_view id, int code, std::string_view message) {
    return response(id, "error", "{\"code\":" + std::to_string(code) + ",\"message\":" + json_quote(message) + '}');
}

std::string tool_index() {
    std::string result = "{\"tools\":[";
    for (const auto& tool : tools) {
        if (&tool != &tools[0]) result += ',';
        result += "{\"name\":" + json_quote(tool.name) + ",\"description\":" + json_quote(tool.description);
        result += ",\"inputSchema\":";
        result += tool.input_schema;
        result += std::string(",\"annotations\":{\"untrustedContentHint\":") + json_bool(tool.hints.untrustedContentHint) +
                  ",\"readOnlyHint\":" + json_bool(tool.hints.readOnlyHint) +
                  ",\"consequentialHint\":" + json_bool(tool.hints.consequentialHint) + "}}";
    }
    return result + "]}";
}

std::string tool_result(const std::string& wire) {
    const auto json = common::JsonReader(wire).read();
    const bool failed = !json.at("code").source.empty() ||
                        (!json.at("ok").source.empty() && !json.at("ok").flag());
    auto body = "{\"content\":[{\"type\":\"text\",\"text\":" + json_quote(wire) +
                "}],\"isError\":" + json_bool(failed);
    if (std::holds_alternative<Json::Object>(json.value)) body += ",\"structuredContent\":" + wire;
    return body + '}';
}

std::string invoke(ui::AgentBridge& agent, Operation operation, const Json& arguments,
                   std::stop_token cancel) {
    const auto request = arguments.source.empty() ? "{}" : arguments.source;
    switch (operation) {
        case Operation::Snapshot: return agent.snapshot();
        case Operation::Query: return agent.query(request, cancel);
        case Operation::Act: return agent.act(request, cancel);
        case Operation::Commands: return agent.commands(arguments.at("text").text());
    }
    throw std::logic_error("unknown MCP tool");
}

} // namespace

McpBridge::McpBridge(ui::AgentBridge& agent, Authorize authorize)
    : agent_(agent), authorize_(std::move(authorize)) {}

std::optional<std::string> McpBridge::handle(std::string_view message, std::stop_token cancel) {
    Json request;
    try { request = common::JsonReader(message).read(); }
    catch (const std::runtime_error&) { return error("null", -32700, "Parse error"); }

    const auto& request_id = request.at("id");
    const auto method = request.at("method").text();
    const bool notification = request_id.source.empty();
    if (request.at("jsonrpc").text() != "2.0" || method.empty() ||
        (!notification && !std::holds_alternative<std::string>(request_id.value) &&
         !request_id.number<int64_t>() && !request_id.number<uint64_t>())) {
        return error("null", -32600, "Invalid request");
    }
    const auto id = request_id.source;
    const auto& params = request.at("params");
    if (notification) {
        if (method == "notifications/initialized" && session_ == Session::AwaitingInitialized)
            session_ = Session::Ready;
        return std::nullopt;
    }
    if (!params.source.empty() && !std::holds_alternative<Json::Object>(params.value))
        return error(id, -32602, "Invalid params");

    std::string tool_name = method;
    if (method == "tools/call") {
        tool_name = params.at("name").text();
        if (tool_name.empty()) return error(id, -32602, "Tool name is required");
    }
    try {
        if (!authorize_ || !authorize_(tool_name)) return error(id, -32001, "Access denied");
        if (cancel.stop_requested()) return error(id, -32000, "Request cancelled");
        if (method == "ping") return response(id, "result", "{}");
        if (method == "initialize") {
            if (session_ != Session::New) return error(id, -32600, "Session already initialized");
            if (params.at("protocolVersion").text().empty() ||
                !std::holds_alternative<Json::Object>(params.at("capabilities").value) ||
                !std::holds_alternative<Json::Object>(params.at("clientInfo").value))
                return error(id, -32602, "Invalid initialization params");
            session_ = Session::AwaitingInitialized;
            return response(id, "result",
                R"({"protocolVersion":"2025-11-25","capabilities":{"tools":{}},"serverInfo":{"name":"kova-ui","version":"1"}})");
        }
        if (session_ != Session::Ready) return error(id, -32000, "Session is not initialized");
        if (method == "tools/list") return response(id, "result", tool_index());

        const bool call = method == "tools/call";
        const auto tool = std::ranges::find(tools, tool_name, &Tool::name);
        if (tool == std::end(tools))
            return call ? error(id, -32602, "Unknown tool") : error(id, -32601, "Method not found");
        const auto& arguments = call ? params.at("arguments") : params;
        const auto* fields = std::get_if<Json::Object>(&arguments.value);
        if ((!arguments.source.empty() && !fields) ||
            (fields && tool->operation == Operation::Snapshot && !fields->empty()) ||
            (fields && tool->operation == Operation::Commands && !fields->empty() &&
             (fields->size() != 1 || !std::holds_alternative<std::string>(arguments.at("text").value)))) {
            return error(id, -32602, "Invalid tool arguments");
        }
        const auto result = invoke(agent_, tool->operation, arguments, cancel);
        return response(id, "result", call ? tool_result(result) : result);
    } catch (...) {
        return error(id, -32603, "Internal error");
    }
}

void McpBridge::serve(std::istream& in, std::ostream& out, std::stop_token cancel) {
    std::string line;
    while (!cancel.stop_requested() && std::getline(in, line)) {
        if (const auto reply = handle(line, cancel)) {
            out << *reply << '\n' << std::flush;
            if (!out) break;
        }
    }
}

} // namespace kova::obs
