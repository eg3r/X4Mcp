cmake_minimum_required(VERSION 3.20)
project(x4mcp)

# ---------------------------------------------------------------------------
# Version the server reports (serverInfo, get_state, log): the release tag
# without its "v". The release workflow passes the tag as -DX4MCP_VERSION. A
# local build asks git when it is configured: "1.0.6-3-g1a2b3c4" is 3 commits
# after v1.0.6 (configure again to refresh it). A source tree without git
# history reports "dev".
# ---------------------------------------------------------------------------
set(X4MCP_VERSION "" CACHE STRING "Version the server reports (default: from the git tag)")
set(X4MCP_VERSION_RESOLVED "${X4MCP_VERSION}")
if(NOT X4MCP_VERSION_RESOLVED)
    find_package(Git QUIET)
    if(Git_FOUND)
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" describe --tags --match "v[0-9]*"
            WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
            OUTPUT_VARIABLE _x4mcp_describe
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET
            RESULT_VARIABLE _x4mcp_describe_rc)
        if(_x4mcp_describe_rc EQUAL 0 AND _x4mcp_describe)
            string(REGEX REPLACE "^v" "" X4MCP_VERSION_RESOLVED "${_x4mcp_describe}")
        endif()
    endif()
endif()
if(NOT X4MCP_VERSION_RESOLVED)
    set(X4MCP_VERSION_RESOLVED "dev")
endif()
# The value ends up inside a C string literal.
if(NOT X4MCP_VERSION_RESOLVED MATCHES "^[0-9A-Za-z._+-]+$")
    message(FATAL_ERROR "X4MCP_VERSION '${X4MCP_VERSION_RESOLVED}' may only contain letters, digits, '.', '_', '+' and '-'")
endif()
message(STATUS "X4MCP version: ${X4MCP_VERSION_RESOLVED}")

# ---------------------------------------------------------------------------
# Configuration
# ---------------------------------------------------------------------------
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# X4_GAME_DIR resolution: explicit > auto-detect from Steam registry
set(X4_GAME_DIR "" CACHE PATH "X4 Foundations installation directory")

if(NOT X4_GAME_DIR AND WIN32)
    get_filename_component(_STEAM_DIR
        "[HKEY_LOCAL_MACHINE\\SOFTWARE\\WOW6432Node\\Valve\\Steam;InstallPath]"
        ABSOLUTE CACHE)

    if(_STEAM_DIR AND EXISTS "${_STEAM_DIR}")
        set(_X4_CANDIDATE "${_STEAM_DIR}/steamapps/common/X4 Foundations")
        if(EXISTS "${_X4_CANDIDATE}/X4.exe")
            set(X4_GAME_DIR "${_X4_CANDIDATE}" CACHE PATH
                "X4 Foundations installation directory (auto-detected)" FORCE)
            message(STATUS "Auto-detected X4 at: ${X4_GAME_DIR}")
        endif()
    endif()
    unset(_STEAM_DIR CACHE)
    unset(_X4_CANDIDATE)
endif()

if(NOT X4_GAME_DIR)
    message(WARNING "X4_GAME_DIR not set and auto-detect failed.\n"
                    "Deploy target will be unavailable.\n"
                    "Pass -DX4_GAME_DIR=<path> or create CMakeUserPresets.json")
endif()

set(DEPLOY_DIR "${X4_GAME_DIR}/extensions/x4mcp")

# ---------------------------------------------------------------------------
# Dependencies (FetchContent)
# ---------------------------------------------------------------------------
include(FetchContent)

# cpp-httplib — single-header HTTP server
FetchContent_Declare(httplib
    GIT_REPOSITORY https://github.com/yhirose/cpp-httplib.git
    GIT_TAG        v0.18.3
    GIT_SHALLOW    TRUE
    EXCLUDE_FROM_ALL
)
FetchContent_MakeAvailable(httplib)

# nlohmann/json — JSON parsing
FetchContent_Declare(nlohmann_json
    GIT_REPOSITORY https://github.com/nlohmann/json.git
    GIT_TAG        v3.11.3
    GIT_SHALLOW    TRUE
    EXCLUDE_FROM_ALL
)
set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
set(JSON_Install    OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(nlohmann_json)

# ---------------------------------------------------------------------------
# Extension DLL
# ---------------------------------------------------------------------------
add_library(x4native_x4mcp SHARED
    src/main.cpp
    src/mcp_server.cpp
    src/game_commands.cpp
    src/game_files.cpp
    src/config.cpp
)

target_include_directories(x4native_x4mcp PRIVATE
    "${CMAKE_SOURCE_DIR}/X4Native/sdk"
    "${CMAKE_SOURCE_DIR}/src"
)

target_link_libraries(x4native_x4mcp PRIVATE
    httplib::httplib
    nlohmann_json::nlohmann_json
    # game_files.cpp: Documents folder lookup (SHGetKnownFolderPath + CoTaskMemFree)
    shell32
    ole32
)

target_compile_definitions(x4native_x4mcp PRIVATE
    NOMINMAX
    X4MCP_VERSION="${X4MCP_VERSION_RESOLVED}"
)

set_target_properties(x4native_x4mcp PROPERTIES
    PREFIX ""
    OUTPUT_NAME "x4native_x4mcp"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_SOURCE_DIR}/native"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_SOURCE_DIR}/native"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_SOURCE_DIR}/native"
    RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${CMAKE_SOURCE_DIR}/native"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_SOURCE_DIR}/native"
    LIBRARY_OUTPUT_DIRECTORY_DEBUG "${CMAKE_SOURCE_DIR}/native"
    LIBRARY_OUTPUT_DIRECTORY_RELEASE "${CMAKE_SOURCE_DIR}/native"
    LIBRARY_OUTPUT_DIRECTORY_RELWITHDEBINFO "${CMAKE_SOURCE_DIR}/native"
)

# ---------------------------------------------------------------------------
# Install rules
# ---------------------------------------------------------------------------
install(TARGETS x4native_x4mcp RUNTIME DESTINATION native)
install(FILES extension/content.xml DESTINATION .)
install(FILES extension/x4native.json DESTINATION .)
install(FILES extension/x4mcp_config.json DESTINATION .)
install(FILES extension/ui.xml DESTINATION .)
install(DIRECTORY extension/ui/ DESTINATION ui)

# ---------------------------------------------------------------------------
# Deploy target — cmake --build build --target deploy
# ---------------------------------------------------------------------------
if(X4_GAME_DIR)
    add_custom_target(deploy
        COMMAND ${CMAKE_COMMAND} -E echo "Deploying x4mcp to ${DEPLOY_DIR}"
        COMMAND ${CMAKE_COMMAND} --install "${CMAKE_BINARY_DIR}"
                --prefix "${DEPLOY_DIR}"
                --config $<CONFIG>
        COMMENT "Deploy x4mcp extension to game folder"
    )
    add_dependencies(deploy x4native_x4mcp)
else()
    message(STATUS "Deploy target unavailable (X4_GAME_DIR not set)")
endif()

# ---------------------------------------------------------------------------
# Test harness (off by default; not part of the extension)
#   cmake -B <dir> -DX4MCP_BUILD_TESTS=ON && cmake --build <dir> --target x4mcp_harness
# ---------------------------------------------------------------------------
option(X4MCP_BUILD_TESTS "Build the standalone test harness in tests/" OFF)
if(X4MCP_BUILD_TESTS)
    add_subdirectory(tests)
endif()
