// ---------------------------------------------------------------------------
// dll_test.cpp — tests the real x4native_x4mcp.dll behind a fake X4Native
//
// What only the built DLL can show: its X4N_EXTENSION / X4N_SHUTDOWN wiring,
// the Lua bridge names it registers, a reload (shutdown, unload, load, init)
// with its state kept in the stash, and that the process can exit while the
// MCP server is running. At process exit X4Native does not call
// X4N_SHUTDOWN: the process kills the server's threads and then destroys the
// DLL's static objects, which must not wait for those threads.
//
// The runner starts this program again as a child for each scenario. The
// child plays the game: its main thread fires "on_frame_update" every 2 ms
// and answers the DLL's Lua events as extension/ui/x4mcp.lua would, through
// the bridges the DLL registered. When the child has done its checks it
// prints "EXITING" and ends the process. The runner requires the process to
// end within 5 s of that line. A process that hangs at exit cannot always be
// removed with TerminateProcess; the runner then ends its threads first.
//
// Usage: x4mcp_dlltest <dll> <work dir>
//        (internally: x4mcp_dlltest child <scenario> <dll> <work dir> <port>)
// ---------------------------------------------------------------------------
#include <x4native_extension.h>
#include <x4_game_func_table.h>

#include <httplib.h>
#include <nlohmann/json.hpp>
#include <tlhelp32.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using json = nlohmann::json;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

// ===========================================================================
// Child: the fake X4Native
// ===========================================================================
namespace fake {

std::recursive_mutex mu;   // the DLL calls back into the fake from inside fake calls
struct Sub { int id; std::string name; X4NativeEventCallback cb; void* ud; };
std::vector<Sub> subs;
int next_sub = 1;
std::map<std::string, std::string> bridges;    // Lua event -> C++ event
std::map<std::string, std::string> stash;      // lives in the "proxy": survives DLL reloads
std::string save_folder, ext_path;
std::atomic<uint64_t> player{0};
std::atomic<bool> quit{false};
std::atomic<int> hold_chat{0};                  // answer chat commands (0) or hold them (1)
X4GameFunctions game{};
X4NativeAPI api{};

void fire(const std::string& name, void* data) {
    std::vector<Sub> targets;
    {
        std::lock_guard lock(mu);
        for (auto& s : subs) if (s.name == name) targets.push_back(s);
    }
    for (auto& s : targets) s.cb(name.c_str(), data, s.ud);
}

// Lua's CallEventScripts for the events the DLL bridged to C++.
void lua_call_event(const std::string& lua_event, const std::string& param) {
    std::string cpp;
    {
        std::lock_guard lock(mu);
        auto it = bridges.find(lua_event);
        if (it == bridges.end()) return;   // no bridge: nobody hears it
        cpp = it->second;
    }
    fire(cpp, const_cast<char*>(param.c_str()));
}

int subscribe(const char* name, X4NativeEventCallback cb, void* ud, void*) {
    std::lock_guard lock(mu);
    subs.push_back({next_sub, name, cb, ud});
    return next_sub++;
}
void unsubscribe(int id) {
    std::lock_guard lock(mu);
    std::erase_if(subs, [&](const Sub& s) { return s.id == id; });
}
void raise_event(const char* name, void* data) { fire(name, data); }

// x4mcp.lua, as far as these tests need it.
int raise_lua_event(const char* name, const char* param) {
    std::string ev = name, p = param ? param : "";
    if (!ev.starts_with("x4mcp.") || ev == "x4mcp.cancel") return 0;
    std::string id = p.substr(0, p.find('|'));
    std::string payload = p.substr(p.find('|') + 1);
    if (ev == "x4mcp.get_state") {
        json j = {{"player_id", player.load()}, {"is_startmenu", player.load() == 0},
                  {"extensions", json::array({{{"id", "x4mcp"}}})}};
        lua_call_event("x4mcp.result", id + "|ok:" + j.dump());
    } else if (ev == "x4mcp.chat_command") {
        if (hold_chat) return 0;
        lua_call_event("x4mcp.result", id + "|ok:" + payload);
    } else if (ev == "x4mcp.load_game") {
        lua_call_event("x4mcp.loading", "1");
        lua_call_event("x4mcp.result", id + "|ok:" + payload);
    } else if (ev == "x4mcp.quit_game") {
        lua_call_event("x4mcp.result", id + "|ok");
        quit = true;   // QuitGame(): the process ends shortly after
    } else {
        lua_call_event("x4mcp.result", id + "|ok");
    }
    return 0;
}

int register_lua_bridge(const char* lua_event, const char* cpp_event) {
    std::lock_guard lock(mu);
    bridges[lua_event] = cpp_event;
    return 0;
}

void log(int, const char* message) {
    std::printf("      [dll] %s\n", message);
    std::fflush(stdout);
}
const char* game_version() { return "9.00 (dll test)"; }
const char* x4native_version() { return "dll test"; }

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

X4NativeAPI* install() {
    game.GetPlayerID = []() -> UniverseID { return player.load(); };
    game.GetSaveFolderPath = []() -> const char* { return save_folder.c_str(); };
    game.IsStartmenu = []() -> bool { return player.load() == 0; };
    game.IsSaveListLoadingComplete = []() -> bool { return true; };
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
    api.stash_set = stash_set;
    api.stash_get = stash_get;
    api.stash_remove = stash_remove;
    api.stash_clear = stash_clear;
    api._ext_id = "x4mcp";
    api._ext_display_name = "X4MCP";
    return &api;
}

} // namespace fake

