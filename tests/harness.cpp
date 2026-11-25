// ---------------------------------------------------------------------------
// harness.cpp — standalone test harness for the X4MCP server
//
// Hosts McpServer and GameCommandQueue in a console program with a fake
// X4NativeAPI: Lua events raised by the queue go to a fake "Lua" that the
// tests control (answer as x4mcp.lua does, answer something else, or hold the
// request and answer later), C++ events and log lines are recorded, the
// stash is a map. The main thread plays the game's UI thread: it pumps the
// queue every 2 ms and runs posted tasks. Tests run on a second thread and
// talk to the server over real HTTP, or over raw sockets where a client has
// to misbehave.
//
// Usage: x4mcp_harness [work dir]   (default: %TEMP%\x4mcp_harness)
// The work dir gets a fake profile folder (save\, x4native\ logs).
// ---------------------------------------------------------------------------
#include <x4native.h>

#include <httplib.h>
#include <nlohmann/json.hpp>
#include <psapi.h>

#include "config.h"
#include "game_commands.h"
#include "game_files.h"
#include "mcp_server.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using json = nlohmann::json;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

static long long ms_since(Clock::time_point t) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t).count();
}

// ---------------------------------------------------------------------------
// Fake X4Native
// ---------------------------------------------------------------------------
namespace fake {

struct LuaEvent { std::string name, param; Clock::time_point when; };

std::mutex mu;                                            // guards everything below
std::map<std::string, std::string> stash;                 // "ns/key" -> bytes
std::vector<std::string> log_lines;
std::vector<LuaEvent> lua_events;
std::vector<std::pair<std::string, std::string>> cpp_events;   // name, data or "<null>"
struct Held { std::string event, payload; };
std::map<std::string, Held> held;                         // request id -> held request
std::string save_folder;
fs::path save_dir;

// Decides how fake Lua answers a request: a result string, or nullopt to hold
// it. Runs on the UI thread inside raise_lua_event, like real Lua. Without a
// responder, lua_like() answers.
std::function<std::optional<std::string>(const std::string& event, const std::string& payload)> responder;

std::atomic<uint64_t> player{0};
std::atomic<bool> startmenu{false};
std::atomic<bool> save_list_ready{true};
x4mcp::GameCommandQueue* queue = nullptr;                 // UI thread only

// What extension/ui/x4mcp.lua answers, for the requests the tests do not
// script themselves.
std::optional<std::string> lua_like(const std::string& ev, const std::string& payload) {
    if (ev == "x4mcp.get_state") {
        uint64_t pid = player.load();
        json j = {{"player_id", pid}, {"is_startmenu", startmenu.load()}};
        if (pid != 0) {
            j["game_time"] = 1234.5;
            j["is_new_game"] = false;
            j["is_tutorial"] = false;
            j["gamestart"] = "x4ep1_gamestart_argon";
        }
        j["extensions"] = json::array({{{"id", "x4native"}}, {{"id", "x4mcp"}}});
        return "ok:" + j.dump();
    }
    if (ev == "x4mcp.list_saves") return "ok:[]";
    if (ev == "x4mcp.chat_command") return "ok:" + payload.substr(0, payload.find(' '));
    if (ev == "x4mcp.load_game" || ev == "x4mcp.new_game") {
        queue->on_loading(true);   // x4mcp.lua raises x4mcp.loading "1" before the call
        return "ok:" + payload;
    }
    if (ev == "x4mcp.save_game") {
        // The game writes the slot, then reports gameSaved(true).
        std::string slot = payload.substr(0, payload.find('|'));
        std::ofstream(save_dir / (slot + ".xml.gz")) << "saved";
        return "ok:" + slot;
    }
    return "ok";
}

int subscribe(const char*, X4NativeEventCallback, void*, void*) { return 1; }
void unsubscribe(int) {}

void raise_event(const char* name, void* data) {
    std::lock_guard lock(mu);
    cpp_events.emplace_back(name, data ? static_cast<const char*>(data) : "<null>");
}

int raise_lua_event(const char* name, const char* param) {
    std::string ev = name, p = param ? param : "";
    decltype(responder) respond;
    {
        std::lock_guard lock(mu);
        lua_events.push_back({ev, p, Clock::now()});
        if (ev == "x4mcp.cancel" || !ev.starts_with("x4mcp.")) return 0;
        respond = responder;
    }
    auto bar = p.find('|');
    std::string id = p.substr(0, bar);
    std::string payload = bar == std::string::npos ? "" : p.substr(bar + 1);
    // The responder may call back into the queue (as real Lua does), so no
    // harness lock is held while it runs.
    auto answer = respond ? respond(ev, payload) : lua_like(ev, payload);
    if (!answer) {
        std::lock_guard lock(mu);
        held[id] = {ev, payload};
        return 0;
    }
    if (queue) queue->on_lua_result((id + "|" + *answer).c_str());
    return 0;
}

int register_lua_bridge(const char*, const char*) { return 0; }

void log(int level, const char* message) {
    static const char* names[] = {"debug", "info", "warn", "error"};
    std::lock_guard lock(mu);
    log_lines.emplace_back(message);
    std::printf("      [x4mcp %s] %s\n", names[level & 3], message);
}

const char* game_version() { return "9.00 (harness)"; }
const char* x4native_version() { return "harness"; }
void* resolve_internal(const char*) { return nullptr; }

int stash_set(const char* ns, const char* key, const void* data, uint32_t size) {
    std::lock_guard lock(mu);
    stash[std::string(ns) + "/" + key] = std::string(static_cast<const char*>(data), size);
    return 1;
}
const void* stash_get(const char* ns, const char* key, uint32_t* out_size) {
    std::lock_guard lock(mu);
    auto it = stash.find(std::string(ns) + "/" + key);
    if (it == stash.end()) return nullptr;
    if (out_size) *out_size = (uint32_t)it->second.size();
    return it->second.data();
}
int stash_remove(const char* ns, const char* key) {
    std::lock_guard lock(mu);
    return stash.erase(std::string(ns) + "/" + key) ? 1 : 0;
}
void stash_clear(const char*) {}

X4GameFunctions game{};
X4NativeAPI api{};

void install(const std::string& extension_path) {
    game.GetPlayerID = []() -> UniverseID { return player.load(); };
    game.GetSaveFolderPath = []() -> const char* { return save_folder.c_str(); };
    game.IsStartmenu = []() -> bool { return startmenu.load(); };
    game.IsSaveListLoadingComplete = []() -> bool { return save_list_ready.load(); };

    static std::string ext_path = extension_path;
    api.api_version = X4NATIVE_API_VERSION;
    api.subscribe = subscribe;
    api.unsubscribe = unsubscribe;
    api.raise_event = raise_event;
    api.raise_lua_event = raise_lua_event;
    api.register_lua_bridge = register_lua_bridge;
    api.log = log;
    api.get_game_version = game_version;
    api.get_x4native_version = x4native_version;
    api.extension_path = ext_path.c_str();
    api.game = &game;
    api.resolve_internal = resolve_internal;
    api.stash_set = stash_set;
    api.stash_get = stash_get;
    api.stash_remove = stash_remove;
    api.stash_clear = stash_clear;
    api._ext_id = "x4mcp";
    api._ext_display_name = "X4MCP";
    x4n::detail::g_api = &api;
}

bool log_contains(const std::string& text) {
    std::lock_guard lock(mu);
    for (auto& l : log_lines)
        if (l.find(text) != std::string::npos) return true;
    return false;
}

size_t lua_event_count(const std::string& name) {
    std::lock_guard lock(mu);
    return std::count_if(lua_events.begin(), lua_events.end(), [&](auto& e) { return e.name == name; });
}

std::optional<LuaEvent> last_lua_event(const std::string& name) {
    std::lock_guard lock(mu);
    for (auto it = lua_events.rbegin(); it != lua_events.rend(); ++it)
        if (it->name == name) return *it;
    return std::nullopt;
}

} // namespace fake

// ---------------------------------------------------------------------------
// The "UI thread": the main thread runs posted tasks and pumps the queue.
// ---------------------------------------------------------------------------
std::mutex g_task_mu;
std::deque<std::function<void()>> g_tasks;
std::atomic<bool> g_pumping{true};
std::atomic<bool> g_done{false};

