#pragma once

// Test-only C API declarations for hosts with the SQLite runtime but
// without development headers. The fixture links the real SQLite library.
struct sqlite3;
struct sqlite3_stmt;

extern "C"
{
int sqlite3_open_v2(char const*, sqlite3**, int, char const*);
int sqlite3_close(sqlite3*);
int sqlite3_exec(sqlite3*, char const*, int (*)(void*, int, char**, char**), void*, char**);
int sqlite3_prepare_v2(sqlite3*, char const*, int, sqlite3_stmt**, char const**);
int sqlite3_bind_blob(sqlite3_stmt*, int, void const*, int, void (*)(void*));
int sqlite3_bind_int(sqlite3_stmt*, int, int);
int sqlite3_step(sqlite3_stmt*);
int sqlite3_finalize(sqlite3_stmt*);
int sqlite3_get_autocommit(sqlite3*);
int sqlite3_changes(sqlite3*);
int sqlite3_column_type(sqlite3_stmt*, int);
int sqlite3_column_int(sqlite3_stmt*, int);
long long sqlite3_column_int64(sqlite3_stmt*, int);
int sqlite3_column_bytes(sqlite3_stmt*, int);
unsigned char const* sqlite3_column_text(sqlite3_stmt*, int);
void const* sqlite3_column_blob(sqlite3_stmt*, int);
}

inline constexpr int SQLITE_OK = 0;
inline constexpr int SQLITE_ROW = 100;
inline constexpr int SQLITE_DONE = 101;
inline constexpr int SQLITE_INTEGER = 1;
inline constexpr int SQLITE_BLOB = 4;
inline constexpr int SQLITE_NULL = 5;
inline constexpr int SQLITE_OPEN_READONLY = 0x00000001;
inline constexpr int SQLITE_OPEN_READWRITE = 0x00000002;
inline constexpr int SQLITE_OPEN_NOFOLLOW = 0x01000000;
inline constexpr void (*SQLITE_STATIC)(void*) = nullptr;
