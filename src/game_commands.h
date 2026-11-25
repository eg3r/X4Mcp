#pragma once
// ---------------------------------------------------------------------------
// game_commands.h — bridge between the MCP server's HTTP threads and the
// game's UI thread
//
// The MCP HTTP server runs on background threads. Game API calls and Lua
// events must happen on the UI thread. This module bridges the two:
//   1. An HTTP thread enqueues a command (execute) and waits for its result.
//   2. The UI thread (on_frame_update -> process_pending) runs the queued
//      commands once they can run (load_game waits for the game's save list,
//      new_game for its delay). Commands that only Lua can do are raised as
//      Lua events with a request id; Lua acts on them at once and answers
//      with "x4mcp.result" carrying the same id, which completes exactly that
//      command (on_lua_result). Only a save stays with Lua until the game
//      reports it finished.
//   3. When the HTTP thread stops waiting (timeout), the command is
//      cancelled: it is skipped if it has not run yet, a late Lua answer is
//      dropped, and Lua is told to stop waiting for it.
//   4. At shutdown every queued and pending command is completed with an
//      error, so no HTTP thread is left waiting for the UI thread while the UI
//      thread stops the server.
//
// It also tracks the game state the tools report (loaded / loading / load
// counter / session). The game unloads and reloads this DLL on every load,
// new game and /reloadui, so that state is mirrored into the X4Native stash,
// which lives for the whole game session.
// ---------------------------------------------------------------------------
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace x4mcp {

enum class CommandType {
    // Done by Lua (extension/ui/x4mcp.lua); answered with "x4mcp.result"
    LoadGame,
    NewGame,
    SaveGame,
    ShutdownGame,
    ExecuteChatCommand,
    ListSaves,
    GetState,
    // Done in C++ on the UI thread
    StashGet,
    StashSet,
    StashDelete,
    Log,
    RaiseLuaEvent,
    RaiseEvent,
};

// What the server knows about the game.
struct GameState {
    bool     ready = false;      // a game is loaded and its universe is ready
    bool     loading = false;    // a load or new game is under way
    uint32_t load_counter = 0;   // +1 each time a game becomes ready (kept in the stash)
};

enum class WaitResult { Done, Timeout, Closed };

// Stash keys starting with this prefix hold the persisted game state; the
// stash_* tools refuse them so a client cannot corrupt that state.
inline constexpr const char* kStateStashPrefix = "x4mcp_state.";

class GameCommandQueue {
public:
    // default_timeout_ms: how long execute() waits by default.
    // ignored_request_ms: how long a load or new game may go without the game
    // acting on it before it is taken as ignored (see on_frame()).
    explicit GameCommandQueue(int default_timeout_ms = 15000, int ignored_request_ms = 30000);

    // ---- HTTP threads -----------------------------------------------------

    // Enqueue a command and wait for its result ("ok..." or "error:..."). On
    // timeout the command is cancelled. timeout_ms <= 0 uses the default.
    // delay_ms: the command does not run before this much time has passed.
    std::string execute(CommandType type, const std::string& param = "", int timeout_ms = 0,
                        int delay_ms = 0);

    GameState state() const;

    // Block until a game is ready with load_counter >= min_load_counter.
    WaitResult wait_until_ready(uint32_t min_load_counter, std::chrono::milliseconds timeout);

    // Identifies the game session (the X4 process): a new id means the game
    // was restarted and load_counter started again from 0.
    std::string session_id() const;

    std::string x4native_version() const { return x4native_version_; }
    std::string game_version() const { return game_version_; }

    // ---- UI thread ---------------------------------------------------------

    // Remembered at init, before the server starts.
    void set_versions(std::string x4native, std::string game);

    // Restore the game state from the stash (at extension init).
    void restore_state();

    // Run queued commands that can run now. Called every frame.
    void process_pending();

    // Lua answered a request: "<request id>|<result>".
    void on_lua_result(const char* param);

    // Lifecycle, from X4Native events and the Lua bridge.
    void on_game_loaded();            // the player exists (on_game_loaded)
    void on_universe_ready();         // the world is ready (on_universe_ready)
    void on_loading(bool started);    // Lua is about to call LoadGame/NewGame (or that call failed)
    void on_frame();                  // every frame: notice leaving the game, ignored requests

    // Complete every queued and pending command with `reason` and refuse new
    // ones. Called from X4N_SHUTDOWN before the server stops.
    void shutdown(const std::string& reason);

private:
    struct Command {
        uint64_t id = 0;
        CommandType type{};
        std::string param;
        std::chrono::steady_clock::time_point not_before;
        uint64_t save_started = 0;   // SaveGame: FILETIME right before the game was asked to save
        std::promise<std::string> result;
        bool done = false;        // result set (guarded by mutex_)
        bool cancelled = false;   // the caller stopped waiting (guarded by mutex_)
        bool started = false;     // taken from the queue to run (guarded by mutex_)
    };
    using CommandPtr = std::shared_ptr<Command>;

    // Where a load or new game stands. Stored in the stash as a byte.
    enum class Loading : uint8_t {
        None = 0,
        Requested = 1,    // handed to the game by X4MCP; the game has not acted on it yet
        InProgress = 2,   // the game is building the world (the player exists)
    };

    bool can_run(const Command& cmd) const;
    void run(const CommandPtr& cmd);
    void send_to_lua(const CommandPtr& cmd, const char* lua_event);
    std::string run_native(const Command& cmd);
    std::string check_save(const Command& cmd, std::string result) const;
    void complete(const CommandPtr& cmd, std::string result);
    void set_loading_locked(Loading phase);
    void persist_locked();

    const int default_timeout_ms_;
    const int ignored_request_ms_;

    mutable std::mutex mutex_;
    std::condition_variable state_cv_;   // state_ changed or shutdown began
    bool closed_ = false;
    std::string closed_reason_;
    uint64_t next_id_ = 1;                              // set from the instance number at init
    std::deque<CommandPtr> queue_;                      // waiting for the UI thread
    std::unordered_map<uint64_t, CommandPtr> pending_;  // waiting for Lua
    std::vector<uint64_t> lua_cancels_;                 // ids Lua must drop

    GameState state_;
    Loading loading_ = Loading::None;
    std::string session_id_;
    // A load or new game requested from this DLL instance. If the game
    // accepts it, it unloads this DLL; if this instance is still running
    // frames long after, the game ignored the request.
    bool watching_request_ = false;
    bool ready_before_request_ = false;
    uint32_t request_frames_ = 0;
    std::chrono::steady_clock::time_point request_time_;
    uint32_t frame_counter_ = 0;

    std::string x4native_version_;
    std::string game_version_;
};

} // namespace x4mcp