// One loaded copy of the extension DLL, as X4Native handles it.
struct Extension {
    HMODULE module = nullptr;
    int (*init)(X4NativeAPI*) = nullptr;
    void (*shutdown)() = nullptr;

    bool load(const std::string& dll) {
        module = LoadLibraryA(dll.c_str());
        if (!module) return false;
        init = reinterpret_cast<int (*)(X4NativeAPI*)>(GetProcAddress(module, "x4native_init"));
        shutdown = reinterpret_cast<void (*)()>(GetProcAddress(module, "x4native_shutdown"));
        return init && shutdown && init(&fake::api) == X4NATIVE_OK;
    }
    // X4N_SHUTDOWN, then X4Native drops the extension's subscriptions and
    // bridges and unloads the DLL.
    void unload() {
        shutdown();
        {
            std::lock_guard lock(fake::mu);
            fake::subs.clear();
            fake::bridges.clear();
        }
        FreeLibrary(module);
        module = nullptr;
    }
};

int g_failures = 0;

void check(bool ok, const std::string& what, const std::string& detail = "") {
    if (!ok) ++g_failures;
    std::printf("%s  %s%s%s\n", ok ? "PASS" : "FAIL", what.c_str(), detail.empty() ? "" : "  -- ", detail.c_str());
    std::fflush(stdout);
}

