#include "core/backup.h"

#include <windows.h>
#include <shlobj.h>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <optional>

#include "core/packages.h"
#include "core/paths.h"
#include "core/text.h"

namespace vitool {
namespace {

namespace fs = std::filesystem;

constexpr wchar_t kMarker[] = L"vitool-backup.txt";
// One AppId per line: the apps that were installed when the backup was made.
constexpr wchar_t kInstalledList[] = L"installed-apps.txt";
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
bool RunTool(const wchar_t* exe, const std::wstring& arguments) {
    const auto program = SystemTool(exe);
    std::wstring command = L"\"" + program.wstring() + L"\" " + arguments;
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(program.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) {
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

std::wstring ReadRegFile(const fs::path& file) {
    std::ifstream input(file, std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    if (bytes.size() >= 2 && static_cast<unsigned char>(bytes[0]) == 0xFF && static_cast<unsigned char>(bytes[1]) == 0xFE) {
        return std::wstring(reinterpret_cast<const wchar_t*>(bytes.data() + 2), (bytes.size() - 2) / sizeof(wchar_t));
    }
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

// The archive's files, when it is one of ours.
bool OpenArchive(const fs::path& zip, const Staging& staging) {
    std::error_code ignored;
    return staging.Ready() && RunTool(L"tar.exe", L"-x -f " + Quoted(zip) + L" -C " + Quoted(staging.Path())) &&
           fs::is_regular_file(staging.Path() / kMarker, ignored);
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
    fs::path fresh;             // the copy of source, next to target, ready to take its place
    fs::path previous;          // what was there before: the folder, moved aside, or the exported key
    bool hadPrevious = false;
    bool changed = false;       // from here on, a failure has to be undone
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

// "Name (before restore 2026-12-22 18.30.45)", next to the original.
fs::path PreviousName(const fs::path& original, const wchar_t* extension) {
    SYSTEMTIME now{};
    GetLocalTime(&now);
    wchar_t stamp[64];
    swprintf_s(stamp, L" (before restore %04u-%02u-%02u %02u.%02u.%02u", now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
    for (int number = 1;; ++number) {
        fs::path name = original;
        name += stamp + (number > 1 ? L" " + std::to_wstring(number) : std::wstring()) + L")" + extension;
        if (number == 1000 || FindPath(name) == RegistryStore::Presence::Missing) return name;
    }
}

bool Apply(RestoreStep& step, const BackupPlaces& places) {
    const bool registry = step.entry.place == Place::Registry;
    const auto presence = registry ? places.registry->Find(step.entry.name) : FindPath(step.target);
    if (presence == RegistryStore::Presence::Unknown) return false;
    if (registry) {
        if (presence == RegistryStore::Presence::Present) {
            const auto file = PreviousName(places.local / step.entry.name, L".reg");
            if (!places.registry->Export(step.entry.name, file)) {
                std::error_code ignored;
                fs::remove(file, ignored);
                return false;
            }
            step.previous = file;
            step.hadPrevious = true;
        }
        step.changed = true;
        return places.registry->Remove(step.entry.name) && places.registry->Import(step.source);
    }
    if (presence == RegistryStore::Presence::Present) {
        const auto aside = PreviousName(step.target, L"");
        // Fails, with nothing touched, while any file inside is open.
        if (!Move(step.target, aside)) return false;
        step.previous = aside;
        step.hadPrevious = true;
    }
    step.changed = true;
    return Move(step.fresh, step.target);
}

// Puts back what was there before. False leaves it in step.previous.
bool Undo(const RestoreStep& step, const BackupPlaces& places) {
    std::error_code ignored;
    if (step.entry.place == Place::Registry) {
        const bool removed = places.registry->Remove(step.entry.name);
        if (!step.hadPrevious) return removed;
        if (!places.registry->Import(step.previous)) return false;
        fs::remove(step.previous, ignored);
        return true;
    }
    if (FindPath(step.target) != RegistryStore::Presence::Missing && !Move(step.target, step.fresh)) return false;
    return !step.hadPrevious || Move(step.previous, step.target);
}

void RestoreApp(const BackupApp& app, const fs::path& archive, const BackupPlaces& places, const std::function<bool(const BackupApp&)>& before,
                const std::function<void(const BackupApp&)>& after, RestoreResult& result) {
    std::vector<RestoreStep> steps;
    const auto discardCopies = [&] {
        std::error_code ignored;
        for (const auto& step : steps) {
            if (!step.fresh.empty()) fs::remove_all(step.fresh, ignored);
        }
    };
    const auto fail = [&](std::wstring error) {
        discardCopies();
        result.failed.push_back({app.name, std::move(error)});
    };

    if (!FindSteps(app, archive, places, steps)) return fail(L"restoreInvalid");
    if (steps.empty()) return;

    // The slow part, and the one a full disk stops, comes before anything is
    // touched. What is left are renames and the registry.
    for (auto& step : steps) {
        if (step.target.empty()) continue;
        step.fresh = step.target;
        step.fresh += L".vitool-restoring";
        std::error_code ignored;
        fs::remove_all(step.fresh, ignored);   // left by a restore that was cut off
        if (FindPath(step.fresh) != RegistryStore::Presence::Missing || !CopyFolder(step.source, step.fresh)) return fail(L"restoreFailed");
    }

    if (before && !before(app)) return fail(L"closeFailed");
    const bool done = std::all_of(steps.begin(), steps.end(), [&](RestoreStep& step) { return Apply(step, places); });
    if (done) {
        // The previous data stays for the user to delete. An exported key is
        // only worth keeping as part of it.
        const bool data = std::any_of(steps.begin(), steps.end(), [](const RestoreStep& step) { return !step.target.empty() && step.hadPrevious; });
        for (const auto& step : steps) {
            std::error_code ignored;
            if (!step.hadPrevious) continue;
            if (data) result.kept.push_back(step.previous);
            else fs::remove(step.previous, ignored);
        }
        result.restored.push_back(app.name);
        discardCopies();
    } else {
        std::wstring error = L"restoreFailed";
        for (auto step = steps.rbegin(); step != steps.rend(); ++step) {
            if (step->changed && !Undo(*step, places) && step->hadPrevious) error = L"restoreNotUndone|" + step->previous.wstring();
        }
        fail(std::move(error));
    }
    if (after) after(app);
}

}  // namespace

BackupPlaces UserPlaces() {
    static WindowsRegistry registry;
    return {KnownFolder(FOLDERID_RoamingAppData), KnownFolder(FOLDERID_LocalAppData), DataDir() / L"backup-staging", &registry};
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

bool RegFileOnlyTouches(std::wstring_view content, std::wstring_view key) {
    const auto allowed = ToLower(key);
    bool header = false;
    while (!content.empty()) {
        const auto end = content.find(L'\n');
        auto line = content.substr(0, end);
        content = end == std::wstring_view::npos ? std::wstring_view() : content.substr(end + 1);
        while (!line.empty() && (line.back() == L'\r' || line.back() == L' ')) line.remove_suffix(1);
        while (!line.empty() && line.front() == L' ') line.remove_prefix(1);
        if (line.empty()) continue;
        if (!header) {
            if (line != L"Windows Registry Editor Version 5.00" && line != L"REGEDIT4") return false;
            header = true;
            continue;
        }
        if (line.front() != L'[') continue;
        line.remove_prefix(1);
        if (!line.empty() && line.front() == L'-') line.remove_prefix(1);
        const auto close = line.find(L']');
        if (close == std::wstring_view::npos) return false;
        const auto target = ToLower(line.substr(0, close));
        if (target != allowed && !StartsWith(target, allowed + L"\\")) return false;
    }
    return header;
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

    // Each app is gathered apart and only joins the archive once complete.
    for (const auto& app : apps) {
        std::error_code ignored;
        const auto folder = partial / std::to_wstring(result.saved.size() + result.failed.size());
        bool found = false;
        const bool copied = CollectApp(app, folder, places, found);
        if (!found && copied) continue;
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

    // Next to the final file, so taking its place is a rename. tar picks the
    // format by the extension.
    auto unfinished = zip;
    unfinished.replace_extension();
    unfinished += L".partial-" + staging.Path().filename().wstring() + L".zip";
    if (!RunTool(L"tar.exe", L"-a -c -f " + Quoted(unfinished) + L" -C " + Quoted(archive) + L" .") ||
        !RunTool(L"tar.exe", L"-t -f " + Quoted(unfinished)) ||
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
    if (!OpenArchive(zip, staging)) {
        contents.error = L"notABackup";
        return contents;
    }
    contents.installed = ReadInstalledList(staging.Path() / kInstalledList);
    for (const auto& app : apps) {
        std::vector<RestoreStep> steps;
        // One that is not acceptable is listed too: restoring it says so.
        if (FindSteps(app, staging.Path(), places, steps) && steps.empty()) continue;
        contents.apps.push_back(app.name);
        if (std::any_of(steps.begin(), steps.end(), [](const RestoreStep& step) { return !step.target.empty(); })) {
            contents.withData.push_back(app.name);
        }
    }
    // The marker is written when the backup is made, and the archive keeps its date.
    WIN32_FILE_ATTRIBUTE_DATA marker{};
    if (GetFileAttributesExW((staging.Path() / kMarker).c_str(), GetFileExInfoStandard, &marker)) {
        const ULARGE_INTEGER time{{marker.ftLastWriteTime.dwLowDateTime, marker.ftLastWriteTime.dwHighDateTime}};
        contents.madeAt = static_cast<long long>(time.QuadPart / 10000) - 11644473600000LL;
    }
    return contents;
}

RestoreResult RestoreSettings(const fs::path& zip, const std::vector<BackupApp>& apps, const BackupPlaces& places,
                              const std::function<bool(const BackupApp&)>& before, const std::function<void(const BackupApp&)>& after) {
    RestoreResult result;
    const Staging staging(places.staging);
    if (!OpenArchive(zip, staging)) {
        result.error = L"notABackup";
        return result;
    }
    result.installed = ReadInstalledList(staging.Path() / kInstalledList);
    for (const auto& app : apps) RestoreApp(app, staging.Path(), places, before, after, result);
    if (result.restored.empty() && result.failed.empty() && result.installed.empty()) result.error = L"nothingRestored";
    return result;
}

}  // namespace vitool
