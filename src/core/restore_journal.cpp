#include "core/restore_journal.h"

#include <fstream>
#include <iterator>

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
    return std::strtoull(text.c_str(), nullptr, 10);
}

}  // namespace

RestoreJournal::RestoreJournal(RestoreJournal&& other) noexcept
    : appId(std::move(other.appId)), time(other.time), steps(std::move(other.steps)), begun(other.begun), done(other.done), settled(other.settled),
      file_(std::move(other.file_)), handle_(other.handle_) {
    other.handle_ = INVALID_HANDLE_VALUE;
}

void RestoreJournal::Close() {
    if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
    handle_ = INVALID_HANDLE_VALUE;
}

bool RestoreJournal::Create(const std::filesystem::path& file) {
    std::error_code ignored;
    std::filesystem::create_directories(file.parent_path(), ignored);
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    time = ULARGE_INTEGER{{now.dwLowDateTime, now.dwHighDateTime}}.QuadPart;

    // Paths can't have tabs or line breaks.
    std::string text(kHeader);
    text += "\napp\t" + WideToUtf8(appId) + "\ntime\t" + std::to_string(time) + "\n";
    for (const auto& step : steps) {
        text += step.key.empty() ? "folder\t" + WideToUtf8(step.target.wstring()) + "\t" + WideToUtf8(step.fresh.wstring()) : "key\t" + WideToUtf8(step.key);
        text += "\t" + WideToUtf8(step.previous.wstring()) + "\n";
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

std::optional<RestoreJournal> RestoreJournal::Open(const std::filesystem::path& file) {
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
        else if (type == "app") journal.appId = Utf8ToWide(fields[1]);
        else if (type == "time") journal.time = Number(fields[1]);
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
            else return std::nullopt;
        }
    }
    if (first) return std::nullopt;
    journal.handle_ = CreateFileW(file.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    LARGE_INTEGER end{};
    end.QuadPart = static_cast<LONGLONG>(whole);
    if (journal.handle_ == INVALID_HANDLE_VALUE || !SetFilePointerEx(journal.handle_, end, nullptr, FILE_BEGIN) || !SetEndOfFile(journal.handle_)) {
        return std::nullopt;
    }
    return journal;
}

bool RestoreJournal::Append(std::string_view line) {
    return handle_ != INVALID_HANDLE_VALUE && WriteAll(handle_, std::string(line) + "\n");
}

bool RestoreJournal::Begin() { return Append("begin") && (begun = true); }
bool RestoreJournal::HadNone(size_t step) { return Append("none\t" + std::to_string(step)) && (steps[step].hadNone = true); }
bool RestoreJournal::Exported(size_t step) { return Append("exported\t" + std::to_string(step)) && (steps[step].exported = true); }
bool RestoreJournal::Undone(size_t step) { return Append("undone\t" + std::to_string(step)) && (steps[step].undone = true); }
bool RestoreJournal::Done() { return Append("done") && (done = true); }
bool RestoreJournal::Settled() { return Append("settled") && (settled = true); }

void RestoreJournal::Delete() {
    Close();
    DeleteFileW(file_.c_str());
}

}  // namespace vitool
