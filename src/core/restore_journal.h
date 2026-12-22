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
};

class RestoreJournal {
public:
    RestoreJournal() = default;
    ~RestoreJournal() { Close(); }
    RestoreJournal(RestoreJournal&& other) noexcept;
    RestoreJournal& operator=(RestoreJournal&&) = delete;

    std::wstring appId;
    unsigned long long time = 0;   // a FILETIME: files changed later are not from the backup
    std::vector<JournalStep> steps;
    bool begun = false;     // the app's data was about to be touched
    bool done = false;      // everything was restored
    bool settled = false;   // it could not be put back without a doubt: only its places are told

    // Writes it whole, in the place of an older one, and leaves it open.
    bool Create(const std::filesystem::path& file);
    static std::optional<RestoreJournal> Open(const std::filesystem::path& file);

    // Each is on the disk when it returns. False if it could not be written.
    bool Begin();
    bool HadNone(size_t step);
    bool Exported(size_t step);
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
