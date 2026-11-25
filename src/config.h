// ---------------------------------------------------------------------------
// x4mcp — config.h
// MCP server configuration
// ---------------------------------------------------------------------------
#pragma once

#include <string>
#include <cstdint>
#include <vector>

namespace x4mcp {

struct Config {
    uint16_t port = 7779;
    std::string bind_address = "127.0.0.1";

    // When set, every POST /mcp must carry "Authorization: Bearer <auth_token>".
    // Required when bind_address is not a loopback address. Never logged.
    std::string auth_token;

    // Browser origins (e.g. "http://localhost:6274") allowed to call the
    // server. Requests that carry any other Origin header are refused, so web
    // pages cannot drive the game. Empty by default.
    std::vector<std::string> allowed_origins;

    // Loaded from x4mcp_config.json next to the DLL
    static Config load(const char* extension_path);
};

} // namespace x4mcp
