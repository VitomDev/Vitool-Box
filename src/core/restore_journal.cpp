#include "core/restore_journal.h"

#include <algorithm>
#include <fstream>
#include <iterator>

#include "core/packages.h"
#include "core/text.h"

namespace vitool {
namespace {

constexpr std::string_view kHeader = "vitool-restore 1";

bool WriteAll(HANDLE file, std::string_view text) {
    DWORD written = 0;
    return WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) && written == text.size() && FlushFileBuffers(file);
}

std::vector<std::string> Split(std::string_view line) {
    std::vector<std::string> fields;
    while (true) {
        const auto tab = line.find('\t');
        fields.emplace_back(line.substr(0, tab));
        if (tab == std::string_view::npos) return fields;
        line.remove_prefix(tab + 1);
    }
}

unsigned long long Number(const std::string& text) {
    const bool digits = !text.empty() && std::all_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '9'; });
    return digits ? std::strtoull(text.c_str(), nullptr, 10) : ~0ull;
}

// Takes digits from the start of a text, as a pattern such as "0000-00" says.
bool TakeDate(std::wstring_view& text, std::wstring_view pattern) {
    if (text.size() < pattern.size()) return false;
    for (size_t i = 0; i < pattern.size(); ++i) {
        if (pattern[i] == L'0' ? (text[i] < L'0' || text[i] > L'9') : text[i] != pattern[i]) return false;
    }
    text.remove_prefix(pattern.size());
    return true;
}

// Whether a path is the original one plus a label, and nothing else: a date
// when dated, " 2" if the name was taken, and an ending.
bool IsNextTo(const std::filesystem::path& path, const std::filesystem::path& original, std::wstring_view label, bool dated, std::wstring_view ending) {
    const auto text = path.wstring();
    const auto start = original.wstring() + std::wstring(label);
    if (original.empty() || !StartsWith(text, start) || text.size() < start.size() + ending.size()) return false;
    auto rest = std::wstring_view(text).substr(start.size());
    if (dated && !TakeDate(rest, L"0000-00-00 00.00.00")) return false;
    if (rest.size() < ending.size() || rest.substr(rest.size() - ending.size()) != ending) return false;
    rest.remove_suffix(ending.size());
    if (rest.empty()) return true;
    return rest.front() == L' ' && rest.size() > 1 && rest.size() <= 5 &&
           std::all_of(rest.begin() + 1, rest.end(), [](wchar_t c) { return c >= L'0' && c <= L'9'; });
}

bool IsOurs(const JournalStep& step, const std::filesystem::path& roaming, const std::filesystem::path& local) {
    std::filesystem::path original;
    if (step.key.empty()) {
        const auto name = step.target.filename().wstring();
        if (!IsSafeFileName(name)) return false;
        const auto isIn = [&](const std::filesystem::path& root) { return !root.empty() && step.target.wstring() == (root / name).wstring(); };
        if (!isIn(roaming) && !isIn(local)) return false;
        original = step.target;
        if (!IsNextTo(step.fresh, original, kFreshName, false, L"")) return false;
    } else {
        if (!step.target.empty() || !IsSafeFileName(step.key) || local.empty()) return false;
        original = local / step.key;
    }
    const wchar_t* ending = step.key.empty() ? L")" : L").reg";
    return IsNextTo(step.previous, original, kPreviousName, true, ending) &&
           std::all_of(step.aside.begin(), step.aside.end(), [&](const auto& path) { return IsNextTo(path, original, kAsideName, true, ending); });
}

bool AreOurs(const std::vector<JournalStep>& steps, const std::filesystem::path& roaming, const std::filesystem::path& local) {
    for (size_t i = 0; i < steps.size(); ++i) {
        if (!IsOurs(steps[i], roaming, local)) return false;
        for (size_t other = 0; other < i; ++other) {
            if (ToLower(steps[i].target.wstring()) == ToLower(steps[other].target.wstring()) && ToLower(steps[i].key) == ToLower(steps[other].key)) return false;
        }
    }
    return true;
}

}  // namespace

RestoreJournal::RestoreJournal(RestoreJournal&& other) noexcept
    : app(std::move(other.app)), appId(std::move(other.appId)), time(other.time), steps(std::move(other.steps)), begun(other.begun), done(other.done), settled(other.settled),
      file_(std::move(other.file_)), handle_(other.handle_) {
    other.handle_ = INVALID_HANDLE_VALUE;
}

void RestoreJournal::Close() {
    if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
    handle_ = INVALID_HANDLE_VALUE;
}