template <class F>
auto on_ui(F f) -> decltype(f()) {
    using R = decltype(f());
    auto task = std::make_shared<std::packaged_task<R()>>(std::move(f));
    auto fut = task->get_future();
    {
        std::lock_guard lock(g_task_mu);
        g_tasks.emplace_back([task] { (*task)(); });
    }
    return fut.get();
}

void ui_loop() {
    while (!g_done) {
        std::deque<std::function<void()>> tasks;
        {
            std::lock_guard lock(g_task_mu);
            tasks.swap(g_tasks);
        }
        for (auto& t : tasks) t();
        if (g_pumping && fake::queue) {
            fake::queue->on_frame();
            fake::queue->process_pending();
        }
        std::this_thread::sleep_for(2ms);
    }
}

// One "DLL instance": what X4N_EXTENSION creates and X4N_SHUTDOWN destroys.
std::unique_ptr<x4mcp::GameCommandQueue> g_queue;
std::unique_ptr<x4mcp::McpServer> g_server;

bool start_instance(x4mcp::Config cfg) {
    return on_ui([&] {
        g_queue = std::make_unique<x4mcp::GameCommandQueue>(1500, 1000);
        g_queue->set_versions("harness", "9.00 (harness)");
        g_queue->restore_state();
        fake::queue = g_queue.get();
        g_server = std::make_unique<x4mcp::McpServer>(*g_queue, cfg);
        if (!g_server->start()) {
            g_server.reset();
            return false;
        }
        return true;
    });
}

// Like X4N_SHUTDOWN. Returns how long it blocked the UI thread.
long long stop_instance() {
    return on_ui([] {
        auto t0 = Clock::now();
        if (g_queue) g_queue->shutdown(x4mcp::kReloadingError);
        if (g_server) g_server->stop();
        auto ms = ms_since(t0);
        g_server.reset();
        fake::queue = nullptr;
        g_queue.reset();
        return ms;
    });
}

// ---------------------------------------------------------------------------
// HTTP helpers
// ---------------------------------------------------------------------------
struct Reply {
    int status = 0;
    std::string body;
    httplib::Headers headers;
    std::string header(const char* name) const {
        auto it = headers.find(name);
        return it == headers.end() ? "" : it->second;
    }
};

Reply send(int port, const std::string& method, const std::string& path, const std::string& body,
           httplib::Headers headers = {}, const char* content_type = "application/json") {
    httplib::Client cli("127.0.0.1", port);
    cli.set_read_timeout(90, 0);
    httplib::Result r;
    if (method == "POST") r = cli.Post(path, headers, body, content_type);
    else if (method == "GET") r = cli.Get(path, headers);
    else if (method == "DELETE") r = cli.Delete(path, headers);
    else if (method == "OPTIONS") r = cli.Options(path, headers);
    if (!r) return {};
    return {r->status, r->body, r->headers};
}

std::atomic<int> g_rpc_id{1};

json rpc_body(const std::string& method, json params) {
    return {{"jsonrpc", "2.0"}, {"id", g_rpc_id++}, {"method", method}, {"params", std::move(params)}};
}

json rpc(int port, const std::string& method, json params = json::object(), httplib::Headers h = {}) {
    auto r = send(port, "POST", "/mcp", rpc_body(method, std::move(params)).dump(), h);
    auto j = json::parse(r.body, nullptr, false);
    return j.is_discarded() ? json{{"http_status", r.status}, {"raw", r.body}} : j;
}

// Returns the tool result object.
json call(int port, const std::string& tool, json args = json::object(), httplib::Headers h = {}) {
    auto j = rpc(port, "tools/call", {{"name", tool}, {"arguments", std::move(args)}}, h);
    return j.contains("result") ? j["result"] : j;
}

std::string text(const json& result, size_t block = 0) {
    if (!result.contains("content") || result["content"].size() <= block) return "<no content>";
    return result["content"][block].value("text", "");
}

bool is_error(const json& result) { return result.value("isError", false); }

SOCKET raw_connect(int port) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons((u_short)port);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(s, (sockaddr*)&a, sizeof(a)) != 0) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    return s;
}

bool send_all(SOCKET s, const std::string& d) {
    size_t off = 0;
    while (off < d.size()) {
        int n = ::send(s, d.data() + off, (int)(d.size() - off), 0);
        if (n <= 0) return false;
        off += (size_t)n;
    }
    return true;
}

size_t private_mb() {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pmc, sizeof(pmc));
    return pmc.PrivateUsage / (1024 * 1024);
}

// ---------------------------------------------------------------------------
// Checks
// ---------------------------------------------------------------------------
int g_pass = 0, g_fail = 0;

void check(bool ok, const std::string& what, const std::string& detail = "") {
    (ok ? g_pass : g_fail)++;
    std::printf("%s  %s%s%s\n", ok ? "PASS" : "FAIL", what.c_str(),
                detail.empty() ? "" : "  -- ", detail.c_str());
    std::fflush(stdout);
}

void section(const char* name) { std::printf("\n== %s ==\n", name); std::fflush(stdout); }

bool wait_for(std::function<bool()> cond, std::chrono::milliseconds timeout) {
    auto end = Clock::now() + timeout;
    while (Clock::now() < end) {
        if (cond()) return true;
        std::this_thread::sleep_for(10ms);
    }
    return cond();
}

bool wait_healthy(int port) {
    return wait_for([&] { return send(port, "GET", "/health", "").status == 200; }, 12s);
}

x4mcp::Config loopback_config(int port) {
    x4mcp::Config c;
    c.port = (uint16_t)port;
    c.bind_address = "127.0.0.1";
    return c;
}

std::string short_body(const std::string& s) { return s.size() > 160 ? s.substr(0, 160) + "..." : s; }

