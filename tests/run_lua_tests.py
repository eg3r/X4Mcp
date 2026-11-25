"""Checks extension/ui/x4mcp.lua with the LuaJIT that ships with X4.

1. Compiles x4mcp.lua (syntax check).
2. Runs tests/lua_bridge_test.lua, which loads x4mcp.lua against stubs of the
   game's Lua API, and checks that the JSON it produces parses.

Usage: python -I tests/run_lua_tests.py "<X4 folder>/lua51_64.dll"
The DLL is only loaded, never modified.
"""
import ctypes
import json
import os
import sys

LUA_GLOBALSINDEX = -10002


def main() -> int:
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    here = os.path.dirname(os.path.abspath(__file__))
    lua_file = os.path.normpath(os.path.join(here, "..", "extension", "ui", "x4mcp.lua"))
    test_file = os.path.join(here, "lua_bridge_test.lua")

    lua = ctypes.CDLL(sys.argv[1])
    lua.luaL_newstate.restype = ctypes.c_void_p
    lua.luaL_openlibs.argtypes = [ctypes.c_void_p]
    lua.luaL_loadfile.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
    lua.lua_pcall.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_int]
    lua.lua_tolstring.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p]
    lua.lua_tolstring.restype = ctypes.c_char_p
    lua.lua_settop.argtypes = [ctypes.c_void_p, ctypes.c_int]
    lua.lua_pushstring.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
    lua.lua_setfield.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_char_p]

    state = lua.luaL_newstate()
    lua.luaL_openlibs(state)
    failed = 0

    rc = lua.luaL_loadfile(state, lua_file.encode("mbcs"))
    if rc != 0:
        print("FAIL  x4mcp.lua compiles  --", lua.lua_tolstring(state, -1, None).decode("utf-8", "replace"))
        return 1
    print("PASS  x4mcp.lua compiles with the game's LuaJIT")
    lua.lua_settop(state, 0)

    lua.lua_pushstring(state, lua_file.encode("mbcs"))
    lua.lua_setfield(state, LUA_GLOBALSINDEX, b"X4MCP_LUA_PATH")
    rc = lua.luaL_loadfile(state, test_file.encode("mbcs"))
    if rc == 0:
        rc = lua.lua_pcall(state, 0, 1, 0)
    out = lua.lua_tolstring(state, -1, None)
    out = out.decode("utf-8", "replace") if out else ""
    if rc != 0:
        print("FAIL  lua_bridge_test.lua ran  --", out)
        return 1

    for line in out.splitlines():
        if line.startswith("JSON "):
            _, name, payload = line.split(" ", 2)
            try:
                value = json.loads(payload)
                print(f"PASS  {name} produced valid JSON  -- {json.dumps(value)[:150]}")
            except ValueError as e:
                failed += 1
                print(f"FAIL  {name} produced invalid JSON  -- {e}: {payload[:150]}")
        else:
            print(line)
            if line.startswith("FAIL"):
                failed += 1
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
