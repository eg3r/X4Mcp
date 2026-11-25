# X4Mcp

![C++23](https://img.shields.io/badge/C%2B%2B-23-blue?style=flat-square&logo=cplusplus)
![Platform](https://img.shields.io/badge/platform-Windows%20x64-lightgrey?style=flat-square&logo=windows)
![License](https://img.shields.io/badge/license-MIT-green?style=flat-square)
![Release](https://github.com/eg3r/X4MCP/actions/workflows/release.yml/badge.svg)

A [Model Context Protocol](https://modelcontextprotocol.io/) (MCP) server for **X4: Foundations** — lets AI assistants and external tools control a running game instance over HTTP.

X4MCP runs inside the game process as an [X4Native](https://github.com/eg3r/X4Native) extension, exposing game actions through a standard MCP interface. Connect your LLM, or any MCP-compatible client, and interact with your game: load saves, run commands, query game state, and more.

---

## Prerequisites

- **[X4Native](https://github.com/eg3r/X4Native)** — must be installed first (X4Mcp is an X4Native extension)
- X4: Foundation
- Protected UI mode **OFF** in game settings

---

## Installation

1. Download the latest release from [Releases](https://github.com/eg3r/X4Mcp/releases)
2. Extract into your X4 `extensions/` folder (e.g. `X4 Foundations/extensions/x4mcp/`)
3. Launch the game — the MCP server starts automatically on `127.0.0.1:7779`

### Configuration

Edit `x4mcp_config.json` in the extension folder:

```json
{
  "port": 7779,
  "bind_address": "127.0.0.1",
  "auth_token": "",
  "allowed_origins": []
}
```

| Key | Default | Meaning |
|-----|---------|---------|
| `port` | `7779` | TCP port of the server |
| `bind_address` | `127.0.0.1` | Address to listen on. Anything other than a loopback address (`127.x.x.x`, `::1`, `localhost`) is refused unless `auth_token` is set |
| `auth_token` | empty | When set, every `POST /mcp` must send `Authorization: Bearer <auth_token>`. Use a long random string; visible ASCII only. The token is never written to the log |
| `allowed_origins` | empty | Browser origins (e.g. `"http://localhost:6274"`) allowed to call the server. Requests with any other `Origin` header are refused |

### Connecting Claude Code

The repository contains a `.mcp.json` that registers the server over HTTP:

```json
{ "mcpServers": { "x4mcp": { "type": "http", "url": "http://127.0.0.1:7779/mcp" } } }
```

With an `auth_token`, add the header, for example from an environment variable:
`"headers": { "Authorization": "Bearer ${X4MCP_TOKEN}" }`.

### Security

The server controls the game on your machine, so it only accepts requests it can trust:

- `Content-Type` must be `application/json` (415 otherwise), so a web page cannot send a plain cross-site form post.
- A request with an `Origin` header is refused (403) unless that origin is in `allowed_origins`.
- On a loopback address the `Host` header must name loopback or `localhost` with the right port (403 otherwise). This blocks DNS rebinding, where a web page reaches `127.0.0.1` under its own host name.
- With `auth_token` set, a missing or wrong bearer token gives 401; the comparison takes the same time wherever the token differs.
- The server refuses to start on a non-loopback `bind_address` without `auth_token`, and says why in the extension log (`<Documents>\Egosoft\X4\<profile>\x4native\x4mcp\x4mcp.log`). Plain HTTP is not encrypted: on a network, use it only where you trust every machine.
- Limits: a client has 5 s to send a request, 32 KiB for its request line and headers and 1 MiB for its body (a request that keeps sending is ended after 4 MiB); a batch may have 16 entries and a 512 KiB answer; at most 4 calls can wait at a time (`wait_for_game_loaded`, `save_game`), so short calls always find a free worker. Stopping the server (on every load and `/reloadui`) ends slow or stalled connections instead of waiting for them.
- The tools only reach fixed places: `read_log` reads the logs listed below and `log` writes to X4MCP's own log folder, both by plain file name only. `raise_lua_event` and `execute_chat_command` can do anything a Lua event or a chat command can, including the game's own menu actions such as loading a save; they are marked destructive so a client can ask first.

### Reconnecting after a load

X4 re-creates its UI on every game load, new game and `/reloadui`, and X4Native then reloads every extension. The MCP server stops and starts again each time:

- Calls still in flight end with `error:game is reloading ...`, and the server does not answer for a few seconds. Clients simply retry; the server keeps no session, so no new `initialize` is needed.
- `load_game` and `new_game` return as soon as the game has taken the request and name a `min_load_counter` and a `session_id`. Call `wait_for_game_loaded` with both after reconnecting; if that call is cut off by the restart, call it again.
- `load_counter` goes up by one every time a game is ready, so a client can tell the new game from the old one; it survives the restart in the X4Native stash. It starts again from 0 when X4 itself is restarted, which `session_id` shows: a new X4 process has a new `session_id`, and `wait_for_game_loaded` with an old one fails at once instead of waiting.
- `get_state` reports `loading` from the moment a load or new game started through X4MCP is handed to the game. A load the player starts in the game's own menu shows as `no_game` until the player exists in the new game, then as `loading` until the world is ready. If the game ignores a request (it did so for a new game requested right after a load had finished), the state goes back after about 30 s.

---

## Available Tools

Once connected, MCP clients can call the following tools. Each tool carries MCP annotations (`readOnlyHint`, `destructiveHint`, `idempotentHint`), so a client can ask before calling the destructive ones. Results that are errors (text starting with `error`) are marked with `isError`.

| Tool | Description |
|------|-------------|
| `is_game_loaded` | `true` when a game is loaded and its universe is ready; `false` otherwise (with a note while loading) |
| `get_state` | JSON: `ready`/`loading`/`no_game`, `load_counter`, `session_id`, player id, start menu or not, game time, new game or not, tutorial or not, gamestart, X4MCP/X4Native/game versions, loaded X4Native extensions |
| `wait_for_game_loaded` | Block until a game is ready (`timeout` s, optional `min_load_counter` and `session_id`). Cannot span the restart a load causes: call it again after reconnecting |
| `load_game` | Load a savegame by filename, display name, or `"latest"` (destructive) |
| `new_game` | Start a game start by id, after a short delay as the game's menus do (destructive). Only starts the game's menu offers (hidden starts once unlocked). The game ignored a new game requested a few frames after a load had finished; wait a few seconds after `wait_for_game_loaded`. Tutorial starts cannot be saved |
| `save_game` | Save into `save_001` … `save_010`; an existing save is only replaced with `overwrite: true` (checked right before the game is asked to save). Returns once the game reports this save as finished and the slot's file is new, or with an error (destructive) |
| `list_saves` | List savegames (up to 20 most recent): the original `ok:filename\|location\|rawtime\|\|…` text plus JSON (`structuredContent`) |
| `shutdown_game` | Quit the X4 application (destructive) |
| `execute_chat_command` | Run a debug/chat command (e.g. `reloadui`). The game does not confirm unknown verbs |
| `raise_lua_event` | Raise a Lua event (`name`, optional string `param`) to drive other extensions in tests. This can trigger anything a Lua event can, including the game's own menu actions such as loading a save. X4Native's `x4native.*` lifecycle events and X4MCP's own `x4mcp.*` events are refused |
| `raise_event` | Raise an event on the X4Native C++ event bus (`name`, optional string `param`). The events X4Native itself raises (`on_game_loaded`, `on_universe_ready`, `on_frame_update`, …) and `x4mcp_*` are refused |
| `read_log` | Tail of the X4Native framework log, an extension's log (`<profile>\x4native\<extension>\`), or the game's `debuglog.txt` (needs `-logfile debuglog.txt`). No other files (plain names only, no device names); at most 64 KiB, headed by the file's path inside the profile folder |
| `stash_get` | Retrieve a persistent key-value pair (survives `/reloadui`) (X4Native stash)|
| `stash_set` | Store a persistent key-value pair (X4Native stash)|
| `stash_delete` | Delete a persistent key-value pair (X4Native stash)|
| `log` | Append one line to X4MCP's own log, or with `filename` to a plain `*.log`/`*.txt` file in the same folder (`<profile>\x4native\x4mcp\`). Line breaks in the message are written as `\n`; `read_log` reads it back |

Endpoints: `POST /mcp` (JSON-RPC: `initialize`, `ping`, `tools/list`, `tools/call`; notifications get `202`), `GET /health`. `GET`/`DELETE /mcp` answer `405` (no event stream, no sessions). Protocol versions 2025-06-18 and 2025-03-26.

---

## Building from Source

### Requirements

- Any C++ compiler-toolchain that is supported by CMake
- CMake 3.20+

### Build & Deploy

```powershell
.\scripts\build_deploy.ps1            # Debug build + deploy to game
.\scripts\build_deploy.ps1 -Release   # Release build + deploy
.\scripts\build_deploy.ps1 -Clean     # Clean rebuild
```

Or manually:

```bash
cmake -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
cmake --build build --config Release --target deploy
```

The deploy target auto-detects your X4 installation from the Steam registry. Pass `-DX4_GAME_DIR=<path>` if auto-detection fails.

The version the server reports is the release tag without its `v`. A local build takes it from `git describe` when CMake configures (`1.0.6-3-g1a2b3c4` is 3 commits after `v1.0.6`); pass `-DX4MCP_VERSION=<version>` to set it yourself.

### Tests

The server can be tested without the game. `tests/harness.cpp` runs it in a console program with a fake X4Native and checks it over real HTTP; `tests/dll_test.cpp` loads the built DLL behind a fake X4Native and checks its start, reload and that the process can exit while the server runs; `tests/run_lua_tests.py` compiles `extension/ui/x4mcp.lua` with the game's LuaJIT and runs it against stubs of the game's Lua API.

```bash
cmake -B build -G "Visual Studio 17 2022" -A x64 -DX4MCP_BUILD_TESTS=ON
cmake --build build --config Release --target x4mcp_harness x4mcp_dlltest
build/tests/Release/x4mcp_harness.exe
build/tests/Release/x4mcp_dlltest.exe native/x4native_x4mcp.dll <work dir>
python -I tests/run_lua_tests.py "<X4 folder>/lua51_64.dll"
```

---

## Contributing

Contributions are welcome! Fork the repo, create a feature branch, and open a pull request.

1. Fork & clone the repository
2. Create a branch (`git checkout -b my-feature`)
3. Build and test locally with `.\scripts\build_deploy.ps1`
4. Commit your changes and open a PR against `main`

---

## License

MIT — see [LICENSE](LICENSE).
