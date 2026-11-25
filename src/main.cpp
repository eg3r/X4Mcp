// ---------------------------------------------------------------------------
// x4mcp — main.cpp
// Extension entry point
//
// Loads an MCP (Model Context Protocol) server inside the X4 game process.
// External tools (Claude Code, etc.) can connect and control the game:
//   - Load, save and start games, and wait until a game is ready
//   - Report the game state, read logs
//   - Shut down the game
//   - Execute chat/debug commands, raise events for other extensions
//
// The game unloads and reloads this DLL on every game load, new game and
// /reloadui (X4N_SHUTDOWN, then X4N_EXTENSION in a fresh DLL instance), so
// the server stops and starts each time. State that must outlive that is
// kept in the X4Native stash (see GameCommandQueue).
// ---------------------------------------------------------------------------
#include <x4native.h>

#include "config.h"
#include "game_commands.h"
#include "game_files.h"
#include "mcp_server.h"

#include <exception>
#include <string>

// Created in X4N_EXTENSION and destroyed only in X4N_SHUTDOWN. When the game
// exits, X4Native does not call X4N_SHUTDOWN, and the process has already
// killed the server's threads before this DLL's static objects are
// destroyed. Plain pointers make sure nothing then waits for those threads:
// the objects are simply left behind with the process.
static x4mcp::GameCommandQueue* g_commands = nullptr;
static x4mcp::McpServer* g_server = nullptr;

// ---------------------------------------------------------------------------
// Event handlers (all on the UI thread)
// ---------------------------------------------------------------------------

// X4Native drops a subscriber whose callback throws, and every tool would
// then time out until the next reload. So nothing may escape a handler.
template <class F>
static void guarded(const char* what, F&& f) {
    static bool logged = false;
    try {
        if (g_commands) f();
    } catch (const std::exception& e) {
        if (!logged) x4n::log::error("{} failed: {} (further failures are not logged)", what, e.what());
        logged = true;
    } catch (...) {
        if (!logged) x4n::log::error("{} failed (further failures are not logged)", what);
        logged = true;
    }
}

// Lua answered a request: "<request id>|<result>".
static void on_lua_result(const char* param) {
    guarded("x4mcp.result", [&] { g_commands->on_lua_result(param); });
}

// Lua is about to call LoadGame/NewGame ("1"), or that call failed ("0").
static void on_lua_loading(const char* param) {
    guarded("x4mcp.loading", [&] { g_commands->on_loading(param && param[0] == '1'); });
}

static void on_frame_update() {
    guarded("on_frame_update", [] {
        g_commands->on_frame();
        g_commands->process_pending();
    });
}

static void on_game_loaded() {
    guarded("on_game_loaded", [] { g_commands->on_game_loaded(); });
}

static void on_universe_ready() {
    guarded("on_universe_ready", [] { g_commands->on_universe_ready(); });
}

// ---------------------------------------------------------------------------
// Extension entry point
// ---------------------------------------------------------------------------
X4N_EXTENSION {
    try {
        x4n::log::info("X4MCP extension loaded (v{})", x4mcp::kX4mcpVersion);

        // Config from x4mcp_config.json next to the DLL
        auto config = x4mcp::Config::load(x4n::path());

        // Profile folder for read_log and the save-slot check. If the game
        // cannot tell yet, the queue asks again every few frames.
        auto* game = x4n::game();
        if (game && game->GetSaveFolderPath) x4mcp::set_save_folder(game->GetSaveFolderPath());

        g_commands = new x4mcp::GameCommandQueue();
        const char* x4native_version = x4n::version();
        const char* game_version = x4n::game_version();
        g_commands->set_versions(x4native_version ? x4native_version : "",
                                 game_version ? game_version : "");

        // Game state of the previous DLL instance (survives the reload in the stash)
        g_commands->restore_state();

        // Lua -> C++ bridges, then the subscriptions that use them
        x4n::bridge_lua_event("x4mcp.result",  "x4mcp_result");
        x4n::bridge_lua_event("x4mcp.loading", "x4mcp_loading");
        x4n::on("x4mcp_result",  on_lua_result);
        x4n::on("x4mcp_loading", on_lua_loading);

        // Lifecycle events
        x4n::on("on_game_loaded",    on_game_loaded);
        x4n::on("on_universe_ready", on_universe_ready);
        x4n::on("on_frame_update",   on_frame_update);

        // Start the MCP server so clients can connect at the main menu
        g_server = new x4mcp::McpServer(*g_commands, std::move(config));
        if (!g_server->start()) {
            delete g_server;
            g_server = nullptr;
        }
    } catch (const std::exception& e) {
        x4n::log::error("X4MCP failed to start: {}", e.what());
    }
}

X4N_SHUTDOWN {
    x4n::log::info("X4MCP shutting down");
    try {
        // Answer every request still waiting for this (UI) thread first:
        // stop() joins the HTTP threads, which would otherwise wait for an
        // answer that can no longer come.
        if (g_commands) g_commands->shutdown(x4mcp::kReloadingError);
        if (g_server) {
            g_server->stop();
            delete g_server;
            g_server = nullptr;
        }
        delete g_commands;
        g_commands = nullptr;
    } catch (const std::exception& e) {
        x4n::log::error("X4MCP shutdown failed: {}", e.what());
    }
}
