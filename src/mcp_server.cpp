// ---------------------------------------------------------------------------
// mcp_server.cpp — MCP server implementation
// ---------------------------------------------------------------------------
#include "mcp_server.h"

#include <httplib.h>
#include <nlohmann/json.hpp>
#include <x4native.h>

#include "game_files.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <format>
#include <mutex>
#include <optional>
#include <string_view>
#include <climits>
#include <cstdint>
#include <unordered_set>
#include <vector>

using json = nlohmann::json;

namespace x4mcp {
namespace {

// Protocol versions this server implements, newest first. A client asking
// for one of them gets it; any other request is answered with the first.
// (2024-11-05 is not offered: its HTTP transport was a different one.)
constexpr const char* kProtocolVersions[] = {"2025-06-18", "2025-03-26"};

// ---- Limits ---------------------------------------------------------------
constexpr size_t kMaxBodyBytes = 1024 * 1024;       // request body
constexpr size_t kMaxHeaderBytes = 32 * 1024;       // request line and headers
// Everything after the headers of one request: the body limit plus room for
// httplib to read past a somewhat larger body and still answer 413. It also
// bounds what httplib 0.18.3 does not: the size lines of a chunked body.
constexpr size_t kMaxRequestBytes = 4 * kMaxBodyBytes;
constexpr auto kRequestReadLimit = std::chrono::seconds(5);   // to send one whole request
constexpr int kReadTimeoutSec = 2;                  // socket receive timeout (a backstop)
constexpr int kWriteTimeoutSec = 2;                 // to wait until a client takes more of an answer
constexpr int kKeepAliveSec = 3;                    // idle keep-alive connection
constexpr size_t kWorkerThreads = 12;
constexpr size_t kMaxQueuedConnections = 32;        // accepted, waiting for a worker
// Calls that may wait for minutes (wait_for_game_loaded, save_game) use at
// most this many workers, so short calls always find a free one.
constexpr int kMaxLongWaits = 4;
constexpr size_t kMaxBatchEntries = 16;
constexpr size_t kMaxBatchResponseBytes = 512 * 1024;   // a batch's answer; a single answer is bounded by its tool

// Binding can fail for a moment right after the previous DLL instance closed
// the port; wait this long before each retry.
constexpr int kBindRetryDelaysMs[] = {250, 500, 1000, 2000, 2000, 2000, 2000};

// Refused requests are logged, but only this many per DLL instance, so a
// hostile page cannot flood the log.
constexpr int kMaxLoggedRejections = 20;

// Events X4Native itself raises on its C++ event bus (sdk/x4n_events.h, its
// core and extension/ui/x4native.lua). raise_event refuses them: they would
// run every extension's handlers at the wrong time, and some carry a struct.
constexpr const char* kFrameworkEvents[] = {
    "on_game_loaded", "on_game_started", "on_universe_ready", "on_game_save",
    "on_save_data_ready", "on_ui_reload", "on_before_reload", "on_frame_update",
    "on_native_frame_update", "on_radar_changed", "on_setting_changed",
};

constexpr const char* kServerInstructions =
    "This server runs inside the game X4: Foundations. Loading a save, starting a new game "
    "or /reloadui makes the game restart this server: calls in flight end with "
    "'error:game is reloading' and the server is unreachable for a few seconds. Retry after "
    "reconnecting, then call wait_for_game_loaded (with the min_load_counter and session_id that "
    "load_game or new_game reported) before using the game.";

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------
std::string dump(const json& j) {
    // Game strings are not guaranteed to be valid UTF-8; never throw on them.
    return j.dump(-1, ' ', false, json::error_handler_t::replace);
}

std::string lower(std::string_view s) {
    std::string out(s);
    for (auto& c : out) c = (char)std::tolower((unsigned char)c);
    return out;
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    return s;
}

bool starts_with(std::string_view s, std::string_view prefix) {
    return s.substr(0, prefix.size()) == prefix;
}

bool is_digits(std::string_view s) {
    return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; });
}

bool is_error_text(std::string_view s) { return starts_with(s, "error"); }

bool is_supported_version(std::string_view v) {
    for (const char* known : kProtocolVersions)
        if (v == known) return true;
    return false;
}