json call(int port, const std::string& tool, json args = json::object()) {
    httplib::Client cli("127.0.0.1", port);
    cli.set_read_timeout(30, 0);
    json body = {{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/call"},
                 {"params", {{"name", tool}, {"arguments", args}}}};
    auto r = cli.Post("/mcp", body.dump(), "application/json");
    if (!r) return json{{"http_error", true}};
    auto j = json::parse(r->body, nullptr, false);
    return j.is_discarded() || !j.contains("result") ? json{{"raw", r->body}} : j["result"];
}

bool healthy(int port) {
    for (int i = 0; i < 300; ++i) {
        httplib::Client cli("127.0.0.1", port);
        cli.set_connection_timeout(0, 200000);
        if (auto r = cli.Get("/health"); r && r->status == 200) return true;
        std::this_thread::sleep_for(20ms);
    }
    return false;
}

std::string text(const json& r) {
    return r.contains("content") && !r["content"].empty() ? r["content"][0].value("text", "") : r.dump();
}

int child(const std::string& scenario, const std::string& dll, const fs::path& work, int port) {
    fs::create_directories(work / "ext");
    fs::create_directories(work / "profile" / "save");
    std::ofstream(work / "ext" / "x4mcp_config.json")
        << json{{"port", port}, {"bind_address", "127.0.0.1"}}.dump();
    fake::ext_path = (work / "ext").string() + "\\";
    fake::save_folder = (work / "profile" / "save").string() + "\\";
    fake::install();

    Extension ext;
    check(ext.load(dll), "the DLL loads and x4native_init succeeds");

    // The test steps run on their own thread; this (main) thread is the
    // game's UI thread and only fires frames, or ends the process.
    std::atomic<bool> exit_now{false};
    std::atomic<bool> unload_now{false}, reload_now{false};
    std::thread steps([&] {
        check(healthy(port), "the MCP server answers /health");
        {
            std::lock_guard lock(fake::mu);
            check(fake::bridges.count("x4mcp.result") && fake::bridges.count("x4mcp.loading"),
                  "the DLL bridges x4mcp.result and x4mcp.loading");
        }
        auto st = call(port, "get_state");
        check(st.contains("structuredContent") && st["structuredContent"]["player_id"] == 0 &&
              !st["structuredContent"].contains("game_info_error"),
              "get_state goes through the real Lua bridge", text(st).substr(0, 120));
        auto r = call(port, "execute_chat_command", {{"command", "refreshmd"}});
        check(text(r) == "ok:refreshmd", "execute_chat_command round trip", text(r));

        if (scenario == "reload_exit") {
            fake::player = 42;
            fake::fire("on_universe_ready", nullptr);           // a game is ready: load_counter 1
            std::string session = call(port, "get_state")["structuredContent"].value("session_id", "");
            unload_now = true;                                  // /reloadui: unload ...
            while (unload_now) std::this_thread::sleep_for(5ms);
            reload_now = true;                                  // ... and load again
            while (reload_now) std::this_thread::sleep_for(5ms);
            check(healthy(port), "after the reload the server answers again");
            auto s = call(port, "get_state")["structuredContent"];
            check(s["state"] == "ready" && s["load_counter"] == 1 && s["session_id"] == session,
                  "after the reload: ready, load_counter 1, same session (kept in the stash)", s.dump());
        }
        if (scenario == "exit_waiting") {
            // Calls in flight in the server's threads when the process exits.
            std::thread([port] { call(port, "wait_for_game_loaded", {{"timeout", 60}, {"min_load_counter", 9}}); }).detach();
            fake::hold_chat = 1;
            std::thread([port] { call(port, "execute_chat_command", {{"command", "held"}}); }).detach();
            std::this_thread::sleep_for(300ms);
        }
        if (scenario == "shutdown_exit") {
            unload_now = true;
            while (unload_now) std::this_thread::sleep_for(5ms);
        }
        if (scenario == "quit") {
            // shutdown_game: Lua answers "ok", then QuitGame ends the process
            // from the UI thread.
            std::thread([port] { call(port, "shutdown_game"); }).detach();
            return;
        }
        exit_now = true;
    });

    for (;;) {
        if (exit_now || fake::quit) break;
        if (unload_now) {
            ext.unload();
            check(true, "x4native_shutdown returned and the DLL was unloaded");
            unload_now = false;
        }
        if (reload_now) {
            check(ext.load(dll), "the DLL loads and initialises again");
            reload_now = false;
        }
        fake::fire("on_frame_update", nullptr);
        std::this_thread::sleep_for(2ms);
    }
    if (fake::quit) std::this_thread::sleep_for(50ms);   // the answer is on its way
    std::printf("EXITING with %d failure(s); the MCP server is %s\n", g_failures,
                ext.module ? "running" : "stopped");
    std::fflush(stdout);
    ExitProcess(g_failures);   // like the game's own exit: no X4N_SHUTDOWN
}

// ===========================================================================
// Runner
// ===========================================================================

// Ends a process that may hang in its exit: its threads first, then itself.
void kill_process(DWORD pid, HANDLE process) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te{sizeof(te)};
    if (snap != INVALID_HANDLE_VALUE && Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID != pid) continue;
            if (HANDLE t = OpenThread(THREAD_TERMINATE, FALSE, te.th32ThreadID)) {
                TerminateThread(t, 99);
                CloseHandle(t);
            }
        } while (Thread32Next(snap, &te));
        CloseHandle(snap);
    }
    TerminateProcess(process, 99);
    WaitForSingleObject(process, 5000);
}

