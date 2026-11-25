// ---------------------------------------------------------------------------
// game_commands.cpp — bridge between the MCP server's HTTP threads and the
// game's UI thread (see game_commands.h)
// ---------------------------------------------------------------------------
#include "game_commands.h"
#include "game_files.h"

#include <x4native.h>
#include <nlohmann/json.hpp>

#include <charconv>
#include <cstdio>
#include <random>
#include <string_view>

using json = nlohmann::json;

namespace x4mcp {
namespace {

// Stash keys of the persisted state (see kStateStashPrefix).
constexpr const char* kStashReady       = "x4mcp_state.ready";
constexpr const char* kStashLoading     = "x4mcp_state.loading";
constexpr const char* kStashLoadCounter = "x4mcp_state.load_counter";
constexpr const char* kStashInstance    = "x4mcp_state.instance";
constexpr const char* kStashSession     = "x4mcp_state.session";

// A load or new game counts as ignored by the game only after this many
// frames as well as ignored_request_ms: during a real load the game stops
// running frames in this Lua state, so both conditions cannot be met.
constexpr uint32_t kIgnoredRequestFrames = 300;

// The player (and, until known, the save folder) is checked every this many
// frames.
constexpr uint32_t kPeriodicCheckFrames = 60;

// A save counts as written by this request when its file is at most this
// much older than the moment the game was asked to save (FILETIME ticks,
// 100 ns): file times may be stored with whole-second precision.
constexpr uint64_t kSaveTimeTolerance = 2 * 10'000'000ULL;

// Lua event that carries each Lua-backed command, or nullptr for commands
// done in C++.
const char* lua_event_for(CommandType type) {
    switch (type) {
    case CommandType::LoadGame:           return "x4mcp.load_game";
    case CommandType::NewGame:            return "x4mcp.new_game";
    case CommandType::SaveGame:           return "x4mcp.save_game";
    case CommandType::ShutdownGame:       return "x4mcp.quit_game";
    case CommandType::ExecuteChatCommand: return "x4mcp.chat_command";
    case CommandType::ListSaves:          return "x4mcp.list_saves";
    case CommandType::GetState:           return "x4mcp.get_state";
    default:                              return nullptr;
    }
}

uint64_t player_id() {
    auto* game = x4n::game();
    return (game && game->GetPlayerID) ? static_cast<uint64_t>(game->GetPlayerID()) : 0;
}

bool is_start_menu() {
    auto* game = x4n::game();
    return game && game->IsStartmenu && game->IsStartmenu();
}

bool save_list_ready() {
    auto* game = x4n::game();
    return !game || !game->IsSaveListLoadingComplete || game->IsSaveListLoadingComplete();
}

// The parts of a SaveGame param: "<slot>|<overwrite 0/1>|<name>".
std::string save_slot_of(const std::string& param) {
    return param.substr(0, param.find('|'));
}

bool save_overwrite_of(const std::string& param) {
    auto bar = param.find('|');
    return bar != std::string::npos && bar + 1 < param.size() && param[bar + 1] == '1';
}

std::string new_session_id() {
    std::random_device rd;
    uint64_t v = (uint64_t(rd()) << 32) | rd();
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", (unsigned long long)v);
    return buf;
}

} // namespace

GameCommandQueue::GameCommandQueue(int default_timeout_ms, int ignored_request_ms)
    : default_timeout_ms_(default_timeout_ms), ignored_request_ms_(ignored_request_ms) {}

// ---------------------------------------------------------------------------
// HTTP threads
// ---------------------------------------------------------------------------
std::string GameCommandQueue::execute(CommandType type, const std::string& param,
                                      int timeout_ms, int delay_ms) {
    if (timeout_ms <= 0) timeout_ms = default_timeout_ms_;

    auto cmd = std::make_shared<Command>();
    cmd->type = type;
    cmd->param = param;
    cmd->not_before = std::chrono::steady_clock::now() + std::chrono::milliseconds(delay_ms);
    auto future = cmd->result.get_future();
    {
        std::lock_guard lock(mutex_);
        if (closed_) return closed_reason_;
        cmd->id = next_id_++;
        queue_.push_back(cmd);
    }

    if (future.wait_for(std::chrono::milliseconds(timeout_ms)) == std::future_status::ready)
        return future.get();

    {
        std::lock_guard lock(mutex_);
        if (!cmd->done) {
            // Not run yet: process_pending skips it. Already with Lua: forget
            // it so a late answer is dropped, and tell Lua to stop waiting.
            cmd->cancelled = true;
            if (pending_.erase(cmd->id)) lua_cancels_.push_back(cmd->id);
            return cmd->started
                ? "error:timeout waiting for the game; the request may already have been handed to "
                  "the game, so its effect may still happen"
                : "error:timeout waiting for the game; the request was cancelled before it ran";
        }
    }
    // The result arrived just as the wait ended.
    return future.get();
}

GameState GameCommandQueue::state() const {
    std::lock_guard lock(mutex_);
    return state_;
}

std::string GameCommandQueue::session_id() const {
    std::lock_guard lock(mutex_);
    return session_id_;
}

WaitResult GameCommandQueue::wait_until_ready(uint32_t min_load_counter,
                                              std::chrono::milliseconds timeout) {
    std::unique_lock lock(mutex_);
    auto reached = [&] {
        return state_.ready && !state_.loading && state_.load_counter >= min_load_counter;
    };
    state_cv_.wait_for(lock, timeout, [&] { return closed_ || reached(); });
    if (reached()) return WaitResult::Done;
    return closed_ ? WaitResult::Closed : WaitResult::Timeout;
}

// ---------------------------------------------------------------------------
// UI thread — commands
// ---------------------------------------------------------------------------
void GameCommandQueue::set_versions(std::string x4native, std::string game) {
    x4native_version_ = std::move(x4native);
    game_version_ = std::move(game);
}

bool GameCommandQueue::can_run(const Command& cmd) const {
    if (std::chrono::steady_clock::now() < cmd.not_before) return false;
    // LoadGame looks the save up in the game's save list.
    if (cmd.type == CommandType::LoadGame) return save_list_ready();
    return true;
}

void GameCommandQueue::process_pending() {
    std::vector<uint64_t> cancels;
    {
        std::lock_guard lock(mutex_);
        if (closed_) return;
        cancels.swap(lua_cancels_);
    }
    for (uint64_t id : cancels)
        x4n::raise_lua("x4mcp.cancel", std::to_string(id).c_str());

    // One command at a time from the shared queue, so a shutdown that happens
    // while a command runs still finds (and answers) everything not yet run.
    // Commands that cannot run yet go back to the queue for the next frame.
    std::vector<CommandPtr> later;
    for (;;) {
        CommandPtr cmd;
        {
            std::lock_guard lock(mutex_);
            if (closed_ || queue_.empty()) break;
            cmd = std::move(queue_.front());
            queue_.pop_front();
            if (cmd->cancelled) continue;   // the caller stopped waiting: never run it
        }
        if (!can_run(*cmd)) {
            later.push_back(std::move(cmd));
            continue;
        }
        {
            std::lock_guard lock(mutex_);
            if (cmd->cancelled) continue;
            cmd->started = true;
        }
        // Nothing may escape: the commands set aside in `later` still have to
        // go back to the queue below.
        std::string failure;
        try {
            run(cmd);
            continue;
        } catch (const std::exception& e) {
            failure = e.what();
        } catch (...) {
            failure = "unknown exception";
        }
        {
            std::lock_guard lock(mutex_);
            pending_.erase(cmd->id);
        }
        x4n::log::error("Command {} failed: {}", cmd->id, failure);
        complete(cmd, "error:internal error: " + failure);
    }
    {
        std::lock_guard lock(mutex_);
        if (!closed_) {
            queue_.insert(queue_.begin(), later.begin(), later.end());
            return;
        }
    }
    // A shutdown came while these were set aside, so it did not see them.
    for (auto& cmd : later) complete(cmd, closed_reason_);
}

void GameCommandQueue::run(const CommandPtr& cmd) {
    if (cmd->type == CommandType::SaveGame) {
        // Checked here, in the same frame and call chain in which Lua then
        // calls SaveGame, so a save written meanwhile cannot be overwritten.
        std::string slot = save_slot_of(cmd->param);
        if (!save_overwrite_of(cmd->param) && save_slot_file_exists(slot)) {
            complete(cmd, "error:slot " + slot + " already holds a save; pass overwrite=true to replace it");
            return;
        }
        cmd->save_started = now_filetime();
    }
    if (const char* lua_event = lua_event_for(cmd->type)) {
        send_to_lua(cmd, lua_event);
        return;
    }
    complete(cmd, run_native(*cmd));
}

void GameCommandQueue::send_to_lua(const CommandPtr& cmd, const char* lua_event) {
    {
        std::lock_guard lock(mutex_);
        if (cmd->cancelled) return;   // the last moment before the game is involved
        pending_[cmd->id] = cmd;
    }
    // Lua usually answers inside this call (on_lua_result runs re-entrantly),
    // so no lock may be held here.
    std::string param = std::to_string(cmd->id) + "|" + cmd->param;
    int rc = x4n::raise_lua(lua_event, param.c_str());
    if (rc != 0) {
        {
            std::lock_guard lock(mutex_);
            pending_.erase(cmd->id);
        }
        complete(cmd, std::string("error:could not raise Lua event ") + lua_event);
    }
}

std::string GameCommandQueue::run_native(const Command& cmd) {
    switch (cmd.type) {
    case CommandType::StashGet: {
        // Tagged, so the server never mistakes a stored value for an error.
        const char* val = x4n::stash::get_string(cmd.param.c_str());
        return val ? std::string("value:") + val : "not_found";
    }

    case CommandType::StashSet: {
        // param is JSON: {"key":"...","value":"..."}
        auto j = json::parse(cmd.param, nullptr, false);
        if (j.is_discarded()) return "error:invalid JSON param";
        auto key = j.value("key", "");
        auto value = j.value("value", "");
        return x4n::stash::set_string(key.c_str(), value.c_str()) ? "ok" : "error:stash_set failed";
    }

    case CommandType::StashDelete:
        return x4n::stash::remove(cmd.param.c_str()) ? "ok" : "not_found";

    case CommandType::Log: {
        // param is JSON: {"message":"...","filename":"...","level":"..."}; the
        // server has checked the file name and escaped line breaks.
        auto j = json::parse(cmd.param, nullptr, false);
        if (j.is_discarded()) return "error:invalid JSON param";
        auto message = j.value("message", "");
        auto filename = j.value("filename", "");
        auto level = j.value("level", "info");

        int log_level = X4NATIVE_LOG_INFO;
        if (level == "debug") log_level = X4NATIVE_LOG_DEBUG;
        else if (level == "warn")  log_level = X4NATIVE_LOG_WARN;
        else if (level == "error") log_level = X4NATIVE_LOG_ERROR;

        if (filename.empty()) {
            x4n::log::detail::write_ext(log_level, message);
        } else {
            x4n::log::detail::write_named(log_level, filename.c_str(), message);
        }
        return "ok";
    }

    case CommandType::RaiseLuaEvent:
    case CommandType::RaiseEvent: {
        // param is JSON: {"name":"...","param":"..." or null}
        auto j = json::parse(cmd.param, nullptr, false);
        if (j.is_discarded() || !j.contains("name") || !j["name"].is_string())
            return "error:invalid JSON param";
        auto name = j["name"].get<std::string>();
        bool has_param = j.contains("param") && j["param"].is_string();
        auto param = has_param ? j["param"].get<std::string>() : std::string();
        if (cmd.type == CommandType::RaiseLuaEvent) {
            int rc = x4n::raise_lua(name.c_str(), has_param ? param.c_str() : nullptr);
            return rc == 0 ? "ok" : "error:raise_lua_event returned " + std::to_string(rc);
        }
        // Subscribers run synchronously inside raise(), so the string stays valid.
        x4n::raise(name.c_str(), has_param ? const_cast<char*>(param.c_str()) : nullptr);
        return "ok";
    }

    default:
        return "error:unknown command";
    }
}

// Lua reported a save as finished. Confirm that it is this request's save:
// the slot's file must have been written after the game was asked to save.
std::string GameCommandQueue::check_save(const Command& cmd, std::string result) const {
    if (!result.starts_with("ok")) return result;
    std::string slot = save_slot_of(cmd.param);
    uint64_t written = save_slot_write_time(slot);
    if (written + kSaveTimeTolerance < cmd.save_started)
        return "error:the game reported a finished save, but " + slot +
               " was not written by it (did another save finish at that moment?)";
    return result;
}

void GameCommandQueue::complete(const CommandPtr& cmd, std::string result) {
    {
        std::lock_guard lock(mutex_);
        if (cmd->done) return;
        cmd->done = true;
    }
    cmd->result.set_value(std::move(result));
}

void GameCommandQueue::on_lua_result(const char* param) {
    std::string_view s = param ? param : "";
    auto bar = s.find('|');
    uint64_t id = 0;
    if (bar == std::string_view::npos ||
        std::from_chars(s.data(), s.data() + bar, id).ec != std::errc{}) {
        x4n::log::warn("Lua result without a request id ignored");
        return;
    }

    CommandPtr cmd;
    {
        std::lock_guard lock(mutex_);
        auto it = pending_.find(id);
        if (it != pending_.end()) {
            cmd = std::move(it->second);
            pending_.erase(it);
        }
    }
    if (!cmd) {
        x4n::log::info("Lua answered request {} after it was cancelled; answer dropped", id);
        return;
    }
    std::string result(s.substr(bar + 1));
    if (cmd->type == CommandType::SaveGame) result = check_save(*cmd, std::move(result));
    complete(cmd, std::move(result));
}

void GameCommandQueue::shutdown(const std::string& reason) {
    std::deque<CommandPtr> queued;
    std::unordered_map<uint64_t, CommandPtr> pending;
    {
        std::lock_guard lock(mutex_);
        if (closed_) return;
        closed_ = true;
        closed_reason_ = reason;
        queued.swap(queue_);
        pending.swap(pending_);
        lua_cancels_.clear();
    }
    state_cv_.notify_all();   // wake wait_until_ready
    for (auto& cmd : queued) complete(cmd, reason);
    for (auto& [id, cmd] : pending) complete(cmd, reason);
}

// ---------------------------------------------------------------------------
// UI thread — game state
// ---------------------------------------------------------------------------
void GameCommandQueue::set_loading_locked(Loading phase) {
    loading_ = phase;
    state_.loading = phase != Loading::None;
}

void GameCommandQueue::persist_locked() {
    x4n::stash::set(kStashReady, uint8_t(state_.ready ? 1 : 0));
    x4n::stash::set(kStashLoading, static_cast<uint8_t>(loading_));
    x4n::stash::set(kStashLoadCounter, state_.load_counter);
}

void GameCommandQueue::restore_state() {
    uint64_t pid = player_id();
    uint8_t ready = 0, loading = 0;
    uint32_t counter = 0, instance = 0;
    // The explicit template arguments matter: get(key, uint32_t*) without one
    // picks the raw overload get(key, uint32_t* out_size), which stores the size.
    bool known = x4n::stash::get<uint8_t>(kStashReady, &ready);
    x4n::stash::get<uint8_t>(kStashLoading, &loading);
    x4n::stash::get<uint32_t>(kStashLoadCounter, &counter);
    x4n::stash::get<uint32_t>(kStashInstance, &instance);
    const char* session = x4n::stash::get_string(kStashSession);

    std::lock_guard lock(mutex_);
    // Request ids continue across DLL instances: a Lua state kept through an
    // extension reload must never answer a new request with an old id.
    ++instance;
    x4n::stash::set(kStashInstance, instance);
    next_id_ = (uint64_t(instance) << 32) | 1;

    if (session && session[0]) {
        session_id_ = session;
    } else {
        session_id_ = new_session_id();
        x4n::stash::set_string(kStashSession, session_id_.c_str());
    }

    state_.load_counter = counter;
    set_loading_locked(loading <= 2 ? static_cast<Loading>(loading) : Loading::None);
    if (pid == 0) {
        // A load, a new game or the main menu: no game in this Lua state yet.
        state_.ready = false;
    } else if (loading_ == Loading::Requested) {
        // A game runs although X4MCP asked for a load or new game: the game
        // ignored that request, and this is a /reloadui. The game goes on.
        state_.ready = true;
        x4n::log::info("The previous load / new game request was not acted on; the game goes on");
    } else if (known) {
        // /reloadui: the game goes on; keep what the previous instance knew.
        state_.ready = ready != 0;
    } else {
        // First instance this session, started with a game already running
        // (installed and picked up by /reloadui). Count that game.
        state_.ready = true;
        if (state_.load_counter == 0) state_.load_counter = 1;
    }
    if (state_.ready) set_loading_locked(Loading::None);
    persist_locked();
    x4n::log::info("Game state: ready={} loading={} load_counter={}",
                   state_.ready, static_cast<int>(loading_), state_.load_counter);
}

void GameCommandQueue::on_game_loaded() {
    std::lock_guard lock(mutex_);
    if (state_.ready) return;   // /reloadui fires this too
    // The player exists; the universe is still being built.
    set_loading_locked(Loading::InProgress);
    persist_locked();
    state_cv_.notify_all();
}

void GameCommandQueue::on_universe_ready() {
    std::lock_guard lock(mutex_);
    if (!state_.ready) {
        state_.ready = true;
        ++state_.load_counter;
    }
    set_loading_locked(Loading::None);
    watching_request_ = false;
    persist_locked();
    state_cv_.notify_all();
    x4n::log::info("Game ready (load_counter {})", state_.load_counter);
}

void GameCommandQueue::on_loading(bool started) {
    uint64_t pid = started ? 0 : player_id();
    std::lock_guard lock(mutex_);
    if (started) {
        // Mark the old game as gone before the game tears down this Lua state,
        // so nobody sees it as loaded in the frames that follow.
        ready_before_request_ = state_.ready;
        state_.ready = false;
        set_loading_locked(Loading::Requested);
        watching_request_ = true;
        request_frames_ = 0;
        request_time_ = std::chrono::steady_clock::now();
    } else {
        // LoadGame/NewGame failed in Lua: nothing is loading after all.
        set_loading_locked(Loading::None);
        state_.ready = ready_before_request_ && pid != 0;
        watching_request_ = false;
    }
    persist_locked();
    state_cv_.notify_all();
}

void GameCommandQueue::on_frame() {
    bool periodic = (++frame_counter_ % kPeriodicCheckFrames) == 0;

    // Until the game reports a usable save folder, keep asking (UI thread
    // only); read_log and save_game fall back to a guess meanwhile.
    if (periodic && !save_folder_known()) {
        auto* game = x4n::game();
        if (game && game->GetSaveFolderPath) set_save_folder(game->GetSaveFolderPath());
    }

    bool request_ignored = false;
    bool check_menu = false;
    {
        std::lock_guard lock(mutex_);
        if (watching_request_) {
            ++request_frames_;
            auto elapsed = std::chrono::steady_clock::now() - request_time_;
            request_ignored = request_frames_ >= kIgnoredRequestFrames &&
                              elapsed >= std::chrono::milliseconds(ignored_request_ms_);
        }
        // "loading" that this instance did not start (restored from the stash)
        check_menu = periodic && state_.loading && !watching_request_;
        if (!request_ignored && !check_menu && !(periodic && state_.ready)) return;
    }

    uint64_t pid = player_id();
    bool in_start_menu = check_menu && pid == 0 && is_start_menu();
    std::lock_guard lock(mutex_);
    if (in_start_menu && state_.loading && !watching_request_) {
        // The game shows its start menu with no player: the load that was
        // under way was abandoned (failed, or the player went back).
        set_loading_locked(Loading::None);
        persist_locked();
        state_cv_.notify_all();
        x4n::log::info("Start menu reached while a load was under way — 'loading' cleared");
    }
    if (request_ignored && watching_request_) {
        // This Lua state is still running frames long after LoadGame/NewGame
        // was called: the game did not act on it. The old state stands.
        watching_request_ = false;
        set_loading_locked(Loading::None);
        state_.ready = ready_before_request_ && pid != 0;
        persist_locked();
        state_cv_.notify_all();
        x4n::log::warn("The game did not act on the load / new game request within {} s; "
                       "it was probably ignored (game ready={})",
                       ignored_request_ms_ / 1000, state_.ready);
    }
    if (periodic && state_.ready && pid == 0) {
        state_.ready = false;
        persist_locked();
        state_cv_.notify_all();
        x4n::log::info("Player left the game — game state reset");
    }
}

} // namespace x4mcp