// ---------------------------------------------------------------------------
// Request checks
// ---------------------------------------------------------------------------
bool is_loopback_ip(const std::string& addr) {
    in_addr a4{};
    if (inet_pton(AF_INET, addr.c_str(), &a4) == 1)
        return (ntohl(a4.s_addr) >> 24) == 127;
    in6_addr a6{};
    if (inet_pton(AF_INET6, addr.c_str(), &a6) == 1) {
        static const unsigned char loopback[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
        return std::memcmp(&a6, loopback, sizeof(loopback)) == 0;
    }
    return false;
}

bool is_loopback_bind(const std::string& addr) {
    return lower(addr) == "localhost" || is_loopback_ip(addr);
}

// Host must be loopback or localhost with our port. Other names are refused
// even if they resolve to loopback: that is what DNS rebinding exploits.
bool host_header_ok(std::string_view host, uint16_t port) {
    std::string h = lower(trim(host));
    if (h.empty()) return false;
    std::string name, port_str;
    if (h[0] == '[') {
        auto close = h.find(']');
        if (close == std::string::npos) return false;
        name = h.substr(1, close - 1);
        std::string rest = h.substr(close + 1);
        if (!rest.empty()) {
            if (rest[0] != ':') return false;
            port_str = rest.substr(1);
        }
    } else {
        auto colon = h.rfind(':');
        name = h.substr(0, colon);
        if (colon != std::string::npos) port_str = h.substr(colon + 1);
    }
    int p = 80;
    if (!port_str.empty()) {
        if (port_str.size() > 5 || !is_digits(port_str)) return false;
        p = std::stoi(port_str);
    }
    return p == port && (name == "localhost" || is_loopback_ip(name));
}

bool is_json_content_type(std::string_view ct) {
    auto semi = ct.find(';');
    return lower(trim(ct.substr(0, semi))) == "application/json";
}

// Compares in time that depends only on the length of what the client sent,
// never on where the first difference is.
bool bearer_token_matches(std::string_view header, const std::string& token) {
    header = trim(header);
    if (header.size() < 7 || lower(header.substr(0, 6)) != "bearer" || header[6] != ' ')
        return false;
    std::string_view given = trim(header.substr(7));
    unsigned diff = given.size() != token.size() ? 1u : 0u;
    for (size_t i = 0; i < given.size(); ++i)
        diff |= (unsigned char)given[i] ^ (unsigned char)token[i % token.size()];
    return diff == 0;
}

bool token_is_usable(const std::string& token) {
    return std::all_of(token.begin(), token.end(), [](char c) { return c > 0x20 && c < 0x7f; });
}

// ---------------------------------------------------------------------------
// JSON-RPC and tool result helpers
// ---------------------------------------------------------------------------
json make_response(const json& id, json result) {
    return {{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}};
}

json make_error(const json& id, int code, const std::string& message) {
    return {
        {"jsonrpc", "2.0"},
        {"id", id},
        {"error", {{"code", code}, {"message", message}}},
    };
}

json text_block(std::string text) {
    return {{"type", "text"}, {"text", std::move(text)}};
}

json make_result(json content, bool is_error, json structured = nullptr) {
    json r = {{"content", std::move(content)}, {"isError", is_error}};
    if (!structured.is_null()) r["structuredContent"] = std::move(structured);
    return r;
}

// A result string from the game: an error when it starts with "error".
json text_result(const std::string& text) {
    return make_result(json::array({text_block(text)}), is_error_text(text));
}

json json_result(const json& value) {
    return make_result(json::array({text_block(dump(value))}), false, value);
}

// ---------------------------------------------------------------------------
// Tool arguments
// ---------------------------------------------------------------------------
struct ArgError {
    std::string message;
};

std::string arg_string(const json& args, const char* key, bool required, size_t max_len) {
    if (!args.contains(key) || args[key].is_null()) {
        if (required) throw ArgError{std::format("'{}' parameter is required", key)};
        return {};
    }
    if (!args[key].is_string()) throw ArgError{std::format("'{}' must be a string", key)};
    auto s = args[key].get<std::string>();
    if (required && s.empty()) throw ArgError{std::format("'{}' parameter is required", key)};
    if (s.size() > max_len)
        throw ArgError{std::format("'{}' is longer than {} bytes", key, max_len)};
    return s;
}

bool arg_bool(const json& args, const char* key, bool def) {
    if (!args.contains(key) || args[key].is_null()) return def;
    if (!args[key].is_boolean()) throw ArgError{std::format("'{}' must be true or false", key)};
    return args[key].get<bool>();
}

double arg_number(const json& args, const char* key, double def, double min, double max,
                  bool integer = false) {
    if (!args.contains(key) || args[key].is_null()) return def;
    if (!args[key].is_number()) throw ArgError{std::format("'{}' must be a number", key)};
    double v = args[key].get<double>();
    if (!(v >= min && v <= max))
        throw ArgError{std::format("'{}' must be between {} and {}", key, min, max)};
    if (integer && v != std::floor(v)) throw ArgError{std::format("'{}' must be an integer", key)};
    return v;
}

// An event name for raise_lua_event / raise_event: visible ASCII only.
std::string arg_event_name(const json& args) {
    auto name = arg_string(args, "name", true, 128);
    for (char c : name)
        if (c <= 0x20 || c >= 0x7f)
            throw ArgError{"'name' may only contain visible ASCII characters"};
    return name;
}

std::string event_payload(const std::string& name, const json& args) {
    json p = {{"name", name}, {"param", nullptr}};
    if (args.contains("param") && !args["param"].is_null())
        p["param"] = arg_string(args, "param", false, 64 * 1024);
    return dump(p);
}

// Holds one of the kMaxLongWaits slots for a call that may wait for minutes.
std::atomic<int> g_long_waits{0};

class LongWait {
public:
    LongWait() {
        if (++g_long_waits > kMaxLongWaits) {
            --g_long_waits;
            throw ArgError{std::format("{} calls are already waiting (wait_for_game_loaded, save_game); "
                                       "try again when one has finished", kMaxLongWaits)};
        }
    }
    ~LongWait() { --g_long_waits; }
    LongWait(const LongWait&) = delete;
    LongWait& operator=(const LongWait&) = delete;
};

// ---------------------------------------------------------------------------
// Tools
// ---------------------------------------------------------------------------
json state_json(const GameState& s, const GameCommandQueue& q) {
    bool loaded = s.ready && !s.loading;
    return {
        {"state", loaded ? "ready" : (s.loading ? "loading" : "no_game")},
        {"game_loaded", loaded},
        {"loading", s.loading},
        {"load_counter", s.load_counter},
        {"session_id", q.session_id()},
        {"x4mcp_version", kX4mcpVersion},
        {"x4native_version", q.x4native_version()},
        {"game_version", q.game_version()},
    };
}

std::string loading_hint(uint32_t next_counter, const std::string& session) {
    return std::format("The game is loading and will restart this MCP server. Reconnect, then call "
                       "wait_for_game_loaded with min_load_counter={} and session_id=\"{}\".",
                       next_counter, session);
}

json tool_is_game_loaded(GameCommandQueue& q, const json&) {
    auto s = q.state();
    if (s.loading) {
        return make_result(json::array({text_block("false"),
            text_block(std::format("A load or new game is under way (load_counter {}); "
                                   "call wait_for_game_loaded.", s.load_counter))}), false);
    }
    return text_result(s.ready ? "true" : "false");
}

json tool_get_state(GameCommandQueue& q, const json&) {
    json out = state_json(q.state(), q);
    // Player, game time and extensions come from the game (via Lua). Do not
    // wait long: frames can stall while the game loads.
    auto r = q.execute(CommandType::GetState, "", 5000);
    if (starts_with(r, "ok:")) {
        auto game = json::parse(r.substr(3), nullptr, false);
        if (game.is_object()) {
            for (auto& [key, value] : game.items()) out[key] = value;
        } else {
            out["game_info_error"] = "Lua returned invalid JSON";
        }
    } else {
        out["game_info_error"] = r;
    }
    return json_result(out);
}

json tool_wait_for_game_loaded(GameCommandQueue& q, const json& args) {
    double timeout = arg_number(args, "timeout", 60, 1, 600);
    auto min_counter = (uint32_t)arg_number(args, "min_load_counter", 0, 0, 4294967295.0, true);
    auto session = arg_string(args, "session_id", false, 64);
    if (!session.empty() && session != q.session_id()) {
        // load_counter restarts with the game: an old counter means nothing now.
        json st = state_json(q.state(), q);
        return make_result(json::array({
            text_block("error:the game was restarted since session_id " + session +
                       " (now " + q.session_id() + "); load_counter started again. Use get_state."),
            text_block(dump(st))}), true, st);
    }
    LongWait slot;
    auto result = q.wait_until_ready(min_counter,
                                     std::chrono::milliseconds((int64_t)(timeout * 1000)));
    json st = state_json(q.state(), q);
    switch (result) {
    case WaitResult::Done:
        return json_result(st);
    case WaitResult::Closed:
        return make_result(json::array({text_block(std::string(kReloadingError) +
            ". Call wait_for_game_loaded again once the server answers.")}), true);
    default:
        return make_result(json::array({
            text_block(std::format("error:timeout: no game ready after {} s", timeout)),
            text_block(dump(st))}), true, st);
    }
}

json tool_load_game(GameCommandQueue& q, const json& args) {
    auto name = arg_string(args, "name", true, 260);
    uint32_t next = q.state().load_counter + 1;
    auto r = q.execute(CommandType::LoadGame, name);
    if (is_error_text(r)) return text_result(r);
    return make_result(json::array({text_block(r), text_block(loading_hint(next, q.session_id()))}),
                       false);
}

json tool_new_game(GameCommandQueue& q, const json& args) {
    auto gamestart = arg_string(args, "gamestart", true, 100);
    for (char c : gamestart) {
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '_' || c == '-';
        if (!ok) throw ArgError{"'gamestart' may only contain letters, digits, '_' and '-'"};
    }
    double delay = arg_number(args, "delay", 0.1, 0, 10);
    uint32_t next = q.state().load_counter + 1;
    // The queue holds the command for `delay` before Lua calls NewGame.
    int delay_ms = (int)(delay * 1000);
    auto r = q.execute(CommandType::NewGame, gamestart, delay_ms + 15000, delay_ms);
    if (is_error_text(r)) return text_result(r);
    return make_result(json::array({text_block(r), text_block(loading_hint(next, q.session_id()))}),
                       false);
}

// The slots of the game's own save menu: save_001 ... save_010.
bool is_save_slot(const std::string& slot) {
    if (slot.size() != 8 || !starts_with(slot, "save_") || !is_digits(slot.substr(5)))
        return false;
    int n = std::stoi(slot.substr(5));
    return n >= 1 && n <= 10;
}

json tool_save_game(GameCommandQueue& q, const json& args) {
    auto slot = arg_string(args, "slot", true, 16);
    if (!is_save_slot(slot)) throw ArgError{"'slot' must be one of save_001 ... save_010"};
    auto name = arg_string(args, "name", false, 100);
    for (char c : name)
        if ((unsigned char)c < 0x20) throw ArgError{"'name' must not contain control characters"};
    bool overwrite = arg_bool(args, "overwrite", false);
    double timeout = arg_number(args, "timeout", 60, 5, 600);
    LongWait wait_slot;

    // The queue checks the slot on the UI thread right before Lua calls
    // SaveGame; Lua answers once the game reports the save finished, and the
    // queue confirms that the slot's file was written by it.
    auto r = q.execute(CommandType::SaveGame, slot + "|" + (overwrite ? "1" : "0") + "|" + name,
                       (int)(timeout * 1000));
    if (is_error_text(r)) return text_result(r);
    return text_result("ok:saved " + slot);
}

json tool_list_saves(GameCommandQueue& q, const json&) {
    auto r = q.execute(CommandType::ListSaves);
    if (!starts_with(r, "ok:")) return text_result(r);
    auto saves = json::parse(r.substr(3), nullptr, false);
    if (!saves.is_array()) return text_result("error:Lua returned an invalid save list");

    // First block: the original format, "ok:filename|location|rawtime||...".
    std::string legacy;
    for (const auto& s : saves) {
        auto str = [&](const char* k) {
            return s.is_object() && s.contains(k) && s[k].is_string() ? s[k].get<std::string>()
                                                                      : std::string();
        };
        std::string rawtime;
        if (s.is_object() && s.contains("rawtime") && s["rawtime"].is_number()) {
            double t = s["rawtime"].get<double>();
            rawtime = (t == std::floor(t)) ? std::to_string((long long)t) : dump(s["rawtime"]);
        }
        if (!legacy.empty()) legacy += "||";
        legacy += str("filename") + "|" + str("location") + "|" + rawtime;
    }
    legacy = saves.empty() ? "empty" : "ok:" + legacy;

    json structured = {{"saves", saves}};
    return make_result(json::array({text_block(legacy), text_block(dump(structured))}), false,
                       structured);
}

json tool_shutdown_game(GameCommandQueue& q, const json&) {
    return text_result(q.execute(CommandType::ShutdownGame));
}

json tool_execute_chat_command(GameCommandQueue& q, const json& args) {
    auto command = arg_string(args, "command", true, 1000);
    return text_result(q.execute(CommandType::ExecuteChatCommand, command));
}

json tool_raise_lua_event(GameCommandQueue& q, const json& args) {
    auto name = arg_event_name(args);
    if (starts_with(name, "x4mcp."))
        throw ArgError{"names starting with 'x4mcp.' are reserved for X4MCP itself"};
    if (starts_with(name, "x4native."))
        throw ArgError{"names starting with 'x4native.' are X4Native's lifecycle events"};
    return text_result(q.execute(CommandType::RaiseLuaEvent, event_payload(name, args)));
}

json tool_raise_event(GameCommandQueue& q, const json& args) {
    auto name = arg_event_name(args);
    if (starts_with(name, "x4mcp_"))
        throw ArgError{"names starting with 'x4mcp_' are reserved for X4MCP itself"};
    for (const char* own : kFrameworkEvents)
        if (name == own)
            throw ArgError{"'" + name + "' is raised by X4Native itself and cannot be raised here"};
    if (starts_with(name, "on_setting_changed:"))
        throw ArgError{"'" + name + "' is raised by X4Native itself and cannot be raised here"};
    return text_result(q.execute(CommandType::RaiseEvent, event_payload(name, args)));
}

json tool_read_log(GameCommandQueue&, const json& args) {
    auto source = arg_string(args, "source", true, 16);
    auto extension = arg_string(args, "extension", false, 64);
    auto file = arg_string(args, "file", false, 64);
    int lines = (int)arg_number(args, "lines", 100, 1, 2000, true);
    return text_result(read_log_tail(source, extension, file, lines));
}

std::string arg_stash_key(const json& args) {
    auto key = arg_string(args, "key", true, 256);
    if (starts_with(key, kStateStashPrefix))
        throw ArgError{std::format("keys starting with '{}' are reserved for X4MCP's game state",
                                   kStateStashPrefix)};
    return key;
}

json tool_stash_get(GameCommandQueue& q, const json& args) {
    auto r = q.execute(CommandType::StashGet, arg_stash_key(args));
    // The queue answers "value:<stored value>", "not_found" or an error. A
    // stored value is data: never an error, whatever it starts with.
    if (starts_with(r, "value:"))
        return make_result(json::array({text_block(r.substr(6))}), false);
    return text_result(r);
}

json tool_stash_set(GameCommandQueue& q, const json& args) {
    auto key = arg_stash_key(args);
    json param = {{"key", key}, {"value", arg_string(args, "value", false, 64 * 1024)}};
    return text_result(q.execute(CommandType::StashSet, dump(param)));
}

json tool_stash_delete(GameCommandQueue& q, const json& args) {
    return text_result(q.execute(CommandType::StashDelete, arg_stash_key(args)));
}

json tool_log(GameCommandQueue& q, const json& args) {
    auto filename = arg_string(args, "filename", false, 64);
    if (!filename.empty() && !is_plain_log_name(filename))
        throw ArgError{"'filename' must be a plain *.log or *.txt name (letters, digits, '_', '-', "
                       "'.'); the file is always in this extension's log folder"};
    auto level = arg_string(args, "level", false, 16);
    if (!level.empty() && level != "debug" && level != "info" && level != "warn" && level != "error")
        throw ArgError{"'level' must be debug, info, warn or error"};
    // One call writes one line: control characters, line breaks included,
    // are written as escapes.
    std::string message;
    for (char c : arg_string(args, "message", true, 64 * 1024)) {
        if (c == '\n') message += "\\n";
        else if (c == '\r') message += "\\r";
        else if ((unsigned char)c < 0x20 && c != '\t') message += std::format("\\x{:02x}", (int)c);
        else message += c;
    }
    json param = {{"message", message}, {"filename", filename}, {"level", level.empty() ? "info" : level}};
    return text_result(q.execute(CommandType::Log, dump(param)));
}

// ---------------------------------------------------------------------------
// Tool table
// ---------------------------------------------------------------------------
// ReadOnly: changes nothing. Additive: only adds (a log line).
// Destructive: may overwrite or lose state — clients can ask before calling.
enum class Effect { ReadOnly, Additive, Destructive };

struct Tool {
    const char* name;
    Effect effect;
    bool idempotent;
    json (*handler)(GameCommandQueue&, const json&);
    const char* description;
    json properties;
    std::vector<std::string> required;
};

json prop(const char* type, const char* description) {
    return {{"type", type}, {"description", description}};
}

const std::vector<Tool>& tools() {
    using enum Effect;
    static const std::vector<Tool> list = {
        {"is_game_loaded", ReadOnly, true, tool_is_game_loaded,
         "Check whether a game is loaded and its universe is ready. Answers 'true' or 'false'; "
         "while a load or new game is under way it answers 'false' with a note.",
         json::object(), {}},
        {"get_state", ReadOnly, true, tool_get_state,
         "Report the game state as JSON: state ('ready', 'loading' or 'no_game'), game_loaded, "
         "loading, load_counter (+1 each time a game becomes ready; tells a newly loaded game from "
         "the previous one), session_id (changes when the game is restarted, and load_counter starts "
         "again), player_id, is_startmenu, game_time, is_new_game, is_tutorial, gamestart, the "
         "X4MCP, X4Native and game versions, and the loaded X4Native extensions.",
         json::object(), {}},
        {"wait_for_game_loaded", ReadOnly, true, tool_wait_for_game_loaded,
         "Block until a game is loaded and its universe is ready, then return the state as JSON "
         "(see get_state). Pass min_load_counter and session_id to wait for a game newer than one "
         "you have seen; load_game and new_game say which values to pass. Loading restarts this "
         "MCP server, so a wait cannot span it: if the server shuts down while you wait, the call "
         "ends with 'error:game is reloading'. Then reconnect (retry until the server answers) and "
         "call wait_for_game_loaded again with the same arguments. At most 4 calls can wait at a "
         "time (wait_for_game_loaded and save_game together).",
         {{"timeout", prop("number", "Seconds to wait (1-600, default 60)")},
          {"min_load_counter", prop("integer", "Only return for a game whose load_counter is at "
                                               "least this (default 0: any loaded game)")},
          {"session_id", prop("string", "The session_id min_load_counter belongs to; if the game was "
                                        "restarted since, the call fails at once instead of waiting")}},
         {}},
        {"load_game", Destructive, false, tool_load_game,
         "Load a savegame by filename (e.g. 'save_001', 'quicksave', 'autosave_01'), by part of its "
         "displayed name or location, or 'latest' for the newest save. Unsaved progress is lost. "
         "Returns once the game has taken the load; the load then restarts this MCP server. "
         "Reconnect and call wait_for_game_loaded with the min_load_counter and session_id this "
         "call reports.",
         {{"name", prop("string", "Save filename, part of its name or location, or 'latest'")}},
         {"name"}},
        {"new_game", Destructive, false, tool_new_game,
         "Start a new game from a gamestart id (e.g. 'x4ep1_gamestart_tutorial1'; an unknown id is "
         "answered with the list of the ids the game's menu offers). Unsaved progress is lost. Like "
         "the game's own menus, the start is issued after a short delay. Caveats: the game silently "
         "ignored a new game requested a few frames after a load had finished, so wait a few seconds "
         "after wait_for_game_loaded before calling this and confirm with get_state (if the game "
         "ignores the request, the state goes back from 'loading' after about 30 s); tutorial "
         "starts cannot be saved. The new game restarts this MCP server: reconnect and call "
         "wait_for_game_loaded with the min_load_counter and session_id this call reports.",
         {{"gamestart", prop("string", "Gamestart id")},
          {"delay", prop("number", "Seconds to wait before starting (0-10, default 0.1)")}},
         {"gamestart"}},
        {"save_game", Destructive, false, tool_save_game,
         "Save the running game into one of the slots of the game's save menu, 'save_001' to "
         "'save_010'. A slot that already holds a save is only replaced when overwrite is true. "
         "Returns when the game reports this save as written (and its file is new), or with an "
         "error: the game reported a failure, or the timeout passed. Tutorial starts (and other "
         "starts the game does not allow to save) are refused.",
         {{"slot", prop("string", "'save_001' ... 'save_010'")},
          {"name", prop("string", "Name shown in the save menu (default: the game's own)")},
          {"overwrite", prop("boolean", "Replace an existing save in this slot (default false)")},
          {"timeout", prop("number", "Seconds to wait for the save to be written (5-600, default 60)")}},
         {"slot"}},
        {"list_saves", ReadOnly, true, tool_list_saves,
         "List savegames (up to 20, newest first). The first text block keeps the original format "
         "'ok:filename|location|rawtime||...' ('empty' when there are none); the second, and "
         "structuredContent, hold JSON {\"saves\":[{filename, name, description, location, time, "
         "rawtime, isonline}]}.",
         json::object(), {}},
        {"shutdown_game", Destructive, true, tool_shutdown_game,
         "Quit the X4 application. Unsaved progress is lost.",
         json::object(), {}},
        {"execute_chat_command", Destructive, false, tool_execute_chat_command,
         "Execute a chat/debug command as typed in the game's chat window after '/', e.g. "
         "'reloadui' or 'refreshmd'. The game does not report whether it knows the verb: "
         "'ok:<verb>' means the command was handed to it. 'reloadui' restarts this MCP server.",
         {{"command", prop("string", "The command, with or without the leading '/'")}},
         {"command"}},
        {"raise_lua_event", Destructive, false, tool_raise_lua_event,
         "Raise a Lua event, like the MD action <raise_lua_event>, to drive other extensions in "
         "tests: every Lua RegisterEvent(name, ...) handler receives param. This can trigger "
         "anything a Lua event can, including the game's own menu actions such as loading a save. "
         "Names starting with 'x4mcp.' (X4MCP's own) or 'x4native.' (X4Native's lifecycle events) "
         "are refused.",
         {{"name", prop("string", "Lua event name")},
          {"param", prop("string", "String passed to the handlers (optional)")}},
         {"name"}},
        {"raise_event", Destructive, false, tool_raise_event,
         "Raise an event on the X4Native C++ event bus to drive other extensions in tests: "
         "subscribers of name receive param as a C string (const char*), or null without param. "
         "Only for events whose subscribers expect a string or no data. The events X4Native itself "
         "raises (on_game_loaded, on_universe_ready, on_frame_update, on_game_save, ...) and names "
         "starting with 'x4mcp_' are refused.",
         {{"name", prop("string", "Event name")},
          {"param", prop("string", "String passed as the event data (optional)")}},
         {"name"}},
        {"read_log", ReadOnly, true, tool_read_log,
         "Return the last lines of a log. source 'x4native': the X4Native framework log. "
         "'extension': an X4Native extension's log, <profile>\\x4native\\<extension>\\<extension>.log, "
         "or another *.log / *.txt file in that folder named by file (e.g. one written by the log "
         "tool). 'game': the game's debuglog.txt (needs X4 started with -logfile debuglog.txt). "
         "Nothing else can be read. At most 64 KiB is returned.",
         {{"source", {{"type", "string"}, {"enum", json::array({"x4native", "extension", "game"})},
                      {"description", "Which log to read"}}},
          {"extension", prop("string", "Extension id for source 'extension' (default 'x4mcp')")},
          {"file", prop("string", "File name in the extension's log folder (default '<extension>.log')")},
          {"lines", prop("integer", "Number of lines from the end (1-2000, default 100)")}},
         {"source"}},
        {"stash_get", ReadOnly, true, tool_stash_get,
         "Retrieve a value from persistent stash (survives /reloadui and hot-reload, lost on game exit).",
         {{"key", prop("string", "The stash key to retrieve")}},
         {"key"}},
        {"stash_set", Destructive, true, tool_stash_set,
         "Store a value in persistent stash (survives /reloadui and hot-reload, lost on game exit).",
         {{"key", prop("string", "The stash key to store under")},
          {"value", prop("string", "The string value to store")}},
         {"key", "value"}},
        {"stash_delete", Destructive, true, tool_stash_delete,
         "Delete a key from persistent stash.",
         {{"key", prop("string", "The stash key to delete")}},
         {"key"}},
        {"log", Additive, false, tool_log,
         "Append one line to X4MCP's own log (<profile>\\x4native\\x4mcp\\x4mcp.log) or, with "
         "filename, to a *.log / *.txt file in the same folder. Line breaks and other control "
         "characters in message are written as escapes (\\n, \\r, \\xNN), so one call is one line. "
         "read_log with source 'extension' reads it back.",
         {{"message", prop("string", "The text of the line")},
          {"filename", prop("string", "Plain file name in X4MCP's log folder, e.g. 'debug.log' "
                                      "(default: X4MCP's own log)")},
          {"level", {{"type", "string"}, {"enum", json::array({"debug", "info", "warn", "error"})},
                     {"description", "Log level (default: 'info')"}}}},
         {"message"}},
    };
    return list;
}

json tools_list_json() {
    json out = json::array();
    for (const auto& t : tools()) {
        json annotations = {{"readOnlyHint", t.effect == Effect::ReadOnly}, {"openWorldHint", false}};
        if (t.effect != Effect::ReadOnly) {
            annotations["destructiveHint"] = t.effect == Effect::Destructive;
            annotations["idempotentHint"] = t.idempotent;
        }
        json schema = {{"type", "object"}, {"properties", t.properties}};
        if (!t.required.empty()) schema["required"] = t.required;
        out.push_back({{"name", t.name}, {"description", t.description},
                       {"inputSchema", schema}, {"annotations", annotations}});
    }
    return out;
}

json handle_initialize(const json& id, const json& params) {
    std::string requested = params.contains("protocolVersion") && params["protocolVersion"].is_string()
                          ? params["protocolVersion"].get<std::string>() : "";
    return make_response(id, {
        {"protocolVersion", is_supported_version(requested) ? requested : kProtocolVersions[0]},
        {"capabilities", {{"tools", {{"listChanged", false}}}}},
        {"serverInfo", {{"name", "x4mcp"}, {"version", kX4mcpVersion}}},
        {"instructions", kServerInstructions},
    });
}

json handle_tools_call(const json& id, const json& params, GameCommandQueue& commands) {
    if (!params.contains("name") || !params["name"].is_string())
        return make_error(id, -32602, "tools/call needs a tool name");
    auto name = params["name"].get<std::string>();
    json args = params.contains("arguments") ? params["arguments"] : json::object();
    if (args.is_null()) args = json::object();
    if (!args.is_object()) return make_error(id, -32602, "arguments must be an object");

    for (const auto& t : tools()) {
        if (name != t.name) continue;
        try {
            return make_response(id, t.handler(commands, args));
        } catch (const ArgError& e) {
            return make_response(id, text_result("error: " + e.message));
        }
    }
    return make_error(id, -32602, "Unknown tool: " + name);
}

json id_of(const json& msg) {
    return msg.is_object() && msg.contains("id") ? msg["id"] : json();
}

// One JSON-RPC message. Returns nothing for a valid notification and for a
// response sent by the client: those are acknowledged with 202 and no body.
std::optional<json> handle_message(const json& msg, GameCommandQueue& commands) {
    if (!msg.is_object() || !msg.contains("jsonrpc") || msg["jsonrpc"] != "2.0")
        return make_error(id_of(msg), -32600, "Invalid Request");
    bool has_id = msg.contains("id");
    if (!msg.contains("method")) {
        if (has_id && (msg.contains("result") || msg.contains("error"))) return std::nullopt;
        return make_error(id_of(msg), -32600, "Invalid Request");
    }
    if (!msg["method"].is_string()) return make_error(id_of(msg), -32600, "Invalid Request");
    if (!has_id) return std::nullopt;   // notification, e.g. notifications/initialized
    const json& id = msg["id"];
    auto method = msg["method"].get<std::string>();
    json params = msg.contains("params") ? msg["params"] : json::object();
    if (params.is_null()) params = json::object();
    if (!params.is_object()) return make_error(id, -32602, "params must be an object");

    try {
        if (method == "initialize") return handle_initialize(id, params);
        if (method == "ping") return make_response(id, json::object());
        if (method == "tools/list") return make_response(id, {{"tools", tools_list_json()}});
        if (method == "tools/call") return handle_tools_call(id, params, commands);
    } catch (const std::exception& e) {
        return make_error(id, -32603, std::string("Internal error: ") + e.what());
    }
    return make_error(id, -32601, "Method not found: " + method);
}

bool contains_initialize(const json& body) {
    auto is_init = [](const json& m) {
        return m.is_object() && m.contains("method") && m["method"] == "initialize";
    };
    if (body.is_array()) return std::any_of(body.begin(), body.end(), is_init);
    return is_init(body);
}

void set_json(httplib::Response& res, const json& body) {
    res.set_content(dump(body), "application/json");
}

// Refusal with a JSON-RPC error body that has no request id.
void refuse(httplib::Response& res, int status, const std::string& message) {
    res.status = status;
    set_json(res, make_error(nullptr, -32600, message));
}

// ---------------------------------------------------------------------------
// GuardedServer — an httplib::Server whose connections
//   - may take at most kRequestReadLimit to send one request, and at most
//     kMaxHeaderBytes for its request line and headers (httplib limits the
//     length of each header line, but neither their number nor the time);
//   - wait for the client in short steps, so a stop ends every wait at once
//     instead of after a read or write timeout;
//   - are listed, so a stop can shut down the ones still open.
// It repeats the work of httplib's own Server::process_and_close_socket
// (cpp-httplib 0.18.3) with its own stream in place of httplib's
// SocketStream; check both again when httplib is updated.
// ---------------------------------------------------------------------------
class GuardedServer final : public httplib::Server {
public:
    // Reads fail from now on (within one wait step).
    void begin_stop() { stopping_ = true; }

    // Writes fail too, and every open connection is shut down.
    void close_connections() {
        closing_ = true;
        std::lock_guard lock(mutex_);
        for (socket_t sock : connections_) ::shutdown(sock, SD_BOTH);
    }

private:
    static constexpr long kWaitStepUsec = 50'000;
    static constexpr size_t kWriteChunk = 16 * 1024;

    // The connection as one request sees it. Reads and writes as httplib's
    // SocketStream does them (with a small read buffer), but every wait for
    // the client happens in kWaitStepUsec steps that check for a stop and for
    // the time limit.
    class RequestStream final : public httplib::Stream {
    public:
        RequestStream(socket_t sock, const GuardedServer& server)
            : sock_(sock), server_(server), deadline_(Clock::now() + kRequestReadLimit) {}

        // The request line and headers are in. httplib's payload limit
        // refuses a body over kMaxBodyBytes (it reads past it unstored); the
        // new budget ends a request that keeps sending regardless.
        void headers_read() { budget_ = kMaxRequestBytes; }

        bool is_readable() const override { return off_ < size_ || wait(false); }
        bool is_writable() const override {
            return wait(true) && httplib::detail::is_socket_alive(sock_);
        }

        ssize_t read(char* ptr, size_t size) override {
            if (budget_ == 0) return -1;
            size = std::min({size, budget_, size_t(INT_MAX)});
            if (off_ == size_) {
                if (!wait(false)) return -1;
                auto n = httplib::detail::read_socket(sock_, buf_, sizeof(buf_), 0);
                if (n <= 0) return n;
                off_ = 0;
                size_ = (size_t)n;
            }
            size_t n = std::min(size, size_ - off_);
            std::memcpy(ptr, buf_ + off_, n);
            off_ += n;
            budget_ -= n;
            return (ssize_t)n;
        }

        using httplib::Stream::write;
        ssize_t write(const char* ptr, size_t size) override {
            if (!is_writable()) return -1;
            return httplib::detail::send_socket(sock_, ptr, std::min(size, kWriteChunk), 0);
        }

        void get_remote_ip_and_port(std::string& ip, int& port) const override {
            httplib::detail::get_remote_ip_and_port(sock_, ip, port);
        }
        void get_local_ip_and_port(std::string& ip, int& port) const override {
            httplib::detail::get_local_ip_and_port(sock_, ip, port);
        }
        socket_t socket() const override { return sock_; }

    private:
        using Clock = std::chrono::steady_clock;

        // Waits until the socket can be read (or written), the server stops,
        // or the time is up: the request's deadline for reading, the write
        // timeout for writing.
        bool wait(bool for_write) const {
            auto until = for_write ? Clock::now() + std::chrono::seconds(kWriteTimeoutSec) : deadline_;
            for (;;) {
                if (for_write ? server_.closing_.load() : server_.stopping_.load()) return false;
                if (Clock::now() > until) return false;
                auto r = for_write ? httplib::detail::select_write(sock_, 0, kWaitStepUsec)
                                   : httplib::detail::select_read(sock_, 0, kWaitStepUsec);
                if (r != 0) return r > 0;
            }
        }

        socket_t sock_;
        const GuardedServer& server_;
        Clock::time_point deadline_;
        size_t budget_ = kMaxHeaderBytes;   // bytes this request may still send
        char buf_[4096];
        size_t off_ = 0, size_ = 0;
    };

    bool process_and_close_socket(socket_t sock) override {
        {
            std::lock_guard lock(mutex_);
            connections_.insert(sock);
        }
        std::string remote_addr, local_addr;
        int remote_port = 0, local_port = 0;
        httplib::detail::get_remote_ip_and_port(sock, remote_addr, remote_port);
        httplib::detail::get_local_ip_and_port(sock, local_addr, local_port);

        // keep_alive() inside waits for each further request, at most the
        // keep-alive timeout, and ends at once when the listening socket closes.
        bool ret = httplib::detail::process_server_socket_core(
            svr_sock_, sock, keep_alive_max_count_, keep_alive_timeout_sec_,
            [&](bool close_connection, bool& connection_closed) {
                RequestStream request(sock, *this);
                return process_request(request, remote_addr, remote_port, local_addr, local_port,
                                       close_connection, connection_closed,
                                       [&](httplib::Request&) { request.headers_read(); });
            });

        // Removed from the list (under the lock) before the socket is closed,
        // so close_connections() never touches a closed, reused handle.
        {
            std::lock_guard lock(mutex_);
            connections_.erase(sock);
        }
        httplib::detail::shutdown_socket(sock);
        httplib::detail::close_socket(sock);
        return ret;
    }

    std::mutex mutex_;
    std::unordered_set<socket_t> connections_;
    std::atomic<bool> stopping_{false};
    std::atomic<bool> closing_{false};
};

} // namespace

