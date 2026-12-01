#pragma once

#include <string>

namespace doomnet {

// One physical line, prefixed with this process id:
//   timestamp level pid=1234 component: sentence
// Newlines in the text are spaces, so a reader can split the file on lines.
// The write is serialized with Local\DoomNetLog and waits at most one second.
// Returns false if the line was not written. Never opens a console.
bool log_event(const wchar_t* level, const wchar_t* component, const wchar_t* detail);

// Same file, without a component prefix. Tests use this for the tear check.
bool log_line(const wchar_t* level, const wchar_t* message);

// Logs never grow without a limit. Each log file may reach this many bytes,
// and the file it replaces is kept once as "<name>.previous", so the logs and
// their previous copies stay under 1 GB together.
unsigned long long log_max_bytes();

// Moves "<path>" to "<path>.previous", replacing an older ".previous".
// Returns true when the file was moved or was not there.
bool log_rotate_file(const std::wstring& path);

// Rotates "<path>" only when it has reached "limit_bytes". Returns true when it rotated.
bool log_rotate_if_larger(const std::wstring& path, unsigned long long limit_bytes);

// Starts a new session: the log files of the session before this one become
// ".previous" (the one before that is deleted). Call once, by the owner, at startup.
void log_start_new_session(const std::wstring& root);

// "Windows error 2 (The system cannot find the file specified.)"
// The number is always present. The words are the system message when Windows has one.
std::wstring windows_error_text(unsigned long code);

}
