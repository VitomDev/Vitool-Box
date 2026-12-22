#include "core/backup.h"

#include <windows.h>
#include <shlobj.h>

#include <algorithm>
#include <cwctype>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>

#include "core/packages.h"
#include "core/paths.h"
#include "core/processes.h"
#include "core/restore_journal.h"
#include "core/text.h"

namespace vitool {
namespace {

namespace fs = std::filesystem;

constexpr wchar_t kMarker[] = L"vitool-backup.txt";
// One AppId per line: the apps that were installed when the backup was made.
constexpr wchar_t kInstalledList[] = L"installed-apps.txt";
// The names tar.exe can't handle, which go into the archive as "~v1", "~v2"...
// One per line: "1\tname".
constexpr wchar_t kFileNames[] = L"file-names.txt";
constexpr wchar_t kRenamed[] = L"~v";
constexpr DWORD kToolTimeout = 10 * 60 * 1000;

enum class Place { Roaming, Local, Registry };

struct Entry {
    Place place;
    std::wstring name;
};

std::optional<Entry> ParseEntry(std::wstring_view entry) {
    const auto lower = ToLower(entry);
    const struct { std::wstring_view prefix; Place place; } kinds[] = {
        {L"%appdata%\\", Place::Roaming},
        {L"%localappdata%\\", Place::Local},
        {L"hkcu\\software\\", Place::Registry},
    };
    for (const auto& kind : kinds) {
        if (!StartsWith(lower, kind.prefix)) continue;
        const auto name = entry.substr(kind.prefix.size());
        if (!IsSafeFileName(name)) return std::nullopt;
        return Entry{kind.place, std::wstring(name)};
    }
    return std::nullopt;
}

fs::path KnownFolder(REFKNOWNFOLDERID id) {
    PWSTR path = nullptr;
    fs::path result;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &path))) result = path;
    CoTaskMemFree(path);
    return result;
}

const fs::path& RootOf(Place place, const BackupPlaces& places) {
    return place == Place::Roaming ? places.roaming : places.local;
}

const wchar_t* FolderInArchive(Place place) {
    return place == Place::Roaming ? L"APPDATA" : L"LOCALAPPDATA";
}

fs::path SystemTool(const wchar_t* exe) {
    wchar_t folder[MAX_PATH];
    const UINT length = GetSystemDirectoryW(folder, ARRAYSIZE(folder));
    return fs::path(std::wstring(folder, length)) / exe;
}

// Runs one of Windows' command-line tools without a console window.
bool RunTool(const wchar_t* exe, const std::wstring& arguments, const fs::path& folder = {}) {
    const auto program = SystemTool(exe);
    std::wstring command = L"\"" + program.wstring() + L"\" " + arguments;
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(program.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                        folder.empty() ? nullptr : folder.c_str(), &startup, &process)) {
        return false;
    }
    DWORD exitCode = 1;
    if (WaitForSingleObject(process.hProcess, kToolTimeout) == WAIT_OBJECT_0) {
        GetExitCodeProcess(process.hProcess, &exitCode);
    } else {
        // Given up on: it must not go on writing files that are about to be removed.
        TerminateProcess(process.hProcess, 1);
        WaitForSingleObject(process.hProcess, 5000);
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return exitCode == 0;
}

std::wstring Quoted(const fs::path& path) {
    return L"\"" + path.wstring() + L"\"";
}

// An empty folder of its own for each run: files a previous one could not
// delete must not end up in this one.
class Staging {
public:
    explicit Staging(const fs::path& root) {
        std::error_code error;
        fs::remove_all(root, error);
        fs::create_directories(root, error);
        for (int attempt = 0; attempt < 100 && !ready_; ++attempt) {
            path_ = root / (std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64() + attempt));
            ready_ = CreateDirectoryW(path_.c_str(), nullptr) != FALSE;
        }
    }
    ~Staging() {
        std::error_code ignored;
        if (ready_) fs::remove_all(path_, ignored);
    }
    Staging(const Staging&) = delete;
    Staging& operator=(const Staging&) = delete;

    bool Ready() const { return ready_; }
    const fs::path& Path() const { return path_; }

private:
    fs::path path_;
    bool ready_ = false;
};

bool CopyFolder(const fs::path& from, const fs::path& to) {
    std::error_code error;
    fs::create_directories(to, error);
    if (error) return false;
    fs::copy(from, to, fs::copy_options::recursive | fs::copy_options::overwrite_existing, error);
    return !error;
}

// Renames within a folder, so it either happens or it doesn't: nothing is
// copied. A virus scanner can hold a file for a moment, so it insists a little.
bool Move(const fs::path& from, const fs::path& to) {
    for (int attempt = 0; attempt < 15; ++attempt) {
        if (MoveFileExW(from.c_str(), to.c_str(), 0)) return true;
        const DWORD error = GetLastError();
        if (error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION && error != ERROR_LOCK_VIOLATION) return false;
        Sleep(200);
    }
    return false;
}