// ---------------------------------------------------------------------------
// Server
// ---------------------------------------------------------------------------
struct McpServer::Impl {
    std::mutex mutex;                          // guards server
    std::condition_variable wake;              // ends a bind-retry wait on stop
    std::unique_ptr<GuardedServer> server;     // the bound server, once bound
    std::atomic<int> rejections_logged{0};

    void log_rejection(const httplib::Request& req, const char* why) {
        int n = ++rejections_logged;
        if (n <= kMaxLoggedRejections) {
            x4n::log::warn("MCP request refused ({}): {} {}", why, req.method, req.path);
        } else if (n == kMaxLoggedRejections + 1) {
            x4n::log::warn("MCP: further refused requests are not logged");
        }
    }
};

McpServer::McpServer(GameCommandQueue& commands, Config config)
    : commands_(commands), config_(std::move(config)), impl_(std::make_unique<Impl>()) {}

McpServer::~McpServer() {
    stop();
}

bool McpServer::start() {
    if (server_thread_.joinable()) return true;

    loopback_ = is_loopback_bind(config_.bind_address);
    if (!config_.auth_token.empty() && !token_is_usable(config_.auth_token)) {
        x4n::log::error("MCP server not started: auth_token in x4mcp_config.json may only contain "
                        "visible ASCII characters (no spaces)");
        return false;
    }
    if (!loopback_ && config_.auth_token.empty()) {
        x4n::log::error("MCP server not started: bind_address '{}' is not a loopback address, which "
                        "would let other machines control the game. Set auth_token in "
                        "x4mcp_config.json, or bind to 127.0.0.1.", config_.bind_address);
        return false;
    }
    if (!config_.auth_token.empty() && config_.auth_token.size() < 16) {
        x4n::log::warn("MCP: auth_token is shorter than 16 characters; use a long random token");
    }

    stop_requested_ = false;
    server_thread_ = std::thread([this] { run(); });
    return true;
}

