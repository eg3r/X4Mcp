#pragma once
// ---------------------------------------------------------------------------
// game_files.h — access to files in the player's X4 profile folder
//
// The profile folder is <Documents>\Egosoft\X4\<profile id>. It holds the
// saves (save\), the X4Native logs (x4native\) and, when the game is started
// with "-logfile debuglog.txt", the game's own debug log.
//
// set_save_folder() runs on the UI thread (the game's GetSaveFolderPath may
// only be called there); everything else may be called from any thread.
// ---------------------------------------------------------------------------
#include <cstdint>
#include <string>

namespace x4mcp {

// Remember the game's save folder, as its GetSaveFolderPath() reports it
// ("<profile>\save\"). Returns true when it names an existing folder. Until
// that happens, the most recently used profile folder is used instead.
bool set_save_folder(const char* save_folder);

// True once set_save_folder() got a usable answer from the game.
bool save_folder_known();

// True when `slot` (e.g. "save_003") already has a save file in the
// profile's save folder (compressed or not).
bool save_slot_file_exists(const std::string& slot);

// Last write time of the slot's save file in FILETIME ticks (100 ns since
// 1601), or 0 when it has none.
uint64_t save_slot_write_time(const std::string& slot);

// The current time in FILETIME ticks, comparable with save_slot_write_time().
uint64_t now_filetime();

// A file name the log tool may write to: a plain name (letters, digits, '_',
// '-', '.'; no separators, no "..", not a device name) ending in .log or .txt.
bool is_plain_log_name(const std::string& name);

// The last `lines` lines of one of the logs X4MCP may read:
//   source "x4native"  — <profile>\x4native\x4native.log (framework log)
//   source "extension" — <profile>\x4native\<extension>\<file>, where file
//                        defaults to "<extension>.log"
//   source "game"      — <profile>\debuglog.txt
// `extension` and `file` must be plain names, so nothing outside those
// locations can be read. Reads at most the last 1 MiB of the file and returns
// at most 64 KiB of text, headed by the file's path relative to the profile
// folder. Returns the text, or "error:<reason>".
std::string read_log_tail(const std::string& source, const std::string& extension,
                          const std::string& file, int lines);

} // namespace x4mcp