void clear_held() {
    std::lock_guard lock(fake::mu);
    fake::held.clear();
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------
void test_security(int port) {
    section("HTTP checks: Content-Type, Origin, Host, methods, size");
    auto ping = rpc_body("ping", json::object()).dump();

    auto r = send(port, "POST", "/mcp", ping, {}, "text/plain");
    check(r.status == 415, "POST /mcp with Content-Type text/plain -> 415", std::to_string(r.status));

    r = send(port, "POST", "/mcp", ping, {}, "application/json; charset=utf-8");
    check(r.status == 200, "POST /mcp with application/json; charset=utf-8 -> 200", std::to_string(r.status));

    r = send(port, "POST", "/mcp", ping, {{"Origin", "http://evil.test"}});
    check(r.status == 403, "foreign Origin -> 403", std::to_string(r.status) + " " + short_body(r.body));

    r = send(port, "POST", "/mcp", ping, {{"Origin", "http://allowed.test"}});
    check(r.status == 200 && r.header("Access-Control-Allow-Origin") == "http://allowed.test",
          "allow-listed Origin -> 200 with Access-Control-Allow-Origin",
          std::to_string(r.status) + " ACAO=" + r.header("Access-Control-Allow-Origin"));

    r = send(port, "OPTIONS", "/mcp", "", {{"Origin", "http://allowed.test"},
                                           {"Access-Control-Request-Method", "POST"}});
    check(r.status == 204 && r.header("Access-Control-Allow-Methods") == "POST",
          "CORS preflight from allow-listed Origin -> 204", std::to_string(r.status));

    r = send(port, "OPTIONS", "/mcp", "", {{"Origin", "http://evil.test"}});
    check(r.status == 403, "CORS preflight from foreign Origin -> 403", std::to_string(r.status));

    r = send(port, "POST", "/mcp", ping, {{"Host", "evil.test:" + std::to_string(port)}});
    check(r.status == 403, "Host evil.test:<port> (DNS rebinding) -> 403", std::to_string(r.status));

    r = send(port, "POST", "/mcp", ping, {{"Host", "127.0.0.1:" + std::to_string(port + 1)}});
    check(r.status == 403, "Host with the wrong port -> 403", std::to_string(r.status));

    r = send(port, "POST", "/mcp", ping, {{"Host", "localhost:" + std::to_string(port)}});
    check(r.status == 200, "Host localhost:<port> -> 200", std::to_string(r.status));

    r = send(port, "POST", "/mcp", ping, {{"Host", "[::1]:" + std::to_string(port)}});
    check(r.status == 200, "Host [::1]:<port> -> 200", std::to_string(r.status));

    r = send(port, "GET", "/health", "", {{"Origin", "http://evil.test"}});
    check(r.status == 403, "GET /health with foreign Origin -> 403", std::to_string(r.status));

    r = send(port, "GET", "/mcp", "");
    check(r.status == 405 && r.header("Allow") == "POST", "GET /mcp -> 405, Allow: POST",
          std::to_string(r.status) + " Allow=" + r.header("Allow"));

    r = send(port, "DELETE", "/mcp", "");
    check(r.status == 405 && r.header("Allow") == "POST", "DELETE /mcp -> 405, Allow: POST",
          std::to_string(r.status));

    r = send(port, "POST", "/mcp", std::string(2 * 1024 * 1024, ' '));
    check(r.status == 413, "2 MiB body -> 413", std::to_string(r.status));

    r = send(port, "POST", "/mcp", "{not json");
    check(r.status == 400 && r.body.find("-32700") != std::string::npos, "invalid JSON -> 400 parse error",
          std::to_string(r.status));
}

void test_token(int port) {
    section("auth_token and bind_address checks");
    const std::string token = "s3cr3t-token-0123456789abcdef";

    {
        x4mcp::Config c = loopback_config(port);
        c.bind_address = "0.0.0.0";
        check(!start_instance(c), "bind_address 0.0.0.0 without auth_token is refused");
        check(fake::log_contains("is not a loopback address"), "refusal is explained in the log");
        stop_instance();
    }
    {
        x4mcp::Config c = loopback_config(port);
        c.auth_token = "has space";
        check(!start_instance(c), "auth_token with a space is refused");
        stop_instance();
    }

    x4mcp::Config c = loopback_config(port);
    c.auth_token = token;
    check(start_instance(c) && wait_healthy(port), "server with auth_token starts");
    auto ping = rpc_body("ping", json::object()).dump();

    auto r = send(port, "POST", "/mcp", ping);
    check(r.status == 401 && r.header("WWW-Authenticate") == "Bearer",
          "no Authorization -> 401 with WWW-Authenticate: Bearer", std::to_string(r.status));
    r = send(port, "POST", "/mcp", ping, {{"Authorization", "Bearer wrong-token"}});
    check(r.status == 401, "wrong token -> 401", std::to_string(r.status));
    r = send(port, "POST", "/mcp", ping, {{"Authorization", "Bearer " + token + "x"}});
    check(r.status == 401, "token with an extra character -> 401", std::to_string(r.status));
    r = send(port, "POST", "/mcp", ping, {{"Authorization", "Basic " + token}});
    check(r.status == 401, "right token with scheme Basic -> 401", std::to_string(r.status));
    r = send(port, "POST", "/mcp", ping, {{"Authorization", "Bearer " + token}});
    check(r.status == 200, "right token -> 200", std::to_string(r.status));
    r = send(port, "POST", "/mcp", ping, {{"Authorization", "bearer " + token}});
    check(r.status == 200, "scheme is case-insensitive (bearer) -> 200", std::to_string(r.status));
    r = send(port, "GET", "/health", "");
    check(r.status == 200, "/health needs no token", std::to_string(r.status));

    stop_instance();
    check(!fake::log_contains(token), "the token never appears in the log");
}

void test_protocol(int port) {
    section("Protocol: initialize, ping, notifications, batch, version header, tools/list");
    auto j = rpc(port, "initialize", {{"protocolVersion", "2025-03-26"}, {"capabilities", json::object()},
                                      {"clientInfo", {{"name", "harness"}, {"version", "1"}}}});
    check(j["result"]["protocolVersion"] == "2025-03-26", "initialize with 2025-03-26 -> 2025-03-26",
          j["result"].value("protocolVersion", ""));
    j = rpc(port, "initialize", {{"protocolVersion", "2099-01-01"}});
    check(j["result"]["protocolVersion"] == "2025-06-18", "initialize with unknown 2099-01-01 -> latest 2025-06-18",
          j["result"].value("protocolVersion", ""));
    j = rpc(port, "initialize", {{"protocolVersion", "2024-11-05"}});
    check(j["result"]["protocolVersion"] == "2025-06-18", "2024-11-05 is no longer offered -> 2025-06-18",
          j["result"].value("protocolVersion", ""));
    check(j["result"].contains("instructions"), "initialize returns instructions");

    j = rpc(port, "ping");
    check(j.contains("result") && j["result"] == json::object(), "ping -> empty result", j.dump());

    for (const char* m : {"notifications/initialized", "notifications/cancelled", "notifications/whatever"}) {
        json n = {{"jsonrpc", "2.0"}, {"method", m}, {"params", json::object()}};
        auto r = send(port, "POST", "/mcp", n.dump());
        check(r.status == 202 && r.body.empty(), std::string(m) + " -> 202, no body",
              std::to_string(r.status) + " body=" + short_body(r.body));
    }
    auto r = send(port, "POST", "/mcp", json{{"jsonrpc", "2.0"}, {"id", 7}, {"result", json::object()}}.dump());
    check(r.status == 202 && r.body.empty(), "client response message -> 202, no body", std::to_string(r.status));
    for (auto bad : {json{{"jsonrpc", "2.0"}, {"method", 5}}, json{{"method", "notifications/initialized"}},
                     json{{"jsonrpc", "2.0"}}, json::array({1}).front()}) {
        r = send(port, "POST", "/mcp", bad.dump());
        check(r.status == 400 && r.body.find("-32600") != std::string::npos,
              "malformed notification " + bad.dump() + " -> 400", std::to_string(r.status));
    }

    json batch = json::array({{{"jsonrpc", "2.0"}, {"id", 1}, {"method", "ping"}},
                              {{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}}});
    r = send(port, "POST", "/mcp", batch.dump());
    auto b = json::parse(r.body, nullptr, false);
    check(b.is_array() && b.size() == 1 && b[0]["id"] == 1, "batch [ping, notification] -> one response",
          short_body(r.body));

    r = send(port, "POST", "/mcp", rpc_body("tools/list", json::object()).dump(),
             {{"MCP-Protocol-Version", "2099-01-01"}});
    check(r.status == 400, "unsupported MCP-Protocol-Version header -> 400", std::to_string(r.status));
    r = send(port, "POST", "/mcp", rpc_body("tools/list", json::object()).dump(),
             {{"MCP-Protocol-Version", "2025-06-18"}});
    check(r.status == 200, "MCP-Protocol-Version 2025-06-18 -> 200", std::to_string(r.status));
    r = send(port, "POST", "/mcp", rpc_body("initialize", {{"protocolVersion", "2025-06-18"}}).dump(),
             {{"MCP-Protocol-Version", "2099-01-01"}});
    check(r.status == 200, "the version header is not checked on initialize", std::to_string(r.status));

    j = rpc(port, "tools/list");
    std::map<std::string, json> tools;
    for (auto& t : j["result"]["tools"]) tools[t["name"]] = t;
    std::vector<std::string> expected = {"is_game_loaded", "get_state", "wait_for_game_loaded", "load_game",
        "new_game", "save_game", "list_saves", "shutdown_game", "execute_chat_command", "raise_lua_event",
        "raise_event", "read_log", "stash_get", "stash_set", "stash_delete", "log"};
    bool all = true;
    for (auto& n : expected) all = all && tools.count(n);
    check(all && tools.size() == expected.size(), "tools/list has exactly the expected tools",
          std::to_string(tools.size()) + " tools");
    bool gated = true;
    for (const char* n : {"shutdown_game", "load_game", "new_game", "save_game", "raise_lua_event", "raise_event"})
        gated = gated && tools[n]["annotations"]["destructiveHint"] == true &&
                tools[n]["annotations"]["readOnlyHint"] == false;
    check(gated, "shutdown_game, load_game, new_game, save_game, raise_*: destructiveHint true");
    check(tools["get_state"]["annotations"]["readOnlyHint"] == true &&
          tools["read_log"]["annotations"]["readOnlyHint"] == true &&
          tools["log"]["annotations"]["destructiveHint"] == false,
          "get_state/read_log read-only, log additive", tools["log"]["annotations"].dump());

    j = rpc(port, "resources/list");
    check(j.contains("error") && j["error"]["code"] == -32601, "unknown method -> -32601");
    j = rpc(port, "tools/call", {{"name", "no_such_tool"}});
    check(j.contains("error") && j["error"]["code"] == -32602, "unknown tool -> -32602");
    auto res = call(port, "load_game", {{"name", 5}});
    check(is_error(res) && text(res).find("must be a string") != std::string::npos,
          "wrong argument type -> isError", text(res));
}

void test_timeout_cancel(int port) {
    section("Timed-out commands are cancelled");
    g_pumping = false;   // no frames: nothing is run
    auto res = call(port, "stash_set", {{"key", "late"}, {"value", "1"}});
    check(is_error(res) && text(res).find("cancelled before it ran") != std::string::npos,
          "stash_set without frames -> isError, 'cancelled before it ran'", text(res));
    g_pumping = true;
    std::this_thread::sleep_for(200ms);
    bool ran = on_ui([] { return x4n::stash::get_string("late") != nullptr; });
    check(!ran, "the timed-out stash_set never ran once frames resumed");

    // load_game waits in the queue until the game's save list is loaded.
    fake::save_list_ready = false;
    size_t loads = fake::lua_event_count("x4mcp.load_game");
    res = call(port, "load_game", {{"name", "latest"}});
    check(is_error(res) && text(res).find("cancelled before it ran") != std::string::npos &&
          fake::lua_event_count("x4mcp.load_game") == loads,
          "load_game while the save list loads: held in C++, cancelled at the timeout", text(res));
    fake::save_list_ready = true;
    std::this_thread::sleep_for(200ms);
    check(fake::lua_event_count("x4mcp.load_game") == loads,
          "once the save list is ready, the cancelled load_game is not sent to Lua");

    // A request Lua has and does not answer: the caller gives up.
    fake::responder = [](const std::string& ev, const std::string&) -> std::optional<std::string> {
        if (ev == "x4mcp.chat_command") return std::nullopt;
        return fake::lua_like(ev, "");
    };
    res = call(port, "execute_chat_command", {{"command", "slowverb"}});
    check(is_error(res) && text(res).find("may already have been handed to the game") != std::string::npos,
          "Lua holds execute_chat_command -> isError, 'may already have been handed to the game'", text(res));
    std::string id;
    {
        std::lock_guard lock(fake::mu);
        for (auto& [k, v] : fake::held) if (v.payload == "slowverb") id = k;
    }
    check(wait_for([&] { auto e = fake::last_lua_event("x4mcp.cancel"); return e && e->param == id; }, 1s),
          "Lua was sent x4mcp.cancel with that request id", "id=" + id);
    on_ui([&] { fake::queue->on_lua_result((id + "|ok:slowverb").c_str()); });
    check(fake::log_contains("after it was cancelled; answer dropped"), "a late Lua answer is dropped");
    clear_held();
    fake::responder = nullptr;
}

void test_concurrency(int port) {
    section("Two concurrent calls of one tool get their own answers");
    fake::responder = [](const std::string& ev, const std::string& p) -> std::optional<std::string> {
        if (ev == "x4mcp.chat_command") return std::nullopt;
        return fake::lua_like(ev, p);
    };
    auto fa = std::async(std::launch::async, [&] { return call(port, "execute_chat_command", {{"command", "alpha"}}); });
    auto fb = std::async(std::launch::async, [&] { return call(port, "execute_chat_command", {{"command", "beta"}}); });
    check(wait_for([] { std::lock_guard lock(fake::mu); return fake::held.size() == 2; }, 1s),
          "both requests reached Lua and are held");
    // Answer in reverse order of arrival.
    std::vector<std::pair<std::string, std::string>> order;
    {
        std::lock_guard lock(fake::mu);
        for (auto& [k, v] : fake::held) order.emplace_back(k, v.payload);
        fake::held.clear();
    }
    std::sort(order.begin(), order.end(), [](auto& a, auto& b) { return std::stoull(a.first) > std::stoull(b.first); });
    on_ui([&] {
        for (auto& [id, payload] : order)
            fake::queue->on_lua_result((id + "|ok:reply-to-" + payload).c_str());
    });
    auto ra = fa.get(), rb = fb.get();
    check(text(ra) == "ok:reply-to-alpha" && text(rb) == "ok:reply-to-beta",
          "each caller got the answer to its own request", text(ra) + " / " + text(rb));

    fake::responder = [](const std::string& ev, const std::string& p) -> std::optional<std::string> {
        if (ev == "x4mcp.chat_command") return "error:boom";
        return fake::lua_like(ev, p);
    };
    auto res = call(port, "execute_chat_command", {{"command", "x"}});
    check(is_error(res) && text(res) == "error:boom", "Lua 'error:...' -> isError true", res.dump());

    // An exception while a command runs on the UI thread (here thrown by the
    // fake Lua) answers that command with an error; the queue keeps working.
    fake::responder = [](const std::string& ev, const std::string& p) -> std::optional<std::string> {
        if (ev == "x4mcp.chat_command" && p == "throw") throw std::runtime_error("thrown in the frame handler");
        return fake::lua_like(ev, p);
    };
    res = call(port, "execute_chat_command", {{"command", "throw"}});
    check(is_error(res) && text(res).find("internal error: thrown in the frame handler") != std::string::npos,
          "an exception in a command -> that command answers an error", text(res));
    res = call(port, "execute_chat_command", {{"command", "next"}});
    check(text(res) == "ok:next", "the next command still runs", text(res));
    fake::responder = nullptr;
}

void test_new_tools(int port, const fs::path& profile) {
    section("Tools send the right Lua / C++ events");

    // get_state: what x4mcp.lua really sends, merged with the C++ state
    fake::player = 42;
    auto res = call(port, "get_state");
    auto st = res.value("structuredContent", json::object());
    check(!is_error(res) && st["player_id"] == 42 && st["gamestart"] == "x4ep1_gamestart_argon" &&
          st["is_startmenu"] == false && st["game_time"] == 1234.5 && st.contains("load_counter") &&
          st["session_id"].is_string() && st["session_id"].get<std::string>().size() == 16 &&
          st["x4native_version"] == "harness" && st["extensions"].size() == 2 && !st.contains("game_info_error"),
          "get_state merges C++ state and the Lua fields", short_body(text(res)));

    // list_saves
    fake::responder = [](const std::string& ev, const std::string& p) -> std::optional<std::string> {
        if (ev == "x4mcp.list_saves")
            return R"(ok:[{"filename":"save_002","name":"#002","description":"","location":"Argon Prime",)"
                   R"("time":"t","rawtime":1764081234,"isonline":false},{"filename":"quicksave","name":"q",)"
                   R"("description":"d","location":"Hatikvah's \"Choice\"","time":"t","rawtime":1764000000,"isonline":false}])";
        return fake::lua_like(ev, p);
    };
    res = call(port, "list_saves");
    check(text(res, 0) == "ok:save_002|Argon Prime|1764081234||quicksave|Hatikvah's \"Choice\"|1764000000",
          "list_saves keeps the original text format", text(res, 0));
    check(res["structuredContent"]["saves"].size() == 2 && json::parse(text(res, 1))["saves"][1]["location"] ==
          "Hatikvah's \"Choice\"", "list_saves returns structured JSON too");
    fake::responder = nullptr;

    // load_game
    uint32_t counter = on_ui([] { return fake::queue->state().load_counter; });
    std::string session = on_ui([] { return fake::queue->session_id(); });
    res = call(port, "load_game", {{"name", "latest"}});
    auto ev = fake::last_lua_event("x4mcp.load_game");
    check(ev && ev->param.ends_with("|latest"), "load_game raised x4mcp.load_game '<id>|latest'",
          ev ? ev->param : "none");
    check(text(res, 0) == "ok:latest" &&
          text(res, 1).find("min_load_counter=" + std::to_string(counter + 1)) != std::string::npos &&
          text(res, 1).find("session_id=\"" + session + "\"") != std::string::npos,
          "load_game answers ok and names the next load_counter and the session", text(res, 1));
    res = call(port, "is_game_loaded");
    check(text(res, 0) == "false" && text(res, 1).find("under way") != std::string::npos,
          "right after load_game, is_game_loaded says false (loading)", text(res, 1));
    on_ui([] { fake::queue->on_loading(false); });   // undo for the next tests

    // new_game: the queue holds it for the delay, then Lua gets the id only
    auto t0 = Clock::now();
    res = call(port, "new_game", {{"gamestart", "x4ep1_gamestart_tutorial1"}, {"delay", 0.5}});
    ev = fake::last_lua_event("x4mcp.new_game");
    auto after = ev ? std::chrono::duration_cast<std::chrono::milliseconds>(ev->when - t0).count() : -1;
    check(ev && ev->param.ends_with("|x4ep1_gamestart_tutorial1") && !is_error(res) && after >= 490,
          "new_game raised x4mcp.new_game '<id>|x4ep1_gamestart_tutorial1' after the 0.5 s delay",
          (ev ? ev->param : "none") + ", after " + std::to_string(after) + " ms");
    on_ui([] { fake::queue->on_loading(false); });
    size_t before = fake::lua_event_count("x4mcp.new_game");
    res = call(port, "new_game", {{"gamestart", "../evil"}});
    check(is_error(res) && fake::lua_event_count("x4mcp.new_game") == before,
          "new_game with '../evil' refused without a Lua event", text(res));

    // raise_lua_event / raise_event
    res = call(port, "raise_lua_event", {{"name", "test.event"}, {"param", "hello"}});
    ev = fake::last_lua_event("test.event");
    check(!is_error(res) && ev && ev->param == "hello", "raise_lua_event raised 'test.event' with 'hello'");
    res = call(port, "raise_lua_event", {{"name", "x4native_event_test.ping"}, {"param", "hi"}});
    check(!is_error(res), "raise_lua_event allows other extensions' 'x4native_...' names", text(res));
    for (const char* name : {"x4mcp.load_game", "x4native.universe_ready", "x4native.game_saved", "has space"}) {
        res = call(port, "raise_lua_event", {{"name", name}, {"param", "1|latest"}});
        check(is_error(res), std::string("raise_lua_event refuses '") + name + "'", text(res));
    }
    res = call(port, "raise_event", {{"name", "my_ext.ping"}, {"param", "p"}});
    res = call(port, "raise_event", {{"name", "my_ext.no_param"}});
    {
        std::lock_guard lock(fake::mu);
        auto n = fake::cpp_events.size();
        check(n >= 2 && fake::cpp_events[n - 2] == std::make_pair(std::string("my_ext.ping"), std::string("p")) &&
              fake::cpp_events[n - 1] == std::make_pair(std::string("my_ext.no_param"), std::string("<null>")),
              "raise_event put 'my_ext.ping'('p') and 'my_ext.no_param'(null) on the C++ bus");
    }
    size_t cpp_before;
    {
        std::lock_guard lock(fake::mu);
        cpp_before = fake::cpp_events.size();
    }
    bool all_refused = true;
    std::string which;
    for (const char* name : {"on_universe_ready", "on_game_loaded", "on_save_data_ready", "on_game_started",
                             "on_ui_reload", "on_before_reload", "on_game_save", "on_frame_update",
                             "on_native_frame_update", "on_radar_changed", "on_setting_changed",
                             "on_setting_changed:x4mcp", "x4mcp_result"}) {
        res = call(port, "raise_event", {{"name", name}, {"param", "x"}});
        if (!is_error(res)) { all_refused = false; which += std::string(name) + " "; }
    }
    {
        std::lock_guard lock(fake::mu);
        check(all_refused && fake::cpp_events.size() == cpp_before,
              "raise_event refuses X4Native's own events and 'x4mcp_' names, nothing raised", which);
    }

    // stash: stored values are data, never errors
    res = call(port, "stash_set", {{"key", "k1"}, {"value", "v1"}});
    auto got = call(port, "stash_get", {{"key", "k1"}});
    check(text(res) == "ok" && text(got) == "v1" && !is_error(got), "stash_set/stash_get round trip");
    call(port, "stash_set", {{"key", "k2"}, {"value", "error: not really"}});
    got = call(port, "stash_get", {{"key", "k2"}});
    check(text(got) == "error: not really" && !is_error(got), "a stored value starting with 'error' is not isError",
          got.dump());
    call(port, "stash_set", {{"key", "k3"}, {"value", ""}});
    got = call(port, "stash_get", {{"key", "k3"}});
    check(text(got) == "" && !is_error(got), "an empty stored value comes back empty", got.dump());
    got = call(port, "stash_get", {{"key", "nope"}});
    check(text(got) == "not_found" && !is_error(got), "a missing key -> not_found");
    res = call(port, "stash_get", {{"key", "x4mcp_state.ready"}});
    check(is_error(res), "stash tools refuse the reserved state keys", text(res));
    res = call(port, "stash_delete", {{"key", "nope"}});
    check(text(res) == "not_found" && !is_error(res), "stash_delete of a missing key -> not_found");

    // log: one plain file name in the extension's folder, one line per call
    res = call(port, "log", {{"message", "hello from the log tool"}});
    check(text(res) == "ok" && fake::log_contains("hello from the log tool"), "log tool writes the message");
    res = call(port, "log", {{"message", "line one\r\nline two\x01"}});
    check(text(res) == "ok" && fake::log_contains("line one\\r\\nline two\\x01"),
          "line breaks and control characters are written as escapes", text(res));
    for (const char* bad : {"..\\x.log", "\\Users\\someone\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu\\"
                            "Programs\\Startup\\x.cmd", "C:evil.log", "D:evil.cmd", "x.cmd", "nul.log",
                            "sub\\x.log", "x.log:ads", "\\\\?\\C:\\x.log"}) {
        res = call(port, "log", {{"message", "m"}, {"filename", bad}});
        check(is_error(res), std::string("log refuses filename '") + bad + "'", text(res));
    }
    res = call(port, "log", {{"message", "m"}, {"level", "fatal"}});
    check(is_error(res), "log refuses an unknown level", text(res));
}

void test_save_game(int port, const fs::path& profile) {
    section("save_game");
    fs::path save = profile / "save";
    fs::create_directories(save);
    std::ofstream(save / "save_003.xml.gz") << "x";

    size_t before = fake::lua_event_count("x4mcp.save_game");
    auto res = call(port, "save_game", {{"slot", "save_003"}});
    check(is_error(res) && text(res).find("already holds a save") != std::string::npos &&
          fake::lua_event_count("x4mcp.save_game") == before,
          "existing slot without overwrite: refused on the UI thread, no Lua event", text(res));
    for (const char* bad : {"save_011", "save_000", "quicksave", "../save_001", "save_1"}) {
        res = call(port, "save_game", {{"slot", bad}});
        check(is_error(res), std::string("slot '") + bad + "' refused", text(res));
    }

    // A save that appears between the call and the moment the game would be
    // asked to save (no frames meanwhile) is not overwritten.
    g_pumping = false;
    auto pending = std::async(std::launch::async, [&] { return call(port, "save_game", {{"slot", "save_008"}, {"timeout", 5}}); });
    std::this_thread::sleep_for(300ms);
    std::ofstream(save / "save_008.xml.gz") << "the player saved meanwhile";
    g_pumping = true;
    res = pending.get();
    check(is_error(res) && text(res).find("already holds a save") != std::string::npos &&
          fake::lua_event_count("x4mcp.save_game") == before,
          "a save written after the call but before SaveGame is not overwritten", text(res));

    // Success: the game writes the slot and reports gameSaved(true).
    res = call(port, "save_game", {{"slot", "save_004"}, {"name", "Harness | test"}, {"timeout", 5}});
    auto ev = fake::last_lua_event("x4mcp.save_game");
    check(ev && ev->param.ends_with("|save_004|0|Harness | test"),
          "raised x4mcp.save_game '<id>|save_004|0|<name>'", ev ? ev->param : "none");
    check(text(res) == "ok:saved save_004" && !is_error(res), "a written save -> ok:saved", text(res));

    // The game reports gameSaved(false).
    fake::responder = [](const std::string& ev, const std::string& p) -> std::optional<std::string> {
        if (ev == "x4mcp.save_game") return "error:the game reports that the save failed";
        return fake::lua_like(ev, p);
    };
    res = call(port, "save_game", {{"slot", "save_005"}, {"timeout", 5}});
    check(is_error(res) && text(res).find("save failed") != std::string::npos, "gameSaved(false) -> isError",
          text(res));

    // gameSaved(true) for some other save: this slot was not written.
    fake::responder = [](const std::string& ev, const std::string& p) -> std::optional<std::string> {
        if (ev == "x4mcp.save_game") return "ok:" + p.substr(0, p.find('|'));
        return fake::lua_like(ev, p);
    };
    res = call(port, "save_game", {{"slot", "save_006"}, {"timeout", 5}});
    check(is_error(res) && text(res).find("was not written by it") != std::string::npos,
          "success reported, slot file missing -> isError", text(res));
    // ... or the slot holds an old file (overwrite=true).
    std::ofstream(save / "save_007.xml.gz") << "old";
    {
        HANDLE h = CreateFileW((save / "save_007.xml.gz").wstring().c_str(), FILE_WRITE_ATTRIBUTES, 0, nullptr,
                               OPEN_EXISTING, 0, nullptr);
        FILETIME ft{};
        GetSystemTimeAsFileTime(&ft);
        ULARGE_INTEGER u{{ft.dwLowDateTime, ft.dwHighDateTime}};
        u.QuadPart -= 3600ULL * 10'000'000ULL;   // an hour ago
        ft = {u.LowPart, u.HighPart};
        SetFileTime(h, nullptr, nullptr, &ft);
        CloseHandle(h);
    }
    res = call(port, "save_game", {{"slot", "save_007"}, {"overwrite", true}, {"timeout", 5}});
    ev = fake::last_lua_event("x4mcp.save_game");
    check(ev && ev->param.ends_with("|save_007|1|") && is_error(res) &&
          text(res).find("was not written by it") != std::string::npos,
          "overwrite=true, success reported, slot file an hour old -> isError", text(res));

    // No report at all: timeout, and Lua is told to stop waiting.
    fake::responder = [](const std::string& ev, const std::string& p) -> std::optional<std::string> {
        if (ev == "x4mcp.save_game") return std::nullopt;
        return fake::lua_like(ev, p);
    };
    auto t0 = Clock::now();
    res = call(port, "save_game", {{"slot", "save_009"}, {"timeout", 5}});
    check(is_error(res) && text(res).find("may already have been handed to the game") != std::string::npos &&
          ms_since(t0) >= 4900, "no gameSaved -> timeout after 5 s, worded as possibly done", text(res));
    clear_held();
    fake::responder = nullptr;
}

void test_limits(int port, const fs::path& profile) {
    section("Limits: batches, long waits");
    // A batch may have at most 16 entries.
    json big = json::array();
    for (int i = 0; i < 17; ++i) big.push_back(rpc_body("ping", json::object()));
    auto r = send(port, "POST", "/mcp", big.dump());
    check(r.status == 400, "batch of 17 entries -> 400", std::to_string(r.status));

    // The answer of a batch is capped: 16 read_log calls of ~64 KiB each.
    {
        std::ofstream f(profile / "x4native" / "x4native.log", std::ios::binary);
        std::string line(120, 'x');
        for (int i = 0; i < 12000; ++i) f << i << ' ' << line << '\n';
    }
    json batch = json::array();
    for (int i = 0; i < 16; ++i)
        batch.push_back(rpc_body("tools/call", {{"name", "read_log"}, {"arguments", {{"source", "x4native"}, {"lines", 2000}}}}));
    size_t mem_before = private_mb();
    r = send(port, "POST", "/mcp", batch.dump());
    auto b = json::parse(r.body, nullptr, false);
    int not_run = 0;
    if (b.is_array())
        for (auto& e : b) if (e.contains("error")) ++not_run;
    check(r.status == 200 && b.is_array() && b.size() == 16 && not_run > 0 && r.body.size() < 700 * 1024,
          "16 x read_log: answer stays near 512 KiB, the rest answered 'not run'",
          std::to_string(r.body.size()) + " bytes, " + std::to_string(not_run) + " not run, memory " +
          std::to_string(mem_before) + " -> " + std::to_string(private_mb()) + " MB");

    // At most 4 long waits; further ones are answered at once, short calls
    // still get a worker.
    std::vector<std::future<json>> waits;
    for (int i = 0; i < 4; ++i)
        waits.push_back(std::async(std::launch::async, [&] {
            return call(port, "wait_for_game_loaded", {{"timeout", 3}, {"min_load_counter", 999}}); }));
    std::this_thread::sleep_for(300ms);
    auto t0 = Clock::now();
    auto res = call(port, "wait_for_game_loaded", {{"timeout", 3}, {"min_load_counter", 999}});
    auto refused_ms = ms_since(t0);
    check(is_error(res) && text(res).find("already waiting") != std::string::npos && refused_ms < 500,
          "a 5th long wait is refused at once", text(res) + " (" + std::to_string(refused_ms) + " ms)");
    // Many more callers than workers: all answered at once except 4.
    std::vector<std::future<json>> flood;
    for (int i = 0; i < 30; ++i)
        flood.push_back(std::async(std::launch::async, [&] {
            return call(port, "wait_for_game_loaded", {{"timeout", 3}, {"min_load_counter", 999}}); }));
    t0 = Clock::now();
    auto h = send(port, "GET", "/health", "");
    auto health_ms = ms_since(t0);
    check(h.status == 200 && health_ms < 1000, "34 long waits in flight: /health answers at once",
          std::to_string(health_ms) + " ms");
    for (auto& f : flood) f.get();
    for (auto& f : waits) f.get();
    res = call(port, "wait_for_game_loaded", {{"timeout", 1}, {"min_load_counter", 999}});
    check(text(res).find("timeout") != std::string::npos, "after they end, long waits are accepted again", text(res));
}

void test_read_log(int port, const fs::path& profile, const fs::path& work) {
    section("read_log");
    fs::create_directories(profile / "x4native" / "x4mcp");
    {
        std::ofstream f(profile / "x4native" / "x4native.log", std::ios::binary);
        for (int i = 1; i <= 300; ++i) f << "framework line " << i << "\r\n";
    }
    std::ofstream(profile / "x4native" / "x4mcp" / "x4mcp.log") << "ext line 1\next line 2\n";
    std::ofstream(profile / "x4native" / "x4mcp" / "debug.log") << "named file line\n";

    auto res = call(port, "read_log", {{"source", "x4native"}, {"lines", 5}});
    auto t = text(res);
    check(!is_error(res) && t.find("framework line 296\n") != std::string::npos &&
          t.find("framework line 300\n") != std::string::npos && t.find("framework line 295\n") == std::string::npos,
          "x4native, lines=5 -> the last 5 lines", short_body(t));
    check(t.starts_with("# <profile>\\x4native\\x4native.log") && t.find(work.string()) == std::string::npos,
          "the header names the file relative to the profile folder, not the full path", t.substr(0, t.find('\n')));
    res = call(port, "read_log", {{"source", "extension"}});
    check(text(res).find("ext line 2") != std::string::npos, "extension (default x4mcp) -> x4mcp.log");
    res = call(port, "read_log", {{"source", "extension"}, {"extension", "x4mcp"}, {"file", "debug.log"}});
    check(text(res).find("named file line") != std::string::npos, "extension file=debug.log -> that file");
    res = call(port, "read_log", {{"source", "extension"}, {"file", "missing.log"}});
    check(is_error(res) && text(res).find(work.string()) == std::string::npos, "a missing file's error names no full path",
          text(res));
    for (auto args : {json{{"source", "extension"}, {"extension", "../x4native"}},
                      json{{"source", "extension"}, {"extension", ".."}},
                      json{{"source", "extension"}, {"extension", "nul"}},
                      json{{"source", "extension"}, {"file", "..\\x4native.log"}},
                      json{{"source", "extension"}, {"file", "C:\\Windows\\win.ini"}},
                      json{{"source", "extension"}, {"file", "notes.exe"}},
                      json{{"source", "extension"}, {"file", "nul.log"}},
                      json{{"source", "extension"}, {"file", "CON.txt"}},
                      json{{"source", "extension"}, {"file", "com1.log"}},
                      json{{"source", "extension"}, {"file", "lpt9.log"}},
                      json{{"source", "C:\\Windows\\win.ini"}}}) {
        auto t0 = Clock::now();
        res = call(port, "read_log", args);
        check(is_error(res) && ms_since(t0) < 2000, "refused: " + args.dump(), text(res));
    }
    res = call(port, "read_log", {{"source", "game"}});
    check(is_error(res) && text(res).find("-logfile debuglog.txt") != std::string::npos,
          "game log missing -> isError with a hint", text(res));
    {
        std::ofstream f(profile / "debuglog.txt", std::ios::binary);
        std::string line(120, 'x');
        for (int i = 0; i < 25000; ++i) f << i << ' ' << line << '\n';   // ~3 MB
    }
    res = call(port, "read_log", {{"source", "game"}, {"lines", 2000}});
    t = text(res);
    check(!is_error(res) && t.size() <= 64 * 1024 + 300 && t.find("older lines cut") != std::string::npos &&
          t.find("24999 ") != std::string::npos, "3 MB game log, 2000 lines -> capped at 64 KiB, newest kept",
          std::to_string(t.size()) + " bytes");
}

void test_state_and_wait(int port) {
    section("Game state, wait_for_game_loaded, stash persistence, ignored requests");
    // This instance started with player 0 and an empty stash.
    auto res = call(port, "get_state");
    auto st = res["structuredContent"];
    check(st["state"] == "no_game" && st["player_id"] == 0 && st["is_startmenu"] == false &&
          !st.contains("game_time") && !st.contains("game_info_error"),
          "start: state no_game, Lua fields without a player", st.dump());
    std::string session = st.value("session_id", "");

    auto waiter = std::async(std::launch::async, [&] { return call(port, "wait_for_game_loaded", {{"timeout", 10}}); });
    std::this_thread::sleep_for(300ms);
    on_ui([] { fake::player = 42; fake::queue->on_game_loaded(); });
    res = call(port, "get_state");
    check(res["structuredContent"]["state"] == "loading", "on_game_loaded -> state loading");
    check(waiter.wait_for(200ms) == std::future_status::timeout, "wait_for_game_loaded still waits while loading");
    on_ui([] { fake::queue->on_universe_ready(); });
    res = waiter.get();
    check(!is_error(res) && res["structuredContent"]["state"] == "ready" &&
          res["structuredContent"]["load_counter"] == 1, "on_universe_ready -> wait returns ready, load_counter 1",
          text(res));

    auto t0 = Clock::now();
    res = call(port, "wait_for_game_loaded", {{"timeout", 1}, {"min_load_counter", 2}});
    auto waited = ms_since(t0);
    check(is_error(res) && text(res).find("timeout") != std::string::npos && waited >= 900,
          "min_load_counter 2 while at 1 -> timeout after ~1 s", std::to_string(waited) + " ms");
    t0 = Clock::now();
    res = call(port, "wait_for_game_loaded", {{"timeout", 10}, {"min_load_counter", 2}, {"session_id", "0123456789abcdef"}});
    check(is_error(res) && text(res).find("was restarted") != std::string::npos && ms_since(t0) < 500,
          "min_load_counter of another session -> refused at once", text(res));
    res = call(port, "wait_for_game_loaded", {{"timeout", 1}, {"min_load_counter", 1}, {"session_id", session}});
    check(!is_error(res), "the same session_id waits as usual", text(res));

    // A request the game ignores: this instance keeps running frames.
    on_ui([] { fake::queue->on_loading(true); });
    check(call(port, "get_state")["structuredContent"]["state"] == "loading", "after LoadGame was called: loading");
    check(wait_for([&] { return on_ui([] { return fake::queue->state().ready; }); }, 10s),
          "ignored request: state returns to ready (harness threshold 1 s + 300 frames)");
    check(fake::log_contains("did not act on the load"), "ignored request is logged");

    // The player leaves the game (main menu): noticed within 60 frames.
    on_ui([] { fake::player = 0; });
    check(wait_for([&] { return !on_ui([] { return fake::queue->state().ready; }); }, 4s),
          "player id 0 -> ready=false");
    on_ui([] { fake::player = 42; fake::queue->on_game_loaded(); fake::queue->on_universe_ready(); });
    check(on_ui([] { return fake::queue->state().load_counter; }) == 2, "back in a game: load_counter 2");

    // An ignored request followed by /reloadui within the 30 s: the new
    // instance sees the player and the game goes on.
    uint64_t last_id = 0;
    {
        std::lock_guard lock(fake::mu);
        for (auto& e : fake::lua_events)
            if (e.name.starts_with("x4mcp.") && e.name != "x4mcp.cancel")
                last_id = std::max(last_id, std::stoull(e.param.substr(0, e.param.find('|'))));
    }
    on_ui([] { fake::queue->on_loading(true); });
    stop_instance();   // player still 42: /reloadui
    check(start_instance(loopback_config(port)) && wait_healthy(port), "new instance after /reloadui");
    on_ui([] { fake::queue->on_game_loaded(); });   // X4Native fires it at once on /reloadui
    auto s = call(port, "get_state")["structuredContent"];
    check(s["state"] == "ready" && s["load_counter"] == 2 && s["session_id"] == session,
          "ignored request + /reloadui -> ready, load_counter and session unchanged", s.dump());

    // Request ids go on from the previous instance.
    call(port, "execute_chat_command", {{"command", "id-check"}});
    auto ev = fake::last_lua_event("x4mcp.chat_command");
    uint64_t new_id = ev ? std::stoull(ev->param.substr(0, ev->param.find('|'))) : 0;
    check(new_id > last_id, "request ids continue across instances",
          std::to_string(last_id) + " -> " + std::to_string(new_id));
    on_ui([&] { fake::queue->on_lua_result((std::to_string(last_id) + "|ok:stale").c_str()); });
    check(fake::log_contains("Lua answered request " + std::to_string(last_id)),
          "an answer with an old instance's id is dropped");

    // A real load: Lua starts it, the DLL instance goes away, a new one comes.
    on_ui([] { fake::queue->on_loading(true); });
    stop_instance();
    fake::player = 0;
    check(start_instance(loopback_config(port)) && wait_healthy(port), "new instance after the load");
    s = call(port, "get_state")["structuredContent"];
    check(s["state"] == "loading" && s["load_counter"] == 2, "new instance restores 'loading' and load_counter 2",
          s.dump());
    // The player appears; then /reloadui while the world is still built.
    on_ui([] { fake::player = 7; fake::queue->on_game_loaded(); });
    stop_instance();
    check(start_instance(loopback_config(port)) && wait_healthy(port), "new instance after /reloadui during the load");
    s = call(port, "get_state")["structuredContent"];
    check(s["state"] == "loading", "a load under way stays 'loading' through /reloadui", s.dump());
    on_ui([] { fake::queue->on_universe_ready(); });
    s = call(port, "wait_for_game_loaded", {{"timeout", 2}, {"min_load_counter", 3}})["structuredContent"];
    check(s["state"] == "ready" && s["load_counter"] == 3, "the loaded game is ready with load_counter 3", s.dump());

    // /reloadui: player still there, the stash says ready.
    stop_instance();
    check(start_instance(loopback_config(port)) && wait_healthy(port), "new instance after /reloadui");
    s = call(port, "get_state")["structuredContent"];
    check(s["state"] == "ready" && s["load_counter"] == 3, "after /reloadui: ready, load_counter unchanged", s.dump());

    // A load that is abandoned: the next instance finds the start menu.
    on_ui([] { fake::queue->on_loading(true); });
    stop_instance();
    fake::player = 0;
    fake::startmenu = true;
    check(start_instance(loopback_config(port)) && wait_healthy(port), "new instance in the start menu");
    check(wait_for([&] { return call(port, "get_state")["structuredContent"]["state"] == "no_game"; }, 6s),
          "start menu and no player: the stale 'loading' is cleared");
    check(fake::log_contains("Start menu reached"), "clearing it is logged");
    fake::startmenu = false;
    on_ui([] { fake::player = 42; fake::queue->on_game_loaded(); fake::queue->on_universe_ready(); });
}

void test_shutdown(int port) {
    section("Shutdown does not block on waiting requests or slow clients");
    fake::responder = [](const std::string& ev, const std::string& p) -> std::optional<std::string> {
        if (ev == "x4mcp.chat_command") return std::nullopt;
        return fake::lua_like(ev, p);
    };
    auto held_cmd = std::async(std::launch::async, [&] { return call(port, "execute_chat_command", {{"command", "slow"}}); });
    check(wait_for([] { std::lock_guard lock(fake::mu); return !fake::held.empty(); }, 1s),
          "a command is held by Lua");
    auto waiting = std::async(std::launch::async, [&] {
        return call(port, "wait_for_game_loaded", {{"timeout", 60}, {"min_load_counter", 99}});
    });
    std::this_thread::sleep_for(200ms);
    g_pumping = false;   // a command still in the queue when shutdown comes
    auto queued = std::async(std::launch::async, [&] { return call(port, "stash_get", {{"key", "x"}}); });

    // Clients in the middle of a request.
    std::string host = "Host: 127.0.0.1:" + std::to_string(port) + "\r\n";
    SOCKET headers = raw_connect(port);
    send_all(headers, "POST /mcp HTTP/1.1\r\n" + host);                      // headers unfinished
    SOCKET body = raw_connect(port);
    send_all(body, "POST /mcp HTTP/1.1\r\n" + host + "Content-Type: application/json\r\n"
                   "Content-Length: 100\r\n\r\n{\"jsonrpc\"");                // body unfinished
    SOCKET trickle = raw_connect(port);
    send_all(trickle, "POST /mcp HTTP/1.1\r\n" + host);
    std::atomic<bool> go{true};
    std::thread trickler([&] {                                                 // one byte every 2 s
        std::string h = "X-Slow: aaaaaaaaaaaaaaaa\r\n";
        for (size_t i = 0; go && i < h.size(); ++i) {
            if (!send_all(trickle, std::string(1, h[i]))) break;
            for (int k = 0; go && k < 200; ++k) std::this_thread::sleep_for(10ms);
        }
    });
    std::this_thread::sleep_for(1000ms);

    long long ms = stop_instance();
    go = false;
    trickler.join();
    g_pumping = true;
    check(ms < 500, "X4N_SHUTDOWN took < 500 ms with 3 calls waiting and 3 clients mid-request",
          std::to_string(ms) + " ms");
    for (auto* f : {&held_cmd, &waiting, &queued}) {
        auto r = f->get();
        check(is_error(r) && text(r).starts_with("error:game is reloading"),
              "waiting call ended with 'error:game is reloading'", short_body(text(r)));
    }
    for (SOCKET s : {headers, body, trickle}) closesocket(s);
    clear_held();
    fake::responder = nullptr;
}

void test_slow_clients(int port) {
    section("Slow clients and header floods are cut off");
    std::string host = "Host: 127.0.0.1:" + std::to_string(port) + "\r\n";

    // A client that never finishes its headers is disconnected after the
    // request read limit (5 s), not kept forever.
    SOCKET s = raw_connect(port);
    send_all(s, "POST /mcp HTTP/1.1\r\n" + host);
    auto t0 = Clock::now();
    std::thread trickler([&] {
        std::string h = "X-Slow: aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\r\n";
        for (size_t i = 0; i < h.size(); ++i) {
            if (!send_all(s, std::string(1, h[i]))) break;
            std::this_thread::sleep_for(1000ms);
        }
    });
    char buf[512];
    int n = recv(s, buf, sizeof(buf) - 1, 0);   // the server's answer or close
    auto cut = ms_since(t0);
    buf[n > 0 ? n : 0] = 0;
    check(cut < 9000 && (n <= 0 || std::string(buf).starts_with("HTTP/1.1 400")),
          "a request trickled at 1 byte/s is cut off after the 5 s read limit",
          std::to_string(cut) + " ms, " + (n > 0 ? std::string(buf).substr(0, 24) : "connection closed"));
    trickler.join();
    closesocket(s);

    // Header flood: the request line and headers may take 32 KiB.
    size_t before = private_mb();
    s = raw_connect(port);
    send_all(s, "POST /mcp HTTP/1.1\r\n" + host);
    std::string chunk;
    for (int i = 0; i < 10000; ++i) chunk += "a:b\r\n";
    size_t sent = 0;
    t0 = Clock::now();
    for (int i = 0; i < 300; ++i) {   // up to 15 MB
        if (!send_all(s, chunk)) break;
        sent += chunk.size();
    }
    std::this_thread::sleep_for(500ms);
    size_t after = private_mb();
    n = recv(s, buf, sizeof(buf) - 1, 0);
    buf[n > 0 ? n : 0] = 0;
    check(after < before + 20, "15 MB of headers: memory stays flat, the connection is refused",
          "private bytes " + std::to_string(before) + " -> " + std::to_string(after) + " MB, sent " +
          std::to_string(sent / 1024) + " KiB before the server stopped reading, " +
          (n > 0 ? std::string(buf).substr(0, 24) : std::string("closed")));
    closesocket(s);

    // An endless size line of a chunked body: httplib 0.18.3 does not limit
    // it, the request's byte budget after the headers (4 MiB) does.
    before = private_mb();
    s = raw_connect(port);
    send_all(s, "POST /mcp HTTP/1.1\r\n" + host +
                "Content-Type: application/json\r\nTransfer-Encoding: chunked\r\n\r\n");
    std::string digits(50000, '0');
    sent = 0;
    for (int i = 0; i < 300; ++i) {   // up to 15 MB
        if (!send_all(s, digits)) break;
        sent += digits.size();
    }
    std::this_thread::sleep_for(500ms);
    after = private_mb();
    n = recv(s, buf, sizeof(buf) - 1, 0);
    buf[n > 0 ? n : 0] = 0;
    check(after < before + 20 && sent < 15000000,
          "15 MB chunk-size line: memory stays bounded, the request is ended",
          "private bytes " + std::to_string(before) + " -> " + std::to_string(after) + " MB, sent " +
          std::to_string(sent / 1024) + " KiB before the server stopped reading, " +
          (n > 0 ? std::string(buf).substr(0, 24) : std::string("closed")));
    closesocket(s);

    // A batch of 8000 read_log calls (about 1 MiB) is refused at once.
    json batch = json::array();
    for (int i = 0; i < 8000; ++i)
        batch.push_back(rpc_body("tools/call", {{"name", "read_log"}, {"arguments", {{"source", "x4native"}}}}));
    auto r = send(port, "POST", "/mcp", batch.dump());
    check(r.status == 400, "8000-entry batch -> 400 without running anything", std::to_string(r.status));
    check(send(port, "GET", "/health", "").status == 200, "the server still answers afterwards");
}

void test_bind_retry(int port) {
    section("Port busy right after a restart: bind retries");
    // Occupy the port the way a previous server would.
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char*)&one, sizeof(one));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons((u_short)port);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    bool blocked = bind(s, (sockaddr*)&a, sizeof(a)) == 0 && listen(s, 1) == 0;
    check(blocked, "port occupied by another socket");

    check(start_instance(loopback_config(port)), "server thread starts although the port is busy");
    std::this_thread::sleep_for(1200ms);
    closesocket(s);
    check(wait_healthy(port), "server answers once the port is free");
    check(fake::log_contains("retrying in") && fake::log_contains("bound on attempt"),
          "retries and the final bind are logged");
    stop_instance();

    // Stop while the server thread is waiting to retry.
    SOCKET s2 = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    setsockopt(s2, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char*)&one, sizeof(one));
    bind(s2, (sockaddr*)&a, sizeof(a));
    listen(s2, 1);
    start_instance(loopback_config(port));
    std::this_thread::sleep_for(400ms);
    long long ms = stop_instance();
    check(ms < 500, "stop during bind retries returns at once", std::to_string(ms) + " ms");
    closesocket(s2);
}