void McpServer::run() {
    // A fresh httplib server per bind attempt: after a failed bind an
    // httplib::Server refuses to bind again.
    auto make_server = [this] {
        auto server = std::make_unique<GuardedServer>();
        server->set_payload_max_length(kMaxBodyBytes);
        server->set_read_timeout(kReadTimeoutSec, 0);
        server->set_write_timeout(kWriteTimeoutSec, 0);
        server->set_keep_alive_timeout(kKeepAliveSec);
        server->new_task_queue = [] {
            return new httplib::ThreadPool(kWorkerThreads, kMaxQueuedConnections);
        };

        // Host and Origin checks for every route. They run inside the
        // handlers, after httplib has read the request body: a refusal sent
        // before that (e.g. from a pre-routing handler) leaves unread bytes,
        // and Windows may then reset the connection before the client reads
        // the 403.
        auto allowed = [this](const httplib::Request& req, httplib::Response& res) {
            if (loopback_ && !host_header_ok(req.get_header_value("Host"), config_.port)) {
                impl_->log_rejection(req, "Host header");
                refuse(res, 403, "Host header must name this server on loopback or localhost");
                return false;
            }
            if (req.has_header("Origin")) {
                auto origin = req.get_header_value("Origin");
                bool listed = std::any_of(config_.allowed_origins.begin(), config_.allowed_origins.end(),
                                          [&](const std::string& o) { return lower(o) == lower(origin); });
                if (!listed) {
                    impl_->log_rejection(req, "Origin");
                    refuse(res, 403, "Origin not allowed");
                    return false;
                }
                res.set_header("Access-Control-Allow-Origin", origin);
                res.set_header("Vary", "Origin");
            }
            return true;
        };

        server->Post("/mcp", [this, allowed](const httplib::Request& req, httplib::Response& res) {
            if (!allowed(req, res)) return;
            if (!config_.auth_token.empty() &&
                !bearer_token_matches(req.get_header_value("Authorization"), config_.auth_token)) {
                impl_->log_rejection(req, "missing or wrong bearer token");
                res.set_header("WWW-Authenticate", "Bearer");
                refuse(res, 401, "Missing or invalid bearer token");
                return;
            }
            if (!is_json_content_type(req.get_header_value("Content-Type"))) {
                refuse(res, 415, "Content-Type must be application/json");
                return;
            }
            auto body = json::parse(req.body, nullptr, false);
            if (body.is_discarded()) {
                res.status = 400;
                set_json(res, make_error(nullptr, -32700, "Parse error"));
                return;
            }
            // After initialize, clients name the negotiated version in a header.
            if (req.has_header("MCP-Protocol-Version") && !contains_initialize(body)) {
                auto v = req.get_header_value("MCP-Protocol-Version");
                if (!is_supported_version(v)) {
                    refuse(res, 400, "Unsupported MCP-Protocol-Version: " + v);
                    return;
                }
            }

            if (!body.is_array()) {
                auto r = handle_message(body, commands_);
                if (!r) {
                    res.status = 202;
                    return;
                }
                // A message without an id that could not be accepted (a
                // malformed notification) gets an HTTP error, not 200.
                if (!body.is_object() || !body.contains("id")) res.status = 400;
                set_json(res, *r);
                return;
            }

            // JSON-RPC batch (protocol 2025-03-26): a few entries, and a
            // bounded answer.
            if (body.empty() || body.size() > kMaxBatchEntries) {
                refuse(res, 400, std::format("A batch must have 1 to {} entries", kMaxBatchEntries));
                return;
            }
            json reply = json::array();
            size_t reply_bytes = 0;
            for (const auto& msg : body) {
                if (reply_bytes > kMaxBatchResponseBytes) {
                    // Not run: the answer is already too large.
                    if (msg.is_object() && msg.contains("id") && msg.contains("method"))
                        reply.push_back(make_error(msg["id"], -32603, std::format(
                            "Not run: the batch's answer exceeds {} KiB; send this request on its own",
                            kMaxBatchResponseBytes / 1024)));
                    continue;
                }
                if (auto r = handle_message(msg, commands_)) {
                    reply_bytes += dump(*r).size();
                    reply.push_back(std::move(*r));
                }
            }
            if (reply.empty()) {
                res.status = 202;
                return;
            }
            set_json(res, reply);
        });

        // No server-sent event stream and no sessions.
        auto not_allowed = [allowed](const httplib::Request& req, httplib::Response& res) {
            if (!allowed(req, res)) return;
            res.set_header("Allow", "POST");
            refuse(res, 405, "Method not allowed; use POST");
        };
        server->Get("/mcp", not_allowed);
        server->Delete("/mcp", not_allowed);

        // CORS preflight from an allowed origin.
        server->Options("/mcp", [allowed](const httplib::Request& req, httplib::Response& res) {
            if (!allowed(req, res)) return;
            res.status = 204;
            res.set_header("Allow", "POST, OPTIONS");
            if (req.has_header("Origin")) {
                res.set_header("Access-Control-Allow-Methods", "POST");
                res.set_header("Access-Control-Allow-Headers",
                               "Content-Type, Authorization, MCP-Protocol-Version, Mcp-Session-Id");
                res.set_header("Access-Control-Max-Age", "600");
            }
        });

        server->Get("/health", [allowed](const httplib::Request& req, httplib::Response& res) {
            if (!allowed(req, res)) return;
            res.set_content(R"({"status":"ok"})", "application/json");
        });
        return server;
    };

    const int attempts = (int)std::size(kBindRetryDelaysMs) + 1;
    GuardedServer* bound = nullptr;
    for (int attempt = 1; attempt <= attempts && !stop_requested_; ++attempt) {
        auto server = make_server();
        if (server->bind_to_port(config_.bind_address, config_.port)) {
            std::lock_guard lock(impl_->mutex);
            impl_->server = std::move(server);
            bound = impl_->server.get();
            x4n::log::info("MCP server listening on {}:{}{}", config_.bind_address, config_.port,
                           attempt > 1 ? std::format(" (bound on attempt {})", attempt) : "");
            break;
        }
        if (attempt == attempts) {
            x4n::log::error("MCP server could not bind {}:{} after {} attempts; giving up "
                            "(port in use by another program?)",
                            config_.bind_address, config_.port, attempts);
            break;
        }
        int delay = kBindRetryDelaysMs[attempt - 1];
        x4n::log::warn("MCP server could not bind {}:{} (attempt {}/{}); retrying in {} ms",
                       config_.bind_address, config_.port, attempt, attempts, delay);
        std::unique_lock lock(impl_->mutex);
        impl_->wake.wait_for(lock, std::chrono::milliseconds(delay),
                             [this] { return stop_requested_.load(); });
    }

    // Serve until stop(). Even when stop was requested meanwhile, listen on
    // the bound socket: stopping a listening server is what closes it.
    if (bound) bound->listen_after_bind();
}

