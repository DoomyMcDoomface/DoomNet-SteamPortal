// Spec: Threads.
// Append-only log under the data root, logs\doomnet.log. One named mutex
// covers the write so two processes cannot tear a line. The Lua logger,
// later, is the state thread only. No console.

#include "log.h"

#include "anchors.h"
#include "paths.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cstdio>
#include <string>

namespace doomnet {
namespace {

constexpr DWORD kLogWaitMs = 1000;
constexpr size_t kMaxMessage = 4096;
// Two files (the log and its previous copy) per name, so each is half of 1 GB.
constexpr unsigned long long kMaxLogBytes = 512ull * 1024ull * 1024ull;

std::wstring sanitize(const wchar_t* text) {
    std::wstring out;
    if (!text) {
        return out;
    }
    bool truncated = false;
    for (size_t i = 0; text[i] != L'\0'; ++i) {
        if (out.size() >= kMaxMessage) {
            truncated = true;
            break;
        }
        const wchar_t ch = text[i];
        if (ch == L'\r' || ch == L'\n') {
            out.push_back(L' ');
        } else {
            out.push_back(ch);
        }
    }
    if (truncated) {
        out += L" [truncated]";
    }
    return out;
}

bool utf8_from_wide(const std::wstring& in, std::string& out) {
    if (in.empty()) {
        out.clear();
        return true;
    }
    const int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, in.c_str(), static_cast<int>(in.size()), nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) {
        return false;
    }
    out.assign(static_cast<size_t>(bytes), '\0');
    const int wrote = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, in.c_str(), static_cast<int>(in.size()), out.data(), bytes, nullptr, nullptr);
    return wrote == bytes;
}

std::wstring stamp() {
    SYSTEMTIME time{};
    GetSystemTime(&time);
    wchar_t buf[40] = {};
    swprintf_s(buf, L"%04u-%02u-%02uT%02u:%02u:%02u.%03uZ", time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute, time.wSecond, time.wMilliseconds);
    return buf;
}

}  // namespace

unsigned long long log_max_bytes() {
    return kMaxLogBytes;
}

bool log_rotate_file(const std::wstring& path) {
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return true;
    }
    const std::wstring previous = path + L".previous";
    // A log that is already past the limit (from before the limit existed) is
    // not worth keeping. Only the newest part of a log would be useful, and
    // keeping it would leave the disk full.
    WIN32_FILE_ATTRIBUTE_DATA info{};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info)) {
        const unsigned long long size = (static_cast<unsigned long long>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
        if (size > kMaxLogBytes && DeleteFileW(path.c_str())) {
            DeleteFileW(previous.c_str());
            return true;
        }
    }
    if (MoveFileExW(path.c_str(), previous.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        return true;
    }
    // Something still holds the file open. Emptying it keeps it from growing.
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, TRUNCATE_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return false;
    }
    CloseHandle(handle);
    return true;
}

bool log_rotate_if_larger(const std::wstring& path, unsigned long long limit_bytes) {
    WIN32_FILE_ATTRIBUTE_DATA info{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info)) {
        return false;
    }
    const unsigned long long size = (static_cast<unsigned long long>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
    if (size < limit_bytes) {
        return false;
    }
    return log_rotate_file(path);
}

void log_start_new_session(const std::wstring& root) {
    HANDLE mutex = CreateMutexW(nullptr, FALSE, L"Local\\DoomNetLog");
    bool held = false;
    if (mutex) {
        const DWORD waited = WaitForSingleObject(mutex, kLogWaitMs);
        held = waited == WAIT_OBJECT_0 || waited == WAIT_ABANDONED;
    }
    log_rotate_file(root + L"\\logs\\doomnet.log");
    log_rotate_file(root + L"\\logs\\doomnet-hook.log");
    if (mutex) {
        if (held) {
            ReleaseMutex(mutex);
        }
        CloseHandle(mutex);
    }
    // The player keeps its own logs next to its settings.
    log_rotate_file(root + L"\\player\\backend\\data\\frontend_boot.log");
    log_rotate_file(root + L"\\player\\backend\\data\\play_debug.log");
    log_rotate_file(root + L"\\player\\backend\\data\\duck_helper.log");
}

bool log_line(const wchar_t* level, const wchar_t* message) {
    if (!level || level[0] == L'\0') {
        return false;
    }
    std::wstring root;
    std::wstring root_error;
    if (!data_root(root, root_error)) {
        return false;
    }
    const std::wstring line = stamp() + L" " + sanitize(level) + L" pid=" + std::to_wstring(GetCurrentProcessId()) + L" " + sanitize(message) + L"\r\n";
    std::string bytes;
    if (!utf8_from_wide(line, bytes) || bytes.empty()) {
        return false;
    }

    HANDLE mutex = CreateMutexW(nullptr, FALSE, L"Local\\DoomNetLog");
    if (!mutex) {
        return false;
    }
    const DWORD waited = WaitForSingleObject(mutex, kLogWaitMs);
    // A host that was closed while writing leaves the mutex abandoned. The wait still owns it.
    if (waited != WAIT_OBJECT_0 && waited != WAIT_ABANDONED) {
        CloseHandle(mutex);
        return false;
    }

    bool wrote = false;
    if (ensure_directory(root)) {
        const std::wstring logs = root + L"\\logs";
        if (ensure_directory(logs)) {
            const std::wstring file = logs + L"\\doomnet.log";
            log_rotate_if_larger(file, kMaxLogBytes);
            HANDLE handle = CreateFileW(file.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (handle != INVALID_HANDLE_VALUE) {
                DWORD written = 0;
                wrote = WriteFile(handle, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) && written == bytes.size();
                CloseHandle(handle);
            }
        }
    }
    ReleaseMutex(mutex);
    CloseHandle(mutex);
    return wrote;
}

bool log_event(const wchar_t* level, const wchar_t* component, const wchar_t* detail) {
    if (!component || component[0] == L'\0') {
        return log_line(level, detail);
    }
    const std::wstring message = std::wstring(component) + L": " + (detail ? detail : L"");
    return log_line(level, message.c_str());
}

std::wstring windows_error_text(unsigned long code) {
    wchar_t* buffer = nullptr;
    const DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS;
    const DWORD length = FormatMessageW(flags, nullptr, code, 0, reinterpret_cast<wchar_t*>(&buffer), 0, nullptr);
    std::wstring words;
    if (length != 0 && buffer) {
        words.assign(buffer, length);
        while (!words.empty() && (words.back() == L'\r' || words.back() == L'\n' || words.back() == L' ' || words.back() == L'.')) {
            words.pop_back();
        }
    }
    if (buffer) {
        LocalFree(buffer);
    }
    wchar_t number[32] = {};
    swprintf_s(number, L"Windows error %lu", code);
    if (words.empty()) {
        return number;
    }
    return std::wstring(number) + L" (" + words + L")";
}

void log_anchor() {}

}  // namespace doomnet
