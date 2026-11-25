# ---------------------------------------------------------------------------
# Test programs. Built only with -DX4MCP_BUILD_TESTS=ON; never part of the
# extension.
#   x4mcp_harness — runs the MCP server sources outside the game (harness.cpp)
#   x4mcp_dlltest — loads the built extension DLL behind a fake X4Native
#                   (dll_test.cpp); run it as: x4mcp_dlltest <dll> <work dir>
# ---------------------------------------------------------------------------
add_executable(x4mcp_harness
    harness.cpp
    ${CMAKE_SOURCE_DIR}/src/mcp_server.cpp
    ${CMAKE_SOURCE_DIR}/src/game_commands.cpp
    ${CMAKE_SOURCE_DIR}/src/game_files.cpp
    ${CMAKE_SOURCE_DIR}/src/config.cpp
)

target_include_directories(x4mcp_harness PRIVATE
    "${CMAKE_SOURCE_DIR}/X4Native/sdk"
    "${CMAKE_SOURCE_DIR}/src"
)

target_link_libraries(x4mcp_harness PRIVATE
    httplib::httplib
    nlohmann_json::nlohmann_json
    shell32
    ole32
    ws2_32
    psapi
)

target_compile_definitions(x4mcp_harness PRIVATE
    NOMINMAX
    X4MCP_VERSION="${X4MCP_VERSION_RESOLVED}"
)

add_executable(x4mcp_dlltest dll_test.cpp)

target_include_directories(x4mcp_dlltest PRIVATE "${CMAKE_SOURCE_DIR}/X4Native/sdk")

target_link_libraries(x4mcp_dlltest PRIVATE
    httplib::httplib
    nlohmann_json::nlohmann_json
    ws2_32
)

target_compile_definitions(x4mcp_dlltest PRIVATE NOMINMAX)
add_dependencies(x4mcp_dlltest x4native_x4mcp)