struct Outcome { bool exited_in_time = false; DWORD code = 0; long long exit_ms = -1; bool saw_exiting = false; };

Outcome run_child(const std::string& self, const std::string& scenario, const std::string& dll,
                  const fs::path& work, int port) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE read_end = nullptr, write_end = nullptr;
    CreatePipe(&read_end, &write_end, &sa, 0);
    SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0);

    std::string cmd = "\"" + self + "\" child " + scenario + " \"" + dll + "\" \"" + work.string() + "\" " +
                      std::to_string(port);
    STARTUPINFOA si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = write_end;
    si.hStdError = write_end;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi{};
    Outcome out;
    if (!CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) {
        std::printf("cannot start the child (%lu)\n", GetLastError());
        return out;
    }
    CloseHandle(write_end);

    // Echo the child's output; note when it says it is exiting.
    std::atomic<long long> exiting_at{-1};
    auto t0 = Clock::now();
    std::thread reader([&] {
        std::string line;
        char c;
        DWORD n;
        while (ReadFile(read_end, &c, 1, &n, nullptr) && n == 1) {
            if (c == '\r') continue;
            if (c != '\n') { line += c; continue; }
            std::printf("  | %s\n", line.c_str());
            std::fflush(stdout);
            if (line.starts_with("EXITING"))
                exiting_at = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count();
            line.clear();
        }
    });

    // Up to 30 s for the steps, then 5 s for the exit itself.
    DWORD wait = WAIT_TIMEOUT;
    while (wait == WAIT_TIMEOUT && std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - t0).count() < 30) {
        wait = WaitForSingleObject(pi.hProcess, 50);
        long long at = exiting_at;
        if (wait == WAIT_TIMEOUT && at >= 0 &&
            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count() - at > 5000)
            break;
    }
    long long end_ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count();
    out.saw_exiting = exiting_at >= 0;
    if (wait == WAIT_OBJECT_0) {
        out.exited_in_time = true;
        GetExitCodeProcess(pi.hProcess, &out.code);
        if (out.saw_exiting) out.exit_ms = end_ms - exiting_at;
    } else {
        std::printf("  | (the process did not end; ending its threads)\n");
        kill_process(pi.dwProcessId, pi.hProcess);
    }
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    reader.join();
    CloseHandle(read_end);
    return out;
}

int main(int argc, char** argv) {
    if (argc >= 6 && std::string(argv[1]) == "child")
        return child(argv[2], argv[3], argv[4], std::stoi(argv[5]));
    if (argc < 3) {
        std::printf("usage: x4mcp_dlltest <x4native_x4mcp.dll> <work dir>\n");
        return 2;
    }
    char self[MAX_PATH];
    GetModuleFileNameA(nullptr, self, MAX_PATH);
    std::string dll = fs::absolute(argv[1]).string();
    fs::path work = argv[2];
    fs::remove_all(work);

    int failed = 0, port = 47840;
    struct Scenario { const char* name; const char* what; };
    for (Scenario s : {Scenario{"exit", "process exit while the server runs (no X4N_SHUTDOWN)"},
                       Scenario{"exit_waiting", "process exit with calls waiting in the server"},
                       Scenario{"reload_exit", "shutdown, unload, load and init again, then process exit"},
                       Scenario{"shutdown_exit", "X4N_SHUTDOWN, unload, then process exit"},
                       Scenario{"quit", "shutdown_game: QuitGame ends the process"}}) {
        std::printf("\n== %s: %s ==\n", s.name, s.what);
        std::fflush(stdout);
        auto o = run_child(self, s.name, dll, work / s.name, port++);
        bool ok = o.exited_in_time && o.saw_exiting && o.code == 0;
        if (!ok) ++failed;
        std::printf("%s  %s: process ended %s%s, exit code %lu\n", ok ? "PASS" : "FAIL", s.name,
                    o.exited_in_time ? "" : "NOT (hung) ",
                    o.exit_ms >= 0 ? (std::to_string(o.exit_ms) + " ms after EXITING").c_str() : "",
                    o.code);
        std::fflush(stdout);
    }
    std::printf("\n%d scenario(s) failed\n", failed);
    return failed;
}
