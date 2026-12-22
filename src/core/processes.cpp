#include "core/processes.h"

#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <optional>
#include <vector>

#include "core/text.h"

namespace vitool {
namespace {

std::vector<DWORD> ProcessesIn(const std::filesystem::path& folder) {
    std::vector<DWORD> result;
    if (folder.empty()) return result;
    auto prefix = ToLower(folder.wstring());
    if (prefix.back() != L'\\') prefix += L'\\';

    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return result;
    PROCESSENTRY32W entry{sizeof(entry)};
    for (BOOL more = Process32FirstW(snapshot, &entry); more; more = Process32NextW(snapshot, &entry)) {
        if (entry.th32ProcessID == GetCurrentProcessId()) continue;
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID);
        if (!process) continue;
        wchar_t path[MAX_PATH * 4];
        DWORD size = ARRAYSIZE(path);
        if (QueryFullProcessImageNameW(process, 0, path, &size) && StartsWith(ToLower(std::wstring(path, size)), prefix)) {
            result.push_back(entry.th32ProcessID);
        }
        CloseHandle(process);
    }
    CloseHandle(snapshot);
    return result;
}

struct ProcessWindow {
    HWND window;
    DWORD process;
    DWORD thread;
};

// Tray apps keep hidden top-level windows; message-only ones are reached
// through FindWindowEx(HWND_MESSAGE).
std::vector<ProcessWindow> WindowsOf(const std::vector<DWORD>& ids) {
    struct Search {
        const std::vector<DWORD>& ids;
        std::vector<ProcessWindow> found;
        void Add(HWND window) {
            DWORD process = 0;
            const DWORD thread = GetWindowThreadProcessId(window, &process);
            if (std::find(ids.begin(), ids.end(), process) != ids.end()) found.push_back({window, process, thread});
        }
    } search{ids, {}};
    EnumWindows([](HWND window, LPARAM data) -> BOOL {
        reinterpret_cast<Search*>(data)->Add(window);
        return TRUE;
    }, reinterpret_cast<LPARAM>(&search));
    for (HWND window = nullptr; (window = FindWindowExW(HWND_MESSAGE, window, nullptr, nullptr)) != nullptr;) search.Add(window);
    return std::move(search.found);
}

// One without windows is not known to be hung: it can be finishing something.
bool IsHung(DWORD id, unsigned long timeout) {
    const auto windows = WindowsOf({id});
    if (windows.empty()) return false;
    for (const auto& window : windows) {
        if (IsWindowVisible(window.window)) return false;
    }
    std::vector<DWORD> threads;
    for (const auto& window : windows) {
        // Every window of a thread answers or none does.
        if (std::find(threads.begin(), threads.end(), window.thread) != threads.end()) continue;
        threads.push_back(window.thread);
        // Any other error (it runs as administrator, or the window is gone)
        // does not say that it is hung.
        if (SendMessageTimeoutW(window.window, WM_NULL, 0, 0, SMTO_NORMAL, timeout, nullptr) || GetLastError() != ERROR_TIMEOUT) return false;
    }
    return true;
}

// What a process has used so far, of the processor and of the disk.
struct Usage {
    unsigned long long processor = 0;
    unsigned long long operations = 0;
    bool operator==(const Usage&) const = default;
};

std::optional<Usage> UsageOf(HANDLE process) {
    FILETIME created{}, ended{}, kernel{}, user{};
    IO_COUNTERS io{};
    if (!GetProcessTimes(process, &created, &ended, &kernel, &user) || !GetProcessIoCounters(process, &io)) return std::nullopt;
    const auto number = [](const FILETIME& time) { return ULARGE_INTEGER{{time.dwLowDateTime, time.dwHighDateTime}}.QuadPart; };
    return Usage{number(kernel) + number(user), io.ReadOperationCount + io.WriteOperationCount + io.OtherOperationCount};
}

// Whether a process that doesn't answer has stopped for good. One that uses
// the processor or the disk can be saving; if that can't be told, it is.
bool StaysIdle(DWORD id, const CloseTimeouts& timeouts) {
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, id);
    if (!process) return false;
    bool idle = false;
    auto last = UsageOf(process);
    const ULONGLONG start = GetTickCount64();
    for (ULONGLONG since = start; last && !idle && GetTickCount64() - start < timeouts.busy + timeouts.idle;) {
        if (WaitForSingleObject(process, 200) == WAIT_OBJECT_0) break;
        const auto now = UsageOf(process);
        if (now != last) since = GetTickCount64();
        last = now;
        idle = last && GetTickCount64() - since >= timeouts.idle;
    }
    CloseHandle(process);
    return idle;
}

// Windows can be gone before their process: it gets a moment to end.
void WaitForExit(DWORD id, unsigned long timeout) {
    if (HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, id)) {
        WaitForSingleObject(process, timeout);
        CloseHandle(process);
    }
}

}  // namespace

bool IsRunningFrom(const std::filesystem::path& folder) {
    return !ProcessesIn(folder).empty();
}

CloseResult CloseProgramsIn(const std::filesystem::path& folder, const CloseTimeouts& timeouts) {
    const auto ids = ProcessesIn(folder);
    if (ids.empty()) return CloseResult::Closed;
    for (const auto& window : WindowsOf(ids)) PostMessageW(window.window, WM_CLOSE, 0, 0);
    for (const ULONGLONG start = GetTickCount64(); GetTickCount64() - start < timeouts.close && IsRunningFrom(folder);) Sleep(100);

    // All of them are looked at before any is ended.
    const auto left = ProcessesIn(folder);
    std::vector<DWORD> hung;
    for (const DWORD id : left) {
        const bool silent = IsHung(id, timeouts.hung);
        if (silent && StaysIdle(id, timeouts)) {
            hung.push_back(id);
            continue;
        }
        if (WindowsOf({id}).empty()) WaitForExit(id, timeouts.exit);
        const auto running = ProcessesIn(folder);
        if (std::find(running.begin(), running.end(), id) != running.end()) return silent && IsHung(id, timeouts.exit) ? CloseResult::Busy : CloseResult::StillOpen;
    }
    if (hung.empty()) return IsRunningFrom(folder) ? CloseResult::StillOpen : CloseResult::Closed;
    // It took a while: one may have come back to life.
    for (const DWORD id : hung) {
        if (!IsHung(id, timeouts.exit)) return IsRunningFrom(folder) ? CloseResult::StillOpen : CloseResult::Closed;
    }
    for (const DWORD id : hung) {
        if (HANDLE process = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, id)) {
            TerminateProcess(process, 0);
            WaitForSingleObject(process, 3000);
            CloseHandle(process);
        }
    }
    return IsRunningFrom(folder) ? CloseResult::Failed : CloseResult::Closed;
}

}  // namespace vitool