void test_profile_retry() {
    section("Profile folder: asked from the game until it answers");
    check(!x4mcp::set_save_folder("Z:\\no\\such\\folder\\save\\") && !x4mcp::save_folder_known(),
          "an unusable answer is not taken");
    check(wait_for([] { return x4mcp::save_folder_known(); }, 5s),
          "the queue asks the game again every 60 frames and takes its answer");
}

int main(int argc, char** argv) {
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);

    fs::path work = argc > 1 ? fs::path(argv[1]) : fs::temp_directory_path() / "x4mcp_harness";
    fs::remove_all(work);
    fs::path profile = work / "profile";
    fs::create_directories(profile / "save");
    fs::create_directories(profile / "x4native" / "x4mcp");
    fake::save_dir = profile / "save";
    fake::save_folder = fake::save_dir.string() + "\\";
    fake::install(work.string());
    // The save folder is not set here: the first instance has to get it from
    // the game itself (test_profile_retry).

    std::thread tests([&] {
        const int base = 47790;
        if (!start_instance([&] {
                auto c = loopback_config(base);
                c.allowed_origins = {"http://allowed.test"};
                return c;
            }()) || !wait_healthy(base)) {
            check(false, "server starts");
        } else {
            test_profile_retry();
            test_security(base);
            test_protocol(base);
            test_timeout_cancel(base);
            test_concurrency(base);
            test_new_tools(base, profile);
            test_save_game(base, profile);
            test_read_log(base, profile, work);
            test_limits(base, profile);
            test_slow_clients(base);
            stop_instance();

            {
                std::lock_guard lock(fake::mu);
                fake::stash.clear();   // a new game session
            }
            fake::player = 0;
            if (start_instance(loopback_config(base + 1)) && wait_healthy(base + 1)) {
                test_state_and_wait(base + 1);
                test_shutdown(base + 1);
            } else {
                check(false, "second server starts");
            }
            test_token(base + 2);
            test_bind_retry(base + 3);
        }
        std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
        g_done = true;
    });

    ui_loop();
    tests.join();
    WSACleanup();
    return g_fail == 0 ? 0 : 1;
}