bool RestoreJournal::Create(const std::filesystem::path& file, const std::filesystem::path& roaming, const std::filesystem::path& local) {
    std::error_code ignored;
    std::filesystem::create_directories(file.parent_path(), ignored);
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    time = ULARGE_INTEGER{{now.dwLowDateTime, now.dwHighDateTime}}.QuadPart;

    // Paths can't have tabs or line breaks.
    std::string text(kHeader);
    text += "\napp\t" + WideToUtf8(appId) + "\t" + WideToUtf8(app) + "\ntime\t" + std::to_string(time) + "\n";
    for (const auto& step : steps) {
        text += step.key.empty() ? "folder\t" + WideToUtf8(step.target.wstring()) + "\t" + WideToUtf8(step.fresh.wstring()) : "key\t" + WideToUtf8(step.key);
        text += "\t" + WideToUtf8(step.previous.wstring()) + "\n";
    }

    // One that couldn't be used may still say something to somebody.
    if (std::filesystem::exists(file, ignored) && !Open(file, roaming, local)) {
        auto unreadable = file;
        MoveFileExW(file.c_str(), (unreadable += L".unreadable").c_str(), MOVEFILE_REPLACE_EXISTING);
    }
    auto unfinished = file;
    unfinished += L".new";
    HANDLE handle = CreateFileW(unfinished.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    const bool written = WriteAll(handle, text);
    CloseHandle(handle);
    if (!written || !MoveFileExW(unfinished.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(unfinished.c_str());
        return false;
    }
    file_ = file;
    handle_ = CreateFileW(file.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle_ != INVALID_HANDLE_VALUE) return true;
    DeleteFileW(file.c_str());
    return false;
}

std::optional<RestoreJournal> RestoreJournal::Open(const std::filesystem::path& file, const std::filesystem::path& roaming,
                                                   const std::filesystem::path& local) {
    std::ifstream input(file, std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    input.close();
    RestoreJournal journal;
    journal.file_ = file;
    bool first = true;
    size_t whole = 0;   // a last line without its end was being written: what it says was not done
    for (size_t start = 0, end; (end = text.find('\n', start)) != std::string::npos; start = whole = end + 1) {
        const auto line = std::string_view(text).substr(start, end - start);
        if (first) {
            if (line != kHeader) return std::nullopt;
            first = false;
            continue;
        }
        const auto fields = Split(line);
        const auto& type = fields[0];
        if (type == "begin") journal.begun = true;
        else if (type == "done") journal.done = true;
        else if (type == "settled") journal.settled = true;
        else if (fields.size() < 2) return std::nullopt;
        else if (type == "app" && fields.size() == 3) {
            journal.appId = Utf8ToWide(fields[1]);
            journal.app = Utf8ToWide(fields[2]);
        } else if (type == "time") journal.time = Number(fields[1]);
        else if (type == "folder" && fields.size() == 4) {
            journal.steps.push_back({Utf8ToWide(fields[1]), Utf8ToWide(fields[2]), Utf8ToWide(fields[3]), {}});
        } else if (type == "key" && fields.size() == 3) {
            journal.steps.push_back({{}, {}, Utf8ToWide(fields[2]), Utf8ToWide(fields[1])});
        } else {
            const auto step = Number(fields[1]);
            if (step >= journal.steps.size()) return std::nullopt;
            if (type == "none") journal.steps[step].hadNone = true;
            else if (type == "exported") journal.steps[step].exported = true;
            else if (type == "undone") journal.steps[step].undone = true;
            else if (type == "aside" && fields.size() == 3) journal.steps[step].aside.push_back(Utf8ToWide(fields[2]));
            else return std::nullopt;
        }
    }
    if (first || !IsValidAppId(journal.appId) || !IsSafeFileName(journal.app) || journal.app != file.stem().wstring() ||
        !AreOurs(journal.steps, roaming, local)) {
        return std::nullopt;
    }
    journal.handle_ = CreateFileW(file.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    LARGE_INTEGER end{};
    end.QuadPart = static_cast<LONGLONG>(whole);
    if (journal.handle_ == INVALID_HANDLE_VALUE || !SetFilePointerEx(journal.handle_, end, nullptr, FILE_BEGIN) || !SetEndOfFile(journal.handle_)) {
        return std::nullopt;
    }
    return journal;
}

bool RestoreJournal::IsInUse(const std::filesystem::path& file) {
    HANDLE handle = CreateFileW(file.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
    return handle == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION;
}

std::filesystem::path RestoreJournal::KeyFile(const std::filesystem::path& file, size_t step) {
    return file.parent_path() / (file.stem().wstring() + L"-" + std::to_wstring(step) + L".reg");
}

bool RestoreJournal::Append(std::string_view line) {
    return handle_ != INVALID_HANDLE_VALUE && WriteAll(handle_, std::string(line) + "\n");
}

bool RestoreJournal::Begin() { return Append("begin") && (begun = true); }
bool RestoreJournal::HadNone(size_t step) { return Append("none\t" + std::to_string(step)) && (steps[step].hadNone = true); }
bool RestoreJournal::Exported(size_t step) { return Append("exported\t" + std::to_string(step)) && (steps[step].exported = true); }
bool RestoreJournal::Aside(size_t step, const std::filesystem::path& path) {
    if (!Append("aside\t" + std::to_string(step) + "\t" + WideToUtf8(path.wstring()))) return false;
    steps[step].aside.push_back(path);
    return true;
}
bool RestoreJournal::Undone(size_t step) { return Append("undone\t" + std::to_string(step)) && (steps[step].undone = true); }
bool RestoreJournal::Done() { return Append("done") && (done = true); }
bool RestoreJournal::Settled() { return Append("settled") && (settled = true); }

void RestoreJournal::Delete() {
    Close();
    DeleteFileW(file_.c_str());
    for (size_t step = 0; step < steps.size(); ++step) {
        if (!steps[step].key.empty()) DeleteFileW(KeyFile(step).c_str());
    }
}

}  // namespace vitool
