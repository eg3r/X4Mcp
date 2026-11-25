// ---------------------------------------------------------------------------
// x4mcp — config.cpp
// ---------------------------------------------------------------------------
#include "config.h"
#include <x4native.h>
#include <nlohmann/json.hpp>
#include <fstream>
#include <string>

namespace x4mcp {

Config Config::load(const char* extension_path) {
    Config cfg;

    std::string path = std::string(extension_path ? extension_path : "");
    if (!path.empty() && (path.back() == '\\' || path.back() == '/'))
        path += "x4mcp_config.json";
    else
        path += "\\x4mcp_config.json";

    std::ifstream file(path);
    if (!file.is_open()) {
        x4n::log::warn("x4mcp: config file not found at {} — using defaults", path);
        return cfg;
    }

    std::string content((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());

    auto j = nlohmann::json::parse(content, nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded() || !j.is_object()) {
        x4n::log::warn("x4mcp: failed to parse config JSON at {} — using defaults", path);
        return cfg;
    }

    if (j.contains("port") && j["port"].is_number_integer()) {
        int p = j["port"].get<int>();
        if (p > 0 && p <= 65535) cfg.port = static_cast<uint16_t>(p);
    }

    if (j.contains("bind_address") && j["bind_address"].is_string()) {
        cfg.bind_address = j["bind_address"].get<std::string>();
    }

    if (j.contains("auth_token") && j["auth_token"].is_string()) {
        cfg.auth_token = j["auth_token"].get<std::string>();
    }

    if (j.contains("allowed_origins") && j["allowed_origins"].is_array()) {
        for (const auto& o : j["allowed_origins"]) {
            if (o.is_string() && !o.get<std::string>().empty())
                cfg.allowed_origins.push_back(o.get<std::string>());
        }
    }

    // The token itself is never written to the log.
    x4n::log::info("x4mcp: config loaded — bind={} port={} auth_token={} allowed_origins={}",
                   cfg.bind_address, cfg.port, cfg.auth_token.empty() ? "not set" : "set",
                   cfg.allowed_origins.size());

    return cfg;
}

} // namespace x4mcp
