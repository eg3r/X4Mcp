#pragma once
// ---------------------------------------------------------------------------
// mcp_server.h — MCP (Model Context Protocol) server over HTTP
//
// Implements MCP JSON-RPC 2.0 over the Streamable HTTP transport, without
// server-sent events and without sessions:
//   POST /mcp        — JSON-RPC requests (initialize, ping, tools/list,
//                      tools/call) answered with a JSON body; notifications
//                      and responses get 202 with no body
//   GET, DELETE /mcp — 405 (no event stream, no sessions to end)
//   GET /health      — liveness check
//
// Security: a request with an Origin header that is not in allowed_origins
// is refused (403). When bound to a loopback address, the Host header must
// name loopback or localhost with the server's port (403; stops DNS
// rebinding). POST /mcp needs Content-Type: application/json (415) and, when
// auth_token is set, "Authorization: Bearer <token>" (401). A non-loopback
// bind address is refused unless auth_token is set.
//
// Runs on a background thread. Game operations are delegated to
// GameCommandQueue, which executes them on the UI thread.
// ---------------------------------------------------------------------------
#include "config.h"
#include "game_commands.h"

#include <atomic>
#include <memory>
#include <string>
#include <thread>

namespace x4mcp {

// The release tag without its "v", e.g. "1.0.7", or "1.0.6-3-g1a2b3c4" for a
// build 3 commits after v1.0.6. CMake defines X4MCP_VERSION (see the top of
// CMakeLists.txt); "dev" is what a build outside CMake reports.
#ifndef X4MCP_VERSION
#define X4MCP_VERSION "dev"
#endif
inline constexpr const char* kX4mcpVersion = X4MCP_VERSION;

// Result of every request still waiting when the extension shuts down.
inline constexpr const char* kReloadingError =
    "error:game is reloading — the game re-created its UI (load, new game, /reloadui or exit), "
    "which restarts this MCP server; reconnect and retry";

class McpServer {
public:
    McpServer(GameCommandQueue& commands, Config config);
    ~McpServer();

    // Check the configuration and start the server thread, which binds the
    // port (retrying a few times) and serves. Returns false, and logs why,
    // when the configuration is refused.
    bool start();

    // Stop serving and join all server threads; connections of slow or
    // stalled clients are ended. Call GameCommandQueue::shutdown() first, so
    // no request still waits for the UI thread that calls this. Takes a few
    // milliseconds normally and at most a few seconds.
    void stop();

private:
    struct Impl;

    void run();

    GameCommandQueue& commands_;
    Config config_;
    bool loopback_ = false;
    std::thread server_thread_;
    std::atomic<bool> stop_requested_{false};
    std::unique_ptr<Impl> impl_;   // httplib lives in the .cpp only
};

} // namespace x4mcp
