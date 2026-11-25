-- lua_bridge_test.lua — runs extension/ui/x4mcp.lua against stubs of the
-- game's Lua API and checks what it sends back to C++.
-- Run by run_lua_tests.py, which sets X4MCP_LUA_PATH. Returns a report;
-- lines starting with "JSON " carry payloads the runner parses as JSON.
--
-- The real LuaJIT ffi module is used, so every ffi.cdef declaration in
-- x4mcp.lua goes through LuaJIT's own parser; only ffi.C (the game's
-- exports, which do not exist here) is replaced.

local report, pass, fail = {}, 0, 0
local function check(ok, what, detail)
    if ok then pass = pass + 1 else fail = fail + 1 end
    report[#report + 1] = (ok and "PASS  " or "FAIL  ") .. what .. (detail and ("  -- " .. tostring(detail)) or "")
end

-- ---------------------------------------------------------------------------
-- Stubs: ffi.C and the game's globals
-- ---------------------------------------------------------------------------
local real_ffi = require("ffi")
local game = { player = 42, list_ready = true, tutorial = false, saving_possible = true }
local C = {
    GetPlayerID = function() return game.player end,
    IsSaveListLoadingComplete = function() return game.list_ready end,
    ReloadSaveList = function() game.reloaded = true end,
    GetCurrentGameTime = function() return 123.5 end,
    IsNewGame = function() return false end,
    IsTutorial = function() return game.tutorial end,
    IsStartmenu = function() return game.player == 0 end,
    GetGameStartName = function() return "x4ep1_gamestart_argon" end,
    GetSaveInquiryText = function() return "not now" end,
}
local cdef_errors = {}
package.loaded.ffi = setmetatable({
    C = C,
    cdef = function(decl)
        local ok, err = pcall(real_ffi.cdef, decl)
        if not ok then cdef_errors[#cdef_errors + 1] = decl .. " -> " .. tostring(err) end
        if not ok then error(err) end
    end,
}, { __index = real_ffi })

-- The game calls every handler of an event under pcall: an error in one
-- handler does not stop the others or the caller.
local handlers, sent, calls, debug_errors = {}, {}, {}, {}
function RegisterEvent(name, fn)
    handlers[name] = handlers[name] or {}
    table.insert(handlers[name], fn)
end
function CallEventScripts(name, param)
    if name == "x4mcp.result" or name == "x4mcp.loading" then table.insert(sent, { name, param }) end
    for _, fn in ipairs(handlers[name] or {}) do
        local ok, err = pcall(fn, name, param)
        if not ok then table.insert(debug_errors, "handler error: " .. tostring(err)) end
    end
end
function SetScript() end
local now = 100
function getElapsedTime() return now end
function DebugError(s) table.insert(debug_errors, tostring(s)) end

local saves = {
    { filename = "save_001", name = "#001", description = "", location = "Argon Prime", time = "t1", rawtime = 1000, isonline = false },
    { filename = "save_002", name = 'My "best" save', description = "two\nlines\t\1", location = "Hatikvah", time = "t2", rawtime = 3000, isonline = false },
    { filename = "quicksave", name = "q", description = "", location = "Grand Exchange", time = "t3", rawtime = 2000 },
}
function GetSaveList()
    local copy = {}
    for i, s in ipairs(saves) do copy[i] = s end
    return copy
end
local load_fails, save_reports = false, nil
function LoadGame(f) if load_fails then error("load refused") end table.insert(calls, "LoadGame " .. f) end
function NewGame(g) table.insert(calls, "NewGame " .. g) end
function SaveGame(f, n)
    table.insert(calls, "SaveGame " .. f .. " " .. n)
    -- Some saves report back during the call already.
    if save_reports ~= nil then CallEventScripts("gameSaved", save_reports) end
end
function QuitGame() table.insert(calls, "QuitGame") end
function ExecuteDebugCommand(verb, params)
    if verb == "explode" then error("bad verb") end
    table.insert(calls, "Debug " .. verb .. " [" .. params .. "]")
end
function IsSavingPossible(online) return game.saving_possible end
function GetRegisteredModules()
    return {
        { id = "x4ep1_gamestart_argon", available = true, tutorial = false },
        { id = "x4ep1_gamestart_tutorial1", available = true, tutorial = true },
        { id = "dlc_start", available = false },
        { id = "secret_start", available = true, unlockhidden = true, unlocked = false },
        { id = "earned_start", available = true, unlockhidden = true, unlocked = true },
    }
end
_G.__X4NATIVE_API = { get_loaded_extensions = function() return '[{"id":"x4mcp","name":"X4MCP"}]' end }

dofile(X4MCP_LUA_PATH)
check(#cdef_errors == 0, "every ffi.cdef in x4mcp.lua parses with LuaJIT", table.concat(cdef_errors, "; "))

-- ---------------------------------------------------------------------------
-- Helpers
-- ---------------------------------------------------------------------------
local function request(event, param) CallEventScripts("x4mcp." .. event, param) end
local function result_of(id)
    for _, e in ipairs(sent) do
        if e[1] == "x4mcp.result" and string.sub(e[2], 1, #id + 1) == id .. "|" then
            return string.sub(e[2], #id + 2)
        end
    end
    return nil
end
local function last_call() return calls[#calls] end
local function index_of(name, param)
    for i, e in ipairs(sent) do if e[1] == name and (param == nil or e[2] == param) then return i end end
    return nil
end

-- ---------------------------------------------------------------------------
-- Requests without an id are reported, not answered
-- ---------------------------------------------------------------------------
request("chat_command", "connect 1.2.3.4")
check(#sent == 0 and #debug_errors == 1 and string.find(debug_errors[1], "<request id>|<payload>", 1, true),
      "a request without an id is reported with DebugError", debug_errors[1])

-- ---------------------------------------------------------------------------
-- Chat command
-- ---------------------------------------------------------------------------
request("chat_command", "1|/connect 1.2.3.4")
check(result_of("1") == "ok:connect" and last_call() == "Debug connect [1.2.3.4]", "chat command split into verb and params", result_of("1"))
request("chat_command", "2|explode")
check(result_of("2") and string.find(result_of("2"), "^error:.*bad verb") ~= nil, "a failing ExecuteDebugCommand answers error", result_of("2"))
request("chat_command", "3| spaced")
check(result_of("3") and string.sub(result_of("3"), 1, 6) == "error:", "command starting with whitespace answers error", result_of("3"))

-- ---------------------------------------------------------------------------
-- List saves and game state
-- ---------------------------------------------------------------------------
request("list_saves", "4|")
local r = result_of("4")
check(r and string.sub(r, 1, 4) == "ok:[", "list_saves answers ok:[...]", r and string.sub(r, 1, 40))
report[#report + 1] = "JSON list_saves " .. string.sub(r or "", 4)
check(string.find(r or "", '"filename":"save_002"', 1, true) < string.find(r or "", '"filename":"quicksave"', 1, true),
      "list_saves is sorted newest first")
game.list_ready = false
request("list_saves", "5|")
check(result_of("5") == "error:save list loading, try again" and game.reloaded, "list_saves while the list loads: error and ReloadSaveList")
game.list_ready = true

request("get_state", "6|")
r = result_of("6")
check(r and string.sub(r, 1, 4) == "ok:{", "get_state answers ok:{...}", r)
report[#report + 1] = "JSON get_state " .. string.sub(r or "", 4)
game.player = 0
request("get_state", "7|")
report[#report + 1] = "JSON get_state_no_player " .. string.sub(result_of("7") or "", 4)
check(not string.find(result_of("7") or "", "game_time", 1, true), "get_state without a player has no game details")
game.player = 42

-- ---------------------------------------------------------------------------
-- Load game: C++ sends it once the save list is loaded; Lua acts at once.
-- ---------------------------------------------------------------------------
request("load_game", "8|latest")
check(result_of("8") == "ok:save_002" and last_call() == "LoadGame save_002", "load_game 'latest' loads the newest save", result_of("8"))
check(index_of("x4mcp.loading", "1") and index_of("x4mcp.loading", "1") < index_of("x4mcp.result", "8|ok:save_002"),
      "x4mcp.loading '1' is sent before the answer to the load")
request("load_game", "11|nonexistent")
check(result_of("11") == "error:save not found: nonexistent", "unknown save answers error", result_of("11"))
request("load_game", "12|hatikvah")
check(result_of("12") == "ok:save_002", "load by part of the location", result_of("12"))
load_fails = true
request("load_game", "13|save_001")
load_fails = false
check(result_of("13") and string.find(result_of("13"), "load refused", 1, true) and index_of("x4mcp.loading", "0"),
      "a failing LoadGame answers error and sends x4mcp.loading '0'", result_of("13"))

-- ---------------------------------------------------------------------------
-- New game: C++ has waited for the delay; the payload is the id only.
-- ---------------------------------------------------------------------------
request("new_game", "14|x4ep1_gamestart_tutorial1")
check(result_of("14") == "ok:x4ep1_gamestart_tutorial1 (tutorial start: it cannot be saved)" and
      last_call() == "NewGame x4ep1_gamestart_tutorial1", "new_game starts at once and flags tutorials", result_of("14"))
request("new_game", "15|nope")
check(result_of("15") and string.find(result_of("15"), "unknown gamestart 'nope'; known: x4ep1_gamestart_argon", 1, true)
      and not string.find(result_of("15"), "secret_start", 1, true) and string.find(result_of("15"), "earned_start", 1, true),
      "unknown gamestart answers error with the ids the menu offers (no hidden locked ones)", result_of("15"))
request("new_game", "16|dlc_start")
check(result_of("16") and string.find(result_of("16"), "not available", 1, true), "unavailable gamestart answers error")
request("new_game", "17|secret_start")
check(result_of("17") == "error:gamestart 'secret_start' is locked", "a hidden, locked gamestart is refused", result_of("17"))
request("new_game", "18|bad id")
check(result_of("18") == "error:invalid gamestart id", "malformed gamestart answers error", result_of("18"))

-- ---------------------------------------------------------------------------
-- Save game: SaveGame at once; the answer comes with gameSaved.
-- ---------------------------------------------------------------------------
request("save_game", "19|save_005|0|")
check(last_call() == "SaveGame save_005 #005" and result_of("19") == nil,
      "SaveGame is called at once with the game's default name; no answer yet", last_call())
request("save_game", "20|save_006|0|")
check(result_of("20") == "error:another save is in progress", "a second save while one runs is refused", result_of("20"))
CallEventScripts("gameSaved", true)
check(result_of("19") == "ok:save_005", "gameSaved(true) answers ok", result_of("19"))
CallEventScripts("gameSaved", true)
check(#sent == index_of("x4mcp.result", "19|ok:save_005"), "a gameSaved with no save of ours waiting is ignored")

request("save_game", "21|save_001|1|Named | save")
CallEventScripts("gameSaved", false)
check(last_call() == "SaveGame save_001 Named | save" and result_of("21") == "error:the game reports that the save failed",
      "gameSaved(false) answers error", result_of("21"))

save_reports = true
request("save_game", "22|save_007|1|x")
save_reports = nil
check(result_of("22") == "ok:save_007", "a report that comes during SaveGame itself is answered", result_of("22"))

request("save_game", "23|save_008|0|")
CallEventScripts("x4mcp.cancel", "23")
request("save_game", "24|save_009|0|")
check(result_of("24") == "error:another save is in progress",
      "while a cancelled save may still run, a new save is refused", result_of("24"))
CallEventScripts("gameSaved", true)
check(result_of("23") == nil, "a cancelled save is not answered when it finishes")
request("save_game", "30|save_008|0|")
check(last_call() == "SaveGame save_008 #008", "after the cancelled save finished, the next save can start")
CallEventScripts("x4mcp.cancel", "30")
now = now + 121
request("save_game", "31|save_009|0|")
check(last_call() == "SaveGame save_009 #009", "a cancelled save never reported blocks new saves for 120 s at most")
CallEventScripts("gameSaved", true)

request("save_game", "25|save_011|0|")
check(result_of("25") == "error:invalid save slot", "slot save_011 refused")
game.tutorial = true
request("save_game", "26|save_006|0|")
game.tutorial = false
check(result_of("26") == "error:tutorial game starts cannot be saved", "tutorial refused")
game.saving_possible = false
request("save_game", "27|save_006|0|")
game.saving_possible = true
check(result_of("27") == "error:the game does not allow saving now: not now", "IsSavingPossible false refused with the game's reason", result_of("27"))
game.player = 0
request("save_game", "28|save_006|0|")
game.player = 42
check(result_of("28") == "error:no game is loaded", "no player: refused")

-- ---------------------------------------------------------------------------
-- Quit
-- ---------------------------------------------------------------------------
request("quit_game", "29|")
check(result_of("29") == "ok" and last_call() == "QuitGame", "quit answers ok, then quits")

check(#debug_errors == 1, "no handler raised an error", table.concat(debug_errors, "; "))

report[#report + 1] = string.format("%d passed, %d failed", pass, fail)
return table.concat(report, "\n")
