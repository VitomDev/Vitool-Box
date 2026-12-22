// What a restore is about to do with an app, written to disk before it does
// it. If Vitool Box is ended halfway (a power cut, the Task Manager), the next
// run knows what was going on and can put the previous data back.
#pragma once

#include <windows.h>

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace vitool {

struct JournalStep {
    // A folder: what it replaces, the copy made to replace it, and where the
    // current one is moved to. For a registry key, only its name and the file
    // it is exported to.
    std::filesystem::path target;
    std::filesystem::path fresh;
    std::filesystem::path previous;
    std::wstring key;

    bool hadNone = false;    // there was nothing to replace when its turn came
    bool exported = false;   // the key is safe in previous, and is about to change
    bool undone = false;     // it is back as it was
    std::vector<std::filesystem::path> aside;   // where what was in its place was moved, to put it back
};

// The names of what a restore makes next to the original. A journal with any
// others is not one of ours.
inline constexpr wchar_t kFreshName[] = L".vitool-restoring";
inline constexpr wchar_t kPreviousName[] = L" (before restore ";
inline constexpr wchar_t kAsideName[] = L" (interrupted restore ";

class RestoreJournal {
public:
    RestoreJournal() = default;
    ~RestoreJournal() { Close(); }
    RestoreJournal(RestoreJournal&& other) noexcept;
    RestoreJournal& operator=(RestoreJournal&&) = delete;

    std::wstring app;
    std::wstring appId;
    unsigned long long time = 0;   // a FILETIME: files changed later are not from the backup
    std::vector<JournalStep> steps;
    bool begun = false;     // the app's data was about to be touched
    bool done = false;      // everything was restored
    bool settled = false;   // it could not be put back without a doubt: only its places are told

    // Writes it whole, in the place of an older one, and leaves it open.
    bool Create(const std::filesystem::path& file, const std::filesystem::path& roaming, const std::filesystem::path& local);
    // Nothing if it is damaged, or if any path in it is not directly inside one
    // of the two folders, with the names above and those of this same app: it
    // says what to move and delete, so it is not trusted blindly.
    static std::optional<RestoreJournal> Open(const std::filesystem::path& file, const std::filesystem::path& roaming, const std::filesystem::path& local);
    // Whether another process is using one.
    static bool IsInUse(const std::filesystem::path& file);

    // Next to the journal: what a restore writes in a registry key, to tell it
    // later from what an app wrote.
    static std::filesystem::path KeyFile(const std::filesystem::path& file, size_t step);
    std::filesystem::path KeyFile(size_t step) const { return KeyFile(file_, step); }

    // Each is on the disk when it returns. False if it could not be written.
    bool Begin();
    bool HadNone(size_t step);
    bool Exported(size_t step);
    bool Aside(size_t step, const std::filesystem::path& path);   // about to be moved there
    bool Undone(size_t step);
    bool Done();
    bool Settled();

    void Delete();

private:
    bool Append(std::string_view line);
    void Close();

    std::filesystem::path file_;
    HANDLE handle_ = INVALID_HANDLE_VALUE;
};

}  // namespace vitool