// Presence of a file or folder; Unknown when Windows won't say.
RegistryStore::Presence FindPath(const fs::path& path) {
    std::error_code error;
    const auto type = fs::symlink_status(path, error).type();
    if (type == fs::file_type::not_found) return RegistryStore::Presence::Missing;
    return type == fs::file_type::none ? RegistryStore::Presence::Unknown : RegistryStore::Presence::Present;
}

// Empty when it can't be told how reg.exe would read it: its files are UTF-16.
std::wstring ReadRegFile(const fs::path& file) {
    std::ifstream input(file, std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    if (bytes.size() >= 2 && bytes[0] == '\xFF' && bytes[1] == '\xFE') {
        if (bytes.size() % 2 != 0) return {};
        std::wstring text((bytes.size() - 2) / sizeof(wchar_t), L'\0');
        memcpy(text.data(), bytes.data() + 2, bytes.size() - 2);
        return text;
    }
    if (std::any_of(bytes.begin(), bytes.end(), [](char c) { return static_cast<unsigned char>(c) >= 0x80; })) return {};
    return Utf8ToWide(bytes);
}

std::wstring FullKey(const std::wstring& name) {
    return L"HKEY_CURRENT_USER\\Software\\" + name;
}

class WindowsRegistry : public RegistryStore {
public:
    Presence Find(const std::wstring& name) override {
        HKEY key = nullptr;
        const LSTATUS status = RegOpenKeyExW(HKEY_CURRENT_USER, (L"Software\\" + name).c_str(), 0, KEY_READ, &key);
        if (status == ERROR_SUCCESS) {
            RegCloseKey(key);
            return Presence::Present;
        }
        return status == ERROR_FILE_NOT_FOUND ? Presence::Missing : Presence::Unknown;
    }
    bool Export(const std::wstring& name, const fs::path& file) override {
        return RunTool(L"reg.exe", L"export " + Quoted(L"HKCU\\Software\\" + name) + L" " + Quoted(file) + L" /y") &&
               RegFileOnlyTouches(ReadRegFile(file), FullKey(name));
    }
    bool Import(const fs::path& file) override { return RunTool(L"reg.exe", L"import " + Quoted(file)); }
    bool Remove(const std::wstring& name) override {
        const LSTATUS status = RegDeleteTreeW(HKEY_CURRENT_USER, (L"Software\\" + name).c_str());
        return status == ERROR_SUCCESS || status == ERROR_FILE_NOT_FOUND;
    }
};

// tar.exe only knows the characters of the language of Windows: with any other
// in a name it crashes, or skips the file. So those names (all that are not
// plain ASCII, as the archive can be read on another PC) are written apart.
bool HasPlainName(const std::wstring& name) {
    return std::all_of(name.begin(), name.end(), [](wchar_t c) { return c >= 0x20 && c < 0x7F; }) && !StartsWith(name, kRenamed);
}

bool IsFileName(const std::wstring& name) {
    if (name.empty() || name.size() > 255 || name == L"." || name == L"..") return false;
    return std::none_of(name.begin(), name.end(), [](wchar_t c) { return c < 0x20 || std::wstring_view(L"<>:\"/\\|?*").find(c) != std::wstring_view::npos; });
}

// Everything inside a folder, what is in a subfolder before the subfolder.
bool ListInside(const fs::path& folder, std::vector<fs::path>& paths) {
    std::error_code error;
    for (fs::directory_iterator it(folder, error), end; !error && it != end; it.increment(error)) {
        if (it->symlink_status(error).type() == fs::file_type::directory && !ListInside(it->path(), paths)) return false;
        if (error) return false;
        paths.push_back(it->path());
    }
    return !error;
}

// Gives plain names to what is in a folder, adding the original ones to names.
bool UsePlainNames(const fs::path& folder, std::vector<std::wstring>& names) {
    std::vector<fs::path> paths;
    if (!ListInside(folder, paths)) return false;
    for (const auto& path : paths) {
        const auto name = path.filename().wstring();
        if (HasPlainName(name)) continue;
        // Half a surrogate pair is valid in a name, but can't be written down.
        if (!IsFileName(name) || Utf8ToWide(WideToUtf8(name)) != name) return false;
        names.push_back(name);
        if (!Move(path, path.parent_path() / (kRenamed + std::to_wstring(names.size())))) return false;
    }
    return true;
}

// The other way round, in an archive that was extracted.
bool UseOriginalNames(const fs::path& archive) {
    std::error_code ignored;
    const auto file = archive / kFileNames;
    if (!fs::exists(file, ignored)) return true;
    std::map<std::wstring, std::wstring> names;
    {
        std::ifstream list(file, std::ios::binary);
        std::string line;
        while (std::getline(list, line)) {
            const auto tab = line.find('\t');
            if (tab == std::string::npos) return false;
            const auto name = Utf8ToWide(std::string_view(line).substr(tab + 1));
            if (!IsFileName(name)) return false;
            names[kRenamed + Utf8ToWide(std::string_view(line).substr(0, tab))] = name;
        }
    }
    std::vector<fs::path> paths;
    if (!ListInside(archive, paths)) return false;
    for (const auto& path : paths) {
        const auto name = names.find(path.filename().wstring());
        if (name != names.end() && !Move(path, path.parent_path() / name->second)) return false;
    }
    return true;
}

// The archive's files, when it is one of ours. tar.exe works inside the
// staging folder, with short names: the user's own can be one it can't handle.
bool OpenArchive(const fs::path& zip, const Staging& staging, fs::path& archive) {
    std::error_code error;
    archive = staging.Path() / L"archive";
    if (!staging.Ready() || !fs::create_directory(archive, error)) return false;
    const auto copy = staging.Path() / L"backup.zip";
    if (!fs::copy_file(zip, copy, error)) return false;
    const bool opened = RunTool(L"tar.exe", L"-x -f backup.zip -C archive", staging.Path());
    fs::remove(copy, error);
    return opened && fs::is_regular_file(archive / kMarker, error) && UseOriginalNames(archive);
}

std::vector<std::wstring> ReadInstalledList(const fs::path& file) {
    std::vector<std::wstring> installed;
    std::ifstream list(file, std::ios::binary);
    std::string line;
    while (std::getline(list, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        const auto appId = Utf8ToWide(line);
        if (IsValidAppId(appId)) installed.push_back(appId);
    }
    return installed;
}

// Copies everything one app lists into a folder. found: it had something to copy.
bool CollectApp(const BackupApp& app, const fs::path& folder, const BackupPlaces& places, bool& found) {
    for (const auto& text : app.entries) {
        const auto entry = ParseEntry(text);
        if (!entry) continue;
        if (entry->place == Place::Registry) {
            const auto presence = places.registry->Find(entry->name);
            if (presence == RegistryStore::Presence::Missing) continue;
            found = true;
            std::error_code error;
            fs::create_directories(folder / L"registry", error);
            if (error || presence != RegistryStore::Presence::Present ||
                !places.registry->Export(entry->name, folder / L"registry" / (entry->name + L".reg"))) {
                return false;
            }
        } else {
            const auto& root = RootOf(entry->place, places);
            if (root.empty()) return false;
            const auto source = root / entry->name;
            std::error_code error;
            const auto type = fs::status(source, error).type();
            if (type == fs::file_type::not_found) continue;
            found = true;
            if (type != fs::file_type::directory) return false;
            if (!CopyFolder(source, folder / FolderInArchive(entry->place) / entry->name)) return false;
        }
    }
    return true;
}

// One thing an app gets back from the archive.
struct RestoreStep {
    Entry entry;
    fs::path source;            // in the archive
    fs::path target;            // the folder it replaces (empty for a registry key)
};

// What the archive has of an app. False if a part of it is not acceptable.
bool FindSteps(const BackupApp& app, const fs::path& archive, const BackupPlaces& places, std::vector<RestoreStep>& steps) {
    std::error_code ignored;
    for (const auto& text : app.entries) {
        const auto entry = ParseEntry(text);
        if (!entry) continue;
        RestoreStep step{*entry};
        if (entry->place == Place::Registry) {
            step.source = archive / app.name / L"registry" / (entry->name + L".reg");
            if (!fs::is_regular_file(step.source, ignored)) continue;
            if (!RegFileOnlyTouches(ReadRegFile(step.source), FullKey(entry->name))) return false;
        } else {
            step.source = archive / app.name / FolderInArchive(entry->place) / entry->name;
            if (!fs::is_directory(step.source, ignored)) continue;
            const auto& root = RootOf(entry->place, places);
            if (root.empty()) return false;
            step.target = root / entry->name;
        }
        steps.push_back(std::move(step));
    }
    return true;
}

constexpr wchar_t kFresh[] = L".vitool-restoring";
constexpr wchar_t kBeforeRestore[] = L" (before restore ";

fs::path FreeName(const fs::path& name, const std::wstring& ending) {
    for (int number = 1;; ++number) {
        fs::path candidate = name;
        candidate += (number > 1 ? L" " + std::to_wstring(number) : std::wstring()) + ending;
        if (number == 1000 || FindPath(candidate) == RegistryStore::Presence::Missing) return candidate;
    }
}

// "Name (before restore 2026-12-22 18.30.45)", next to the original.
fs::path DatedName(const fs::path& original, const wchar_t* label, const std::wstring& extension) {
    SYSTEMTIME now{};
    GetLocalTime(&now);
    wchar_t stamp[64];
    swprintf_s(stamp, L"%04u-%02u-%02u %02u.%02u.%02u", now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
    fs::path name = original;
    name += label + std::wstring(stamp);
    return FreeName(name, L")" + extension);
}

fs::path InterruptedName(const fs::path& original, const std::wstring& extension) {
    return DatedName(original, L" (interrupted restore ", extension);
}

void Step(const BackupPlaces& places) {
    if (places.onStep) places.onStep();
}

bool SameFile(const fs::path& a, const fs::path& b) {
    std::ifstream first(a, std::ios::binary), second(b, std::ios::binary);
    if (!first || !second) return false;
    using Bytes = std::istreambuf_iterator<char>;
    return std::equal(Bytes(first), Bytes(), Bytes(second), Bytes());
}

// Whether a folder has files written after a moment. A copy keeps the dates of
// the files, so in one that was just restored those are the app's. What can't
// be read counts as written.
bool ChangedSince(const fs::path& folder, unsigned long long time) {
    std::error_code error;
    for (fs::recursive_directory_iterator it(folder, error), end; !error && it != end; it.increment(error)) {
        if (it->is_directory(error)) continue;
        WIN32_FILE_ATTRIBUTE_DATA data{};
        if (!GetFileAttributesExW(it->path().c_str(), GetFileExInfoStandard, &data)) return true;
        if (ULARGE_INTEGER{{data.ftLastWriteTime.dwLowDateTime, data.ftLastWriteTime.dwHighDateTime}}.QuadPart > time) return true;
    }
    return static_cast<bool>(error);
}

using Presence = RegistryStore::Presence;

bool Apply(const RestoreStep& step, RestoreJournal& journal, size_t index, const BackupPlaces& places) {
    const auto& plan = journal.steps[index];
    const bool registry = !plan.key.empty();
    const auto presence = registry ? places.registry->Find(plan.key) : FindPath(plan.target);
    if (presence == Presence::Unknown) return false;
    if (presence == Presence::Missing) {
        if (!journal.HadNone(index)) return false;
        Step(places);
    } else if (registry) {
        if (!places.registry->Export(plan.key, plan.previous)) {
            std::error_code ignored;
            fs::remove(plan.previous, ignored);
            return false;
        }
        Step(places);
        if (!journal.Exported(index)) return false;
        Step(places);
    } else {
        // Fails, with nothing touched, while any file inside is open.
        if (!Move(plan.target, plan.previous)) return false;
        Step(places);
    }
    if (!registry) {
        if (!Move(plan.fresh, plan.target)) return false;
        Step(places);
        return true;
    }
    if (!places.registry->Remove(plan.key)) return false;
    Step(places);
    if (!places.registry->Import(step.source)) return false;
    Step(places);
    return true;
}

// Moves what a restore, or an app that opened meanwhile, left in the place of
// a folder. The copy of the backup goes back to its name, to be deleted.
bool ClearTarget(const JournalStep& step, unsigned long long time, std::vector<fs::path>& aside) {
    if (FindPath(step.target) == Presence::Missing) return true;
    if (FindPath(step.fresh) == Presence::Missing && !ChangedSince(step.target, time)) return Move(step.target, step.fresh);
    const auto name = InterruptedName(step.target, L"");
    if (!Move(step.target, name)) return false;
    aside.push_back(name);
    return true;
}

// Exports the key to a file of its own, unless it is as it was, and removes it.
bool ClearKey(const JournalStep& step, const BackupPlaces& places, std::vector<fs::path>& aside, bool& same) {
    const auto presence = places.registry->Find(step.key);
    if (presence == Presence::Missing) return true;
    if (presence == Presence::Unknown) return false;
    const auto file = InterruptedName(places.local / step.key, L".reg");
    std::error_code ignored;
    if (!places.registry->Export(step.key, file)) {
        fs::remove(file, ignored);
        return false;
    }
    same = step.exported && SameFile(file, step.previous);
    if (same) {
        fs::remove(file, ignored);
        return true;
    }
    aside.push_back(file);
    return places.registry->Remove(step.key);
}

// Puts one thing back as it was before the restore. Works from what is on the
// disk, so it can be done again after stopping anywhere.
bool PutBack(RestoreJournal& journal, size_t index, const BackupPlaces& places, std::vector<fs::path>& aside) {
    const auto& step = journal.steps[index];
    std::error_code ignored;
    if (step.undone) return true;
    if (!step.key.empty()) {
        if (!step.exported && !step.hadNone) {
            fs::remove(step.previous, ignored);   // the key was only being exported
            return true;
        }
        bool same = false;
        if (!ClearKey(step, places, aside, same)) return false;
        Step(places);
        if (step.exported && !same && !places.registry->Import(step.previous)) return false;
        Step(places);
    } else if (FindPath(step.previous) != Presence::Missing) {
        if (!ClearTarget(step, journal.time, aside)) return false;
        Step(places);
        if (!Move(step.previous, step.target)) return false;
        Step(places);
    } else if (step.hadNone && FindPath(step.fresh) == Presence::Missing) {
        if (!ClearTarget(step, journal.time, aside)) return false;
        Step(places);
    } else {
        return true;   // not touched
    }
    // If it can't be written, doing it again changes nothing.
    if (journal.Undone(index) && step.exported) fs::remove(step.previous, ignored);
    Step(places);
    return true;
}

// Every step is tried, the last one first. False if something is not back.
bool PutAllBack(RestoreJournal& journal, const BackupPlaces& places, std::vector<fs::path>& aside) {
    bool all = true;
    for (size_t index = journal.steps.size(); index-- > 0;) all = PutBack(journal, index, places, aside) && all;
    return all;
}

// The copies of the backup, which were never in use.
bool DeleteCopies(const RestoreJournal& journal) {
    bool deleted = true;
    std::error_code ignored;
    for (const auto& step : journal.steps) {
        if (step.fresh.empty()) continue;
        fs::remove_all(step.fresh, ignored);
        deleted = FindPath(step.fresh) == Presence::Missing && deleted;
    }
    return deleted;
}

// The data from before the restore that is not in its place.
std::vector<fs::path> PreviousData(const RestoreJournal& journal) {
    std::vector<fs::path> paths;
    for (const auto& step : journal.steps) {
        if (!step.undone && FindPath(step.previous) != Presence::Missing) paths.push_back(step.previous);
    }
    return paths;
}

fs::path JournalOf(const std::wstring& app, const BackupPlaces& places) {
    return places.journals / (app + L".txt");
}

std::wstring NotUndone(const RestoreJournal& journal) {
    // One path per "|", which no path can have.
    std::wstring error = L"restoreNotUndone";
    for (const auto& path : PreviousData(journal)) error += L"|" + path.wstring();
    return error;
}

void RestoreApp(const BackupApp& app, const fs::path& archive, const BackupPlaces& places, const std::function<std::wstring(const BackupApp&)>& before,
                const std::function<void(const BackupApp&)>& after, RestoreResult& result) {
    const auto fail = [&](std::wstring error) { result.failed.push_back({app.name, std::move(error)}); };

    std::vector<RestoreStep> steps;
    if (!FindSteps(app, archive, places, steps)) return fail(L"restoreInvalid");
    if (steps.empty()) return;

    // Its last restore is still halfway: another one would mix them up.
    if (const auto old = RestoreJournal::Open(JournalOf(app.name, places)); old && !old->settled && !old->done) return fail(NotUndone(*old));

    RestoreJournal journal;
    journal.appId = app.appId;
    for (const auto& step : steps) {
        if (step.entry.place == Place::Registry) {
            journal.steps.push_back({{}, {}, DatedName(places.local / step.entry.name, kBeforeRestore, L".reg"), step.entry.name});
        } else {
            auto fresh = step.target;
            journal.steps.push_back({step.target, FreeName(fresh += kFresh, L""), DatedName(step.target, kBeforeRestore, L""), {}});
        }
    }
    if (!journal.Create(JournalOf(app.name, places))) return fail(L"restoreFailed");
    Step(places);
    const auto giveUp = [&](std::wstring error) {
        // Kept if a copy can't be deleted yet, to do it another time.
        if (DeleteCopies(journal)) journal.Delete();
        fail(std::move(error));
    };

    // The slow part, and the one a full disk stops, comes before anything is
    // touched. What is left are renames and the registry.
    for (size_t index = 0; index < steps.size(); ++index) {
        if (steps[index].target.empty()) continue;
        if (!CopyFolder(steps[index].source, journal.steps[index].fresh)) return giveUp(L"restoreFailed");
        Step(places);
    }

    if (before) {
        if (auto error = before(app); !error.empty()) return giveUp(std::move(error));
    }
    bool restored = journal.Begin();
    Step(places);
    for (size_t index = 0; restored && index < steps.size(); ++index) restored = Apply(steps[index], journal, index, places);

    if (restored) {
        journal.Done();
        Step(places);
        // The previous data stays for the user to delete. An exported key is
        // only worth keeping as part of it.
        const auto previous = PreviousData(journal);
        const bool data = std::any_of(journal.steps.begin(), journal.steps.end(), [](const JournalStep& step) {
            return !step.target.empty() && FindPath(step.previous) != Presence::Missing;
        });
        for (const auto& path : previous) {
            std::error_code ignored;
            if (data) result.kept.push_back(path);
            else fs::remove(path, ignored);
        }
        result.restored.push_back(app.name);
        journal.Delete();
    } else if (PutAllBack(journal, places, result.aside)) {
        giveUp(L"restoreFailed");
    } else {
        // The journal stays: the next start tries again.
        DeleteCopies(journal);
        fail(NotUndone(journal));
    }
    if (after) after(app);
}

void RecoverRestore(const std::wstring& app, RestoreJournal& journal, const BackupPlaces& places, InterruptedRestores& result) {
    const auto tell = [&](std::vector<fs::path>& list) {
        const auto previous = PreviousData(journal);
        list.insert(list.end(), previous.begin(), previous.end());
        // Nothing left to say once the user has moved or deleted them.
        if (previous.empty()) journal.Delete();
    };
    if (journal.done) return tell(result.finished);
    if (journal.settled) return tell(result.pending);
    if (journal.begun) {
        if (places.isOpen && places.isOpen(journal.appId)) {
            const auto previous = PreviousData(journal);
            result.pending.insert(result.pending.end(), previous.begin(), previous.end());
            return;
        }
        // The app has been used since with the data of the backup: only the
        // user knows which of the two is worth more. A key that is missing
        // can go back anyway.
        const bool used = std::any_of(journal.steps.begin(), journal.steps.end(), [&](const JournalStep& step) {
            return !step.target.empty() && !step.undone && FindPath(step.target) != Presence::Missing &&
                   (step.hadNone || FindPath(step.previous) != Presence::Missing) && ChangedSince(step.target, journal.time);
        });
        if (used) {
            for (size_t index = 0; index < journal.steps.size(); ++index) {
                const auto& step = journal.steps[index];
                if (step.exported && !step.undone && places.registry->Find(step.key) == Presence::Missing) PutBack(journal, index, places, result.aside);
            }
            DeleteCopies(journal);
            journal.Settled();
            return tell(result.pending);
        }
        const bool touched = !PreviousData(journal).empty() ||
                             std::any_of(journal.steps.begin(), journal.steps.end(), [](const JournalStep& step) { return step.hadNone; });
        if (!PutAllBack(journal, places, result.aside)) {
            const auto previous = PreviousData(journal);
            result.pending.insert(result.pending.end(), previous.begin(), previous.end());
            DeleteCopies(journal);
            return;
        }
        if (touched) result.undone.push_back(app);
    }
    if (DeleteCopies(journal)) journal.Delete();
}

// The same without a journal (it was lost, or it is of another program): goes
// by the names.
void RecoverByName(const fs::path& root, const std::vector<fs::path>& known, InterruptedRestores& result) {
    std::vector<fs::path> folders;
    std::error_code error;
    for (fs::directory_iterator it(root, error), end; !error && it != end; it.increment(error)) {
        std::error_code ignored;
        if (it->is_directory(ignored)) folders.push_back(it->path());
    }
    const auto isKnown = [&](const fs::path& path) { return std::find(known.begin(), known.end(), path) != known.end(); };
    std::vector<std::wstring> originals;
    for (const auto& folder : folders) {
        const auto name = folder.filename().wstring();
        const auto at = name.rfind(kBeforeRestore);
        if (at == std::wstring::npos || at == 0 || name.back() != L')' || isKnown(folder)) continue;
        const auto original = name.substr(0, at);
        if (FindPath(root / original) == Presence::Missing && std::find(originals.begin(), originals.end(), original) == originals.end()) originals.push_back(original);
    }
    for (const auto& original : originals) {
        std::vector<fs::path> previous;
        for (const auto& folder : folders) {
            if (StartsWith(folder.filename().wstring(), original + kBeforeRestore)) previous.push_back(folder);
        }
        // Without the copy that was going to take its place, the user or an
        // uninstaller may have deleted the folder on purpose.
        const bool cutOff = FindPath(root / (original + kFresh)) != Presence::Missing;
        if (cutOff && previous.size() == 1 && Move(previous[0], root / original)) result.undone.push_back(original);
        else result.pending.insert(result.pending.end(), previous.begin(), previous.end());
    }
    for (const auto& folder : folders) {
        const auto name = folder.filename().wstring();
        if (name.find(kFresh) != std::wstring::npos && !isKnown(folder)) result.leftovers.push_back(folder);
    }
}

}  // namespace

BackupPlaces UserPlaces() {
    static WindowsRegistry registry;
    return {KnownFolder(FOLDERID_RoamingAppData), KnownFolder(FOLDERID_LocalAppData), DataDir() / L"backup-staging", DataDir() / L"restores", &registry,
            [](const std::wstring& appId) {
                const auto installed = FindInstalled(appId);
                return installed && IsRunningFrom(installed->location);
            },
            nullptr};
}

bool IsValidSettingsEntry(std::wstring_view entry) {
    return ParseEntry(entry).has_value();
}

std::vector<BackupApp> ParseBackupSpec(std::wstring_view spec) {
    std::vector<BackupApp> apps;
    while (!spec.empty()) {
        const auto lineEnd = spec.find(L'\n');
        auto line = spec.substr(0, lineEnd);
        spec = lineEnd == std::wstring_view::npos ? std::wstring_view() : spec.substr(lineEnd + 1);

        std::vector<std::wstring_view> fields;
        while (true) {
            const auto tab = line.find(L'\t');
            fields.push_back(line.substr(0, tab));
            if (tab == std::wstring_view::npos) break;
            line = line.substr(tab + 1);
        }
        if (fields.size() < 4 || !IsSafeFileName(fields[0]) || !IsValidAppId(fields[1])) continue;
        BackupApp app{std::wstring(fields[0]), std::wstring(fields[1]), IsSafeFileName(fields[2]) ? std::wstring(fields[2]) : L"", {}};
        for (size_t i = 3; i < fields.size(); ++i) {
            const auto same = [&](const std::wstring& entry) { return ToLower(entry) == ToLower(fields[i]); };
            if (IsValidSettingsEntry(fields[i]) && std::none_of(app.entries.begin(), app.entries.end(), same)) app.entries.emplace_back(fields[i]);
        }
        if (!app.entries.empty()) apps.push_back(std::move(app));
    }
    return apps;
}

namespace {

bool IsLineBreak(wchar_t c) {
    return c == L'\r' || c == L'\n' || c == 0x0B || c == 0x0C || c == 0x85 || c == 0x2028 || c == 0x2029;
}

bool IsHexText(wchar_t c) {
    return (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f') || (c >= L'A' && c <= L'F');
}

// Reads a .reg file as "reg export" writes it, and nothing else.
class RegFileReader {
public:
    RegFileReader(std::wstring_view text, std::wstring_view key) : text_(text), allowed_(ToLower(key)) {}

    bool Accept() {
        if (text_.find(L'\0') != std::wstring_view::npos || !NoStrayKeys()) return false;
        if (!Take(L"Windows Registry Editor Version 5.00") || !EndOfLine()) return false;
        bool key = false;
        while (at_ < text_.size()) {
            const wchar_t c = text_[at_];
            if (c == L'\r' || c == L'\n') {
                ++at_;
            } else if (c == L';') {
                RestOfLine();
            } else if (c == L'[') {
                if (!IsAllowedKey(RestOfLine())) return false;
                key = true;
            } else if (!key || !Value()) {
                return false;
            }
        }
        return true;
    }

private:
    // reg.exe is laxer than this reader about what ends a line and what can
    // come before a key. So whatever looks like the start of one, anywhere (in
    // a comment, in the second line of a text), has to be an allowed one too.
    bool NoStrayKeys() const {
        bool start = true;
        for (size_t at = 0; at < text_.size(); ++at) {
            const wchar_t c = text_[at];
            if (IsLineBreak(c)) {
                start = true;
            } else if (start && c == L'[') {
                size_t end = at;
                while (end < text_.size() && !IsLineBreak(text_[end])) ++end;
                if (!IsAllowedKey(text_.substr(at, end - at))) return false;
                start = false;
            } else if (start && c > 0x20 && c != 0x7F && c != 0xFEFF && !std::iswspace(c) && !std::iswcntrl(c)) {
                start = false;
            }
        }
        return true;
    }

    bool IsAllowedKey(std::wstring_view line) const {
        if (line.size() < 2 || line.front() != L'[' || line.back() != L']') return false;
        const auto target = ToLower(line.substr(1, line.size() - 2));
        return target == allowed_ || StartsWith(target, allowed_ + L"\\");
    }

    std::wstring_view RestOfLine() {
        const size_t start = at_;
        while (at_ < text_.size() && text_[at_] != L'\r' && text_[at_] != L'\n') ++at_;
        return text_.substr(start, at_ - start);
    }

    bool Take(std::wstring_view expected) {
        if (text_.substr(at_, expected.size()) != expected) return false;
        at_ += expected.size();
        return true;
    }

    bool EndOfLine() {
        return at_ == text_.size() || text_[at_] == L'\r' || text_[at_] == L'\n';
    }

    // "text", with \\ and \" inside. A text can have line breaks of its own.
    bool Quoted() {
        if (!Take(L"\"")) return false;
        for (; at_ < text_.size(); ++at_) {
            if (text_[at_] == L'"') {
                ++at_;
                return true;
            }
            if (text_[at_] == L'\\') {
                ++at_;
                if (at_ == text_.size() || (text_[at_] != L'\\' && text_[at_] != L'"')) return false;
            }
        }
        return false;
    }

    // aa,bb,\ and on to the next line, which starts with spaces.
    bool Bytes() {
        for (;;) {
            if (Take(L"\\")) {
                if (!Take(L"\r\n") && !Take(L"\n")) return false;
                while (Take(L" ")) {}
            } else if (EndOfLine()) {
                return true;
            }
            if (at_ + 2 > text_.size() || !IsHexText(text_[at_]) || !IsHexText(text_[at_ + 1])) return false;
            at_ += 2;
            if (!Take(L",") && !EndOfLine()) return false;
        }
    }

    bool Value() {
        if (!Take(L"@") && !Quoted()) return false;
        if (!Take(L"=")) return false;
        if (at_ < text_.size() && text_[at_] == L'"') return Quoted() && EndOfLine();
        if (Take(L"dword:")) {
            const auto digits = RestOfLine();
            return !digits.empty() && digits.size() <= 8 && std::all_of(digits.begin(), digits.end(), IsHexText);
        }
        if (Take(L"hex:")) return Bytes();
        if (!Take(L"hex(")) return false;
        const size_t start = at_;
        while (at_ < text_.size() && IsHexText(text_[at_])) ++at_;
        return at_ > start && at_ - start <= 8 && Take(L"):") && Bytes();
    }

    std::wstring_view text_;
    std::wstring allowed_;
    size_t at_ = 0;
};

}  // namespace

bool RegFileOnlyTouches(std::wstring_view content, std::wstring_view key) {
    return RegFileReader(content, key).Accept();
}

BackupResult BackupSettings(const std::vector<BackupApp>& apps, const std::vector<std::wstring>& installed, const fs::path& zip,
                            const BackupPlaces& places) {
    BackupResult result;
    const Staging staging(places.staging);
    const auto archive = staging.Path() / L"archive";
    const auto partial = staging.Path() / L"partial";
    std::error_code error;
    if (staging.Ready()) fs::create_directories(archive, error);
    if (!staging.Ready() || error) {
        result.error = L"backupFailed";
        return result;
    }
    bool anyInstalled = false;
    {
        std::ofstream marker(archive / kMarker);
        marker << "Vitool Box settings backup\n";
        std::ofstream list(archive / kInstalledList, std::ios::binary);
        for (const auto& appId : installed) {
            if (!IsValidAppId(appId)) continue;
            list << WideToUtf8(appId) << "\n";
            anyInstalled = true;
        }
        marker.close();
        list.close();
        if (!marker || !list) {
            result.error = L"backupFailed";
            return result;
        }
    }

    std::vector<std::wstring> names;
    // Each app is gathered apart and only joins the archive once complete.
    for (const auto& app : apps) {
        std::error_code ignored;
        const auto folder = partial / std::to_wstring(result.saved.size() + result.failed.size());
        bool found = false;
        bool copied = CollectApp(app, folder, places, found);
        if (!found && copied) continue;
        copied = copied && UsePlainNames(folder, names);
        if (copied && Move(folder, archive / app.name)) {
            result.saved.push_back(app.name);
        } else {
            fs::remove_all(folder, ignored);
            result.failed.push_back(app.name);
        }
    }

    if (result.saved.empty() && !result.failed.empty()) {
        result.error = L"backupFailed";
        return result;
    }
    if (result.saved.empty() && !anyInstalled) {
        result.error = L"nothingToBackup";
        return result;
    }
    // A backup without one of the apps must not take the place of one that may have it.
    if (!result.failed.empty() && FindPath(zip) != RegistryStore::Presence::Missing) {
        result.saved.clear();
        result.error = L"backupIncomplete";
        return result;
    }

    bool written = true;
    if (!names.empty()) {
        std::ofstream list(archive / kFileNames, std::ios::binary);
        for (size_t i = 0; i < names.size(); ++i) list << i + 1 << "\t" << WideToUtf8(names[i]) << "\n";
        list.close();
        written = static_cast<bool>(list);
    }
    // First next to the final file, so taking its place is a rename.
    auto unfinished = zip;
    unfinished.replace_extension();
    unfinished += L".partial-" + staging.Path().filename().wstring() + L".zip";
    if (!written || !RunTool(L"tar.exe", L"-a -c -f backup.zip -C archive .", staging.Path()) ||
        !RunTool(L"tar.exe", L"-t -f backup.zip", staging.Path()) ||
        !MoveFileExW((staging.Path() / L"backup.zip").c_str(), unfinished.c_str(), MOVEFILE_COPY_ALLOWED | MOVEFILE_WRITE_THROUGH) ||
        !MoveFileExW(unfinished.c_str(), zip.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        fs::remove(unfinished, error);
        result.saved.clear();
        result.error = L"backupFailed";
    }
    return result;
}

BackupContents InspectBackup(const fs::path& zip, const std::vector<BackupApp>& apps, const BackupPlaces& places) {
    BackupContents contents;
    const Staging staging(places.staging);
    fs::path archive;
    if (!OpenArchive(zip, staging, archive)) {
        contents.error = L"notABackup";
        return contents;
    }
    contents.installed = ReadInstalledList(archive / kInstalledList);
    for (const auto& app : apps) {
        std::vector<RestoreStep> steps;
        // One that is not acceptable is listed too: restoring it says so.
        if (FindSteps(app, archive, places, steps) && steps.empty()) continue;
        contents.apps.push_back(app.name);
        if (std::any_of(steps.begin(), steps.end(), [](const RestoreStep& step) { return !step.target.empty(); })) {
            contents.withData.push_back(app.name);
        }
    }
    // The marker is written when the backup is made, and the archive keeps its date.
    WIN32_FILE_ATTRIBUTE_DATA marker{};
    if (GetFileAttributesExW((archive / kMarker).c_str(), GetFileExInfoStandard, &marker)) {
        const ULARGE_INTEGER time{{marker.ftLastWriteTime.dwLowDateTime, marker.ftLastWriteTime.dwHighDateTime}};
        contents.madeAt = static_cast<long long>(time.QuadPart / 10000) - 11644473600000LL;
    }
    return contents;
}

InterruptedRestores RecoverRestores(const BackupPlaces& places) {
    InterruptedRestores result;
    std::vector<fs::path> files;
    std::error_code error;
    for (fs::directory_iterator it(places.journals, error), end; !error && it != end; it.increment(error)) {
        if (it->path().extension() == L".txt") files.push_back(it->path());
    }
    std::vector<fs::path> known;
    for (const auto& file : files) {
        auto journal = RestoreJournal::Open(file);
        if (!journal) continue;
        for (const auto& step : journal->steps) {
            known.push_back(step.fresh);
            known.push_back(step.previous);
        }
        RecoverRestore(file.stem().wstring(), *journal, places, result);
    }
    for (const auto& root : {places.roaming, places.local}) {
        if (!root.empty()) RecoverByName(root, known, result);
    }
    return result;
}

RestoreResult RestoreSettings(const fs::path& zip, const std::vector<BackupApp>& apps, const BackupPlaces& places,
                              const std::function<std::wstring(const BackupApp&)>& before, const std::function<void(const BackupApp&)>& after) {
    RestoreResult result;
    const Staging staging(places.staging);
    fs::path archive;
    if (!OpenArchive(zip, staging, archive)) {
        result.error = L"notABackup";
        return result;
    }
    result.installed = ReadInstalledList(archive / kInstalledList);
    result.interrupted = RecoverRestores(places);
    for (const auto& app : apps) RestoreApp(app, archive, places, before, after, result);
    if (result.restored.empty() && result.failed.empty() && result.installed.empty()) result.error = L"nothingRestored";
    return result;
}

}  // namespace vitool
