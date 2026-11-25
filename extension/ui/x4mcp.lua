-- x4mcp.lua — Lua side of the X4MCP extension
-- Loaded via extension/ui.xml in the menus environment.
--
-- The MCP server (C++, x4native_x4mcp.dll) asks this file for what only Lua
-- can do: LoadGame(filename), NewGame(gamestart), SaveGame(filename, name),
-- QuitGame(), GetSaveList(), ExecuteDebugCommand(verb, params), and the list
-- of loaded X4Native extensions.
--
-- Protocol (every param is a string):
--   C++ -> Lua  "x4mcp.<command>"  "<request id>|<payload>"
--   Lua -> C++  "x4mcp.result"     "<request id>|<result>"
--               result is "ok..." or "error:<reason>"
--   C++ -> Lua  "x4mcp.cancel"     "<request id>"
--               the caller stopped waiting: stop waiting for that save
--   Lua -> C++  "x4mcp.loading"    "1" right before LoadGame/NewGame is
--               called, "0" if that call failed
-- The request id lets C++ give each answer to the request it belongs to, so
-- concurrent calls of the same tool never mix up their results.
--
-- C++ sends a request only when it can be carried out at once (it waits for
-- the save list and for new_game's delay itself), so every game call below
-- happens inside the event handler that received the request. Only a save
-- stays open until the game reports it finished.

local ffi = require("ffi")
local C = ffi.C

-- One cdef per declaration: one that clashes with another file's cdef must
-- not take the others with it.
for _, decl in ipairs({
    "typedef uint64_t UniverseID;",
    "UniverseID GetPlayerID(void);",
    "bool IsSaveListLoadingComplete(void);",
    "void ReloadSaveList(void);",
    "double GetCurrentGameTime(void);",
    "bool IsNewGame(void);",
    "bool IsTutorial(void);",
    "bool IsStartmenu(void);",
    "const char* GetGameStartName(void);",
    "const char* GetSaveInquiryText(void);",
}) do
    pcall(ffi.cdef, decl)
end

-- ---------------------------------------------------------------------------
-- Helpers
-- ---------------------------------------------------------------------------
local function reply(id, result)
    CallEventScripts("x4mcp.result", id .. "|" .. result)
end

-- "<id>|<payload>" -> id, payload. Anything else is reported and dropped:
-- C++ always sends an id, so a request without one comes from a script
-- written for an older version of this protocol.
local function parse_request(event, param)
    local id, payload
    if type(param) == "string" then id, payload = string.match(param, "^(%d+)|(.*)$") end
    if not id and DebugError then
        DebugError("X4MCP: '" .. event .. "' needs a param of the form '<request id>|<payload>'; ignored")
    end
    return id, payload
end

-- Calls a C function without arguments; nil when it is missing or fails.
local function call_c(name)
    local ok, value = pcall(function() return C[name]() end)
    if ok then return value end
    return nil
end

local function c_string(name)
    local ok, value = pcall(function()
        local p = C[name]()
        if p ~= nil then return ffi.string(p) end
        return nil
    end)
    if ok then return value end
    return nil
end

local function player_id()
    local pid = call_c("GetPlayerID")
    return pid and tonumber(pid) or 0
end

local function save_list_ready()
    return call_c("IsSaveListLoadingComplete") == true
end

local function json_string(s)
    s = string.gsub(tostring(s), '[%c"\\]', function(c)
        if c == '"' then return '\\"' end
        if c == "\\" then return "\\\\" end
        if c == "\n" then return "\\n" end
        if c == "\r" then return "\\r" end
        if c == "\t" then return "\\t" end
        return string.format("\\u%04x", string.byte(c))
    end)
    return '"' .. s .. '"'
end

local function json_value(v)
    local t = type(v)
    if t == "nil" then return "null" end
    if t == "boolean" then return tostring(v) end
    if t == "number" then
        if v ~= v or v == math.huge or v == -math.huge then return "null" end
        if v == math.floor(v) and math.abs(v) < 1e15 then return string.format("%.0f", v) end
        return string.format("%.17g", v)
    end
    return json_string(v)
end

-- Hands a load or new game to the game. C++ marks the game as loading first:
-- once the game has accepted the call, it soon destroys this Lua state.
local function start_loading(id, ok_result, fn, arg)
    CallEventScripts("x4mcp.loading", "1")
    local ok, err = pcall(fn, arg)
    if ok then
        reply(id, ok_result)
    else
        CallEventScripts("x4mcp.loading", "0")
        reply(id, "error:" .. tostring(err))
    end
end

-- The save handed to the game and not yet reported finished:
-- { id, slot, started, cancelled }
local saving = nil

-- A cancelled save still blocks new ones until the game reports it, at most
-- this many seconds: a second SaveGame must not start while one may run.
local CANCELLED_SAVE_LIMIT = 120

-- The caller stopped waiting: nobody needs the game's report any more.
RegisterEvent("x4mcp.cancel", function(_, id)
    if saving and saving.id == id then saving.cancelled = true end
end)

-- ---------------------------------------------------------------------------
-- Load game: payload is a save filename, part of its name, or "latest".
-- ---------------------------------------------------------------------------
local function find_save(savegames, save_name)
    if save_name == "latest" then return savegames[1] end
    -- Filename first, then displayed name / location / filename substring
    local name_lower = string.lower(save_name)
    for _, save in ipairs(savegames) do
        if string.lower(save.filename) == name_lower then return save end
    end
    for _, save in ipairs(savegames) do
        local loc = string.lower(save.location or "")
        local desc = string.lower(save.description or "")
        if string.find(loc, name_lower, 1, true)
           or string.find(desc, name_lower, 1, true)
           or string.find(string.lower(save.filename), name_lower, 1, true) then
            return save
        end
    end
    return nil
end

RegisterEvent("x4mcp.load_game", function(event, param)
    local id, save_name = parse_request(event, param)
    if not id then return end
    if save_name == "" then reply(id, "error:no save name provided") return end

    local savegames = GetSaveList()
    if not savegames or #savegames == 0 then
        reply(id, "error:no saves found")
        return
    end
    table.sort(savegames, function(a, b) return a.rawtime > b.rawtime end)   -- newest first
    local target = find_save(savegames, save_name)
    if not target then
        reply(id, "error:save not found: " .. save_name)
        return
    end
    start_loading(id, "ok:" .. target.filename, LoadGame, target.filename)
end)

-- ---------------------------------------------------------------------------
-- New game: payload is the gamestart id. C++ has already waited for the
-- delay (the game's menus also call NewGame a moment after the click).
-- ---------------------------------------------------------------------------
RegisterEvent("x4mcp.new_game", function(event, param)
    local id, gamestart = parse_request(event, param)
    if not id then return end
    if not string.match(gamestart, "^[%w_%-]+$") then reply(id, "error:invalid gamestart id") return end

    -- Check the id against the game's gamestarts when that list is available.
    -- Like the game's menu, starts that are hidden until unlocked are only
    -- offered once unlocked.
    local tutorial = false
    if type(GetRegisteredModules) == "function" then
        local ok, modules = pcall(GetRegisteredModules)
        if ok and type(modules) == "table" then
            local found, known = nil, {}
            for _, module in ipairs(modules) do
                local offered = (not module.unlockhidden) or module.unlocked
                if offered then table.insert(known, tostring(module.id)) end
                if module.id == gamestart then found = module end
            end
            if not found then
                reply(id, "error:unknown gamestart '" .. gamestart .. "'; known: " .. table.concat(known, ", "))
                return
            end
            if found.unlockhidden and not found.unlocked then
                reply(id, "error:gamestart '" .. gamestart .. "' is locked")
                return
            end
            if found.available == false then
                reply(id, "error:gamestart '" .. gamestart .. "' is not available (missing DLC?)")
                return
            end
            tutorial = found.tutorial == true
        end
    end

    local result = "ok:" .. gamestart
    if tutorial then result = result .. " (tutorial start: it cannot be saved)" end
    start_loading(id, result, NewGame, gamestart)
end)

-- ---------------------------------------------------------------------------
-- Save game: payload is "<slot>|<overwrite 0/1>|<name>". C++ has checked the
-- slot file in this same call chain. The answer goes out when the game
-- reports the save with its "gameSaved" event; C++ then confirms the file.
-- ---------------------------------------------------------------------------
RegisterEvent("x4mcp.save_game", function(event, param)
    local id, payload = parse_request(event, param)
    if not id then return end
    local slot, _, name = string.match(payload, "^([^|]*)|([01])|(.*)$")
    local number = slot and tonumber(string.match(slot, "^save_(%d%d%d)$"))
    if not number or number < 1 or number > 10 then
        reply(id, "error:invalid save slot")
        return
    end
    if saving and saving.cancelled and getElapsedTime() - saving.started > CANCELLED_SAVE_LIMIT then
        saving = nil   -- the game never reported that save
    end
    if saving then reply(id, "error:another save is in progress") return end
    if player_id() == 0 then reply(id, "error:no game is loaded") return end
    if call_c("IsTutorial") == true then
        reply(id, "error:tutorial game starts cannot be saved")
        return
    end
    if type(IsSavingPossible) == "function" then
        local ok, possible = pcall(IsSavingPossible, false)
        if ok and possible == false then
            local reason = c_string("GetSaveInquiryText") or ""
            reply(id, "error:the game does not allow saving now" .. (reason ~= "" and (": " .. reason) or ""))
            return
        end
    end
    -- "#NNN" is how the game's save menu stores "no name given" for a slot.
    if name == "" then name = string.format("#%03d", number) end

    -- Set before the call: the report may come during it.
    saving = { id = id, slot = slot, started = getElapsedTime(), cancelled = false }
    local ok, err = pcall(SaveGame, slot, name)
    if not ok and saving and saving.id == id then
        saving = nil
        reply(id, "error:" .. tostring(err))
    end
end)

-- The game finished a save (its menus wait for this event, too).
RegisterEvent("gameSaved", function(_, success)
    local req = saving
    if not req then return end
    saving = nil
    if req.cancelled then return end
    if success and success ~= 0 then
        reply(req.id, "ok:" .. req.slot)
    else
        reply(req.id, "error:the game reports that the save failed")
    end
end)

-- ---------------------------------------------------------------------------
-- Quit game. The answer goes out first: the process ends right after.
-- ---------------------------------------------------------------------------
RegisterEvent("x4mcp.quit_game", function(event, param)
    local id = parse_request(event, param)
    if not id then return end
    if type(QuitGame) ~= "function" then reply(id, "error:QuitGame is not available") return end
    reply(id, "ok")
    QuitGame()
end)

-- ---------------------------------------------------------------------------
-- Chat command: payload like "connect 192.168.1.1", split into verb and
-- params as the game's chat window does. ExecuteDebugCommand reports nothing
-- back, so "ok" only means the command was handed to the game.
-- ---------------------------------------------------------------------------
RegisterEvent("x4mcp.chat_command", function(event, param)
    local id, command = parse_request(event, param)
    if not id then return end
    if string.sub(command, 1, 1) == "/" then command = string.sub(command, 2) end
    if command == "" or string.match(command, "^%s") then
        reply(id, "error:empty command (or it starts with whitespace)")
        return
    end

    local space = string.find(command, " ", 1, true)
    local verb, params
    if space then
        verb = string.sub(command, 1, space - 1)
        params = string.sub(command, space + 1)
    else
        verb = command
        params = ""
    end

    local ok, err = pcall(ExecuteDebugCommand, verb, params)
    if ok then
        reply(id, "ok:" .. verb)
    else
        reply(id, "error:" .. tostring(err))
    end
end)

-- ---------------------------------------------------------------------------
-- Save list: answers "ok:" followed by a JSON array of the 20 newest saves.
-- ---------------------------------------------------------------------------
RegisterEvent("x4mcp.list_saves", function(event, param)
    local id = parse_request(event, param)
    if not id then return end
    if not save_list_ready() then
        pcall(function() C.ReloadSaveList() end)
        reply(id, "error:save list loading, try again")
        return
    end

    local savegames = GetSaveList() or {}
    table.sort(savegames, function(a, b) return a.rawtime > b.rawtime end)

    local items = {}
    for i, save in ipairs(savegames) do
        if i > 20 then break end
        items[#items + 1] = "{"
            .. '"filename":' .. json_value(save.filename)
            .. ',"name":' .. json_value(save.name)
            .. ',"description":' .. json_value(save.description)
            .. ',"location":' .. json_value(save.location)
            .. ',"time":' .. json_value(save.time)
            .. ',"rawtime":' .. json_value(save.rawtime)
            .. ',"isonline":' .. json_value(save.isonline == true)
            .. "}"
    end
    reply(id, "ok:[" .. table.concat(items, ",") .. "]")
end)

-- ---------------------------------------------------------------------------
-- Game details for get_state: answers "ok:" followed by a JSON object.
-- ---------------------------------------------------------------------------
RegisterEvent("x4mcp.get_state", function(event, param)
    local id = parse_request(event, param)
    if not id then return end

    local pid = player_id()
    local fields = {
        '"player_id":' .. json_value(pid),
        '"is_startmenu":' .. json_value(call_c("IsStartmenu")),
    }
    if pid ~= 0 then
        table.insert(fields, '"game_time":' .. json_value(call_c("GetCurrentGameTime")))
        table.insert(fields, '"is_new_game":' .. json_value(call_c("IsNewGame")))
        table.insert(fields, '"is_tutorial":' .. json_value(call_c("IsTutorial")))
        table.insert(fields, '"gamestart":' .. json_value(c_string("GetGameStartName")))
    end

    -- X4Native returns the extension list as JSON text; embed it as it is.
    local extensions = "null"
    local api = _G.__X4NATIVE_API   -- set by X4Native's x4native.lua
    if api ~= nil then
        local ok, list = pcall(function() return api.get_loaded_extensions() end)
        if ok and type(list) == "string" and string.match(list, "^%s*[%[{]") then extensions = list end
    end
    table.insert(fields, '"extensions":' .. extensions)

    reply(id, "ok:{" .. table.concat(fields, ",") .. "}")
end)