void McpServer::stop() {
    if (!server_thread_.joinable()) return;
    {
        std::lock_guard lock(impl_->mutex);
        stop_requested_ = true;
    }
    impl_->wake.notify_all();

    // Wait on the thread handle, not on a flag: the handle is signalled even
    // when the thread was killed (as at process exit).
    HANDLE thread = server_thread_.native_handle();
    auto finished_within = [thread](DWORD ms) { return WaitForSingleObject(thread, ms) == WAIT_OBJECT_0; };

    // The thread may still be binding or about to listen: wait until the
    // server runs (then stop it) or the thread has ended.
    GuardedServer* server = nullptr;
    while (!finished_within(2)) {
        std::lock_guard lock(impl_->mutex);
        if (impl_->server && impl_->server->is_running()) {
            server = impl_->server.get();
            break;
        }
    }
    if (server) {
        server->begin_stop();             // requests still being read are dropped
        server->stop();                   // closes the listening socket
        // Answers in flight (the queue has just answered every waiting call)
        // get a moment to go out; then every connection is ended.
        if (!finished_within(300)) {
            server->close_connections();
            // Waits now end within one wait step; only a send that blocked
            // already can take up to the write timeout.
            // The thread must end before this DLL may be unloaded, so if it
            // does not, say so and keep waiting.
            if (!finished_within(10000))
                x4n::log::error("MCP server: a connection is still being served 10 s after stop");
            finished_within(INFINITE);
        }
    }
    server_thread_.join();
    x4n::log::info("MCP server stopped");
}

} // namespace x4mcp
