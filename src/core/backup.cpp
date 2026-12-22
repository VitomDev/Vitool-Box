#include "core/backup.h"

#include <windows.h>
#include <shlobj.h>

#include <algorithm>
#include <cwctype>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <set>

#include "core/download.h"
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
// What each app has in the archive, with its original names: how many lines
// follow, and one per file or folder, "SHA-256\tpath" or "folder\tpath".
constexpr wchar_t kContents[] = L"file-list.txt";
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

void Step(const BackupPlaces& places) {
    if (places.onStep) places.onStep();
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

// Any path, however long: without this prefix many PCs stop at 259 characters.
fs::path Long(fs::path path) {
    const auto text = path.make_preferred().wstring();
    if (!path.is_absolute() || StartsWith(text, L"\\\\?\\")) return path;
    return StartsWith(text, L"\\\\") ? L"\\\\?\\UNC" + text.substr(1) : L"\\\\?\\" + text;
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
// delete must not end up in this one. Its name is short, as tar.exe can be
// limited to 259 characters.
class Staging {
public:
    explicit Staging(const fs::path& root) {
        std::error_code error;
        fs::remove_all(Long(root), error);
        fs::create_directories(root, error);
        for (int number = 1; number <= 100 && !ready_; ++number) {
            path_ = root / std::to_wstring(number);
            ready_ = CreateDirectoryW(path_.c_str(), nullptr) != FALSE;
        }
    }
    ~Staging() {
        std::error_code ignored;
        if (ready_) fs::remove_all(Long(path_), ignored);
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
    fs::create_directories(to.parent_path(), error);
    if (error) return false;
    // Nothing is overwritten: there is nothing there, unless something is wrong.
    fs::copy(Long(from), Long(to), fs::copy_options::recursive, error);
    return !error;
}

// Renames within a folder, so it either happens or it doesn't: nothing is
// copied. A virus scanner can hold a file for a moment, so it insists a little.
bool Move(const fs::path& from, const fs::path& to) {
    for (int attempt = 0; attempt < 15; ++attempt) {
        if (MoveFileExW(Long(from).c_str(), Long(to).c_str(), 0)) return true;
        const DWORD error = GetLastError();
        if (error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION && error != ERROR_LOCK_VIOLATION) return false;
        Sleep(200);
    }
    return false;
}

// Presence of a file or folder; Unknown when Windows won't say.
RegistryStore::Presence FindPath(const fs::path& path) {
    std::error_code error;
    const auto type = fs::symlink_status(Long(path), error).type();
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
        return RunTool(L"reg.exe", L"export " + Quoted(L"HKCU\\Software\\" + name) + L" " + Quoted(file) + L" /y");
    }
    bool Import(const fs::path& file) override { return RunTool(L"reg.exe", L"import " + Quoted(file)); }
    bool Remove(const std::wstring& name) override {
        const LSTATUS status = RegDeleteTreeW(HKEY_CURRENT_USER, (L"Software\\" + name).c_str());
        return status == ERROR_SUCCESS || status == ERROR_FILE_NOT_FOUND;
    }
};

// "Name.txt", then "Name 2.txt", "Name 3.txt"...
fs::path FreeName(const fs::path& name, const std::wstring& ending) {
    for (int number = 1;; ++number) {
        fs::path candidate = name;
        candidate += (number > 1 ? L" " + std::to_wstring(number) : std::wstring()) + ending;
        if (number == 1000 || FindPath(candidate) == RegistryStore::Presence::Missing) return candidate;
    }
}

// Whether every character of a name is one of a code page of Windows.
bool IsInCodePage(const std::wstring& name, UINT page) {
    if (page == 0 || page == CP_UTF8) return false;   // tar.exe was not made for it
    BOOL replaced = FALSE;
    std::string bytes(name.size() * 4, '\0');
    const int length = WideCharToMultiByte(page, WC_NO_BEST_FIT_CHARS, name.data(), static_cast<int>(name.size()), bytes.data(), static_cast<int>(bytes.size()),
                                           nullptr, &replaced);
    if (length <= 0 || replaced) return false;
    bytes.resize(length);
    // Half of a character can look like a separator (in Japanese, for one).
    return bytes.find('\\') == std::string::npos && bytes.find('/') == std::string::npos;
}

// The code page of the programs of Windows. This one can have another.
UINT CodePageOf(const wchar_t* locale) {
    UINT page = 0;
    GetLocaleInfoEx(locale, LOCALE_IDEFAULTANSICODEPAGE | LOCALE_RETURN_NUMBER, reinterpret_cast<PWSTR>(&page), sizeof(page) / sizeof(wchar_t));
    return page;
}

// Names Windows reserves, or trims, unless they are asked for with Long.
bool IsSpecialName(const std::wstring& name) {
    if (name.back() == L' ' || name.back() == L'.') return true;
    auto base = ToLower(name.substr(0, name.find(L'.')));
    while (!base.empty() && base.back() == L' ') base.pop_back();
    if (base == L"con" || base == L"prn" || base == L"aux" || base == L"nul" || base == L"conin$" || base == L"conout$") return true;
    return base.size() == 4 && (StartsWith(base, L"com") || StartsWith(base, L"lpt"));
}

// tar.exe only knows the characters of the language of Windows: with any other
// in a name it crashes, skips the file or writes a similar one. Those names are
// written apart. The rest stay as they are, for the versions of Vitool Box
// that don't know about that.
bool HasPlainName(const std::wstring& name) {
    if (name.empty() || StartsWith(ToLower(name), kRenamed) || IsSpecialName(name)) return false;
    if (std::all_of(name.begin(), name.end(), [](wchar_t c) { return c >= 0x20 && c < 0x7F; })) return true;
    // Accents apart from their letter come back joined to it.
    if (std::any_of(name.begin(), name.end(), [](wchar_t c) { return c < 0x20 || (c >= 0x7F && c < 0xA0); }) ||
        !IsNormalizedString(NormalizationC, name.data(), static_cast<int>(name.size()))) {
        return false;
    }
    return IsInCodePage(name, CodePageOf(LOCALE_NAME_SYSTEM_DEFAULT)) && IsInCodePage(name, CodePageOf(LOCALE_NAME_USER_DEFAULT));
}

bool IsFileName(const std::wstring& name) {
    // Most programs drop the dots and spaces at the end, and ".. " is ".." to them.
    if (name.size() > 255 || name.find_first_not_of(L". ") == std::wstring::npos) return false;
    return std::none_of(name.begin(), name.end(), [](wchar_t c) { return c < 0x20 || std::wstring_view(L"<>:\"/\\|?*").find(c) != std::wstring_view::npos; });
}

struct Item {
    fs::path path;
    bool folder;
    bool link;   // neither a folder nor a file: it leads somewhere else
};

// What is directly inside a folder.
bool ListFolder(const fs::path& folder, std::vector<Item>& items) {
    std::error_code error;
    for (fs::directory_iterator it(Long(folder), error), end; !error && it != end; it.increment(error)) {
        const auto type = it->symlink_status(error).type();
        if (error) return false;
        const bool isFolder = type == fs::file_type::directory;
        items.push_back({it->path(), isFolder, !isFolder && type != fs::file_type::regular});
    }
    return !error;
}

// Every file and folder of an app, by its path in the archive.
using Contents = std::map<std::wstring, std::string>;

bool AddContents(const fs::path& folder, const std::wstring& name, Contents& contents) {
    contents[name] = "folder";
    std::vector<Item> items;
    if (!ListFolder(folder, items)) return false;
    for (const auto& item : items) {
        if (item.link) return false;
        const auto inside = name + L"\\" + item.path.filename().wstring();
        if (item.folder) {
            if (!AddContents(item.path, inside, contents)) return false;
        } else if ((contents[inside] = Sha256File(item.path)).empty()) {
            return false;
        }
    }
    return true;
}

// tar.exe can be limited to paths of 259 characters, and the archive may be
// opened on a PC where they start with a longer one.
size_t RoomIn(const fs::path& archive) {
    const size_t used = archive.wstring().size() + 1 + 25;
    return used < 199 ? 259 - used : 60;
}

struct PlainNames {
    std::vector<std::wstring> originals;
    size_t room = 0;
};

// Gives plain, short names to what is in a folder, adding the original ones to
// names. length is the one of the folder's path in the archive with its
// original names, and longest becomes that of the longest one inside.
bool UsePlainNames(const fs::path& folder, size_t length, PlainNames& names, size_t& longest) {
    std::vector<Item> items;
    if (!ListFolder(folder, items)) return false;
    for (const auto& item : items) {
        const auto name = item.path.filename().wstring();
        const size_t own = length + 1 + name.size();
        size_t deepest = own;
        if (item.folder && !UsePlainNames(item.path, own, names, deepest)) return false;
        longest = (std::max)(longest, deepest);
        const bool tooLong = deepest > names.room && own > names.room / 2 && name.size() > 8;
        if (HasPlainName(name) && !tooLong) continue;
        // Half a surrogate pair is valid in a name, but can't be written down.
        if (!IsFileName(name) || Utf8ToWide(WideToUtf8(name)) != name) return false;
        names.originals.push_back(name);
        if (!Move(item.path, item.path.parent_path() / (kRenamed + std::to_wstring(names.originals.size())))) return false;
    }
    return true;
}

// The length of the longest path inside a folder, or nothing if it can't be read.
std::optional<size_t> LongestPath(const fs::path& folder, size_t length) {
    std::vector<Item> items;
    if (!ListFolder(folder, items)) return std::nullopt;
    size_t longest = length;
    for (const auto& item : items) {
        const size_t own = length + 1 + item.path.filename().wstring().size();
        const auto deepest = item.folder ? LongestPath(item.path, own) : own;
        if (!deepest) return std::nullopt;
        longest = (std::max)(longest, *deepest);
    }
    return longest;
}

// An archive once extracted. The apps are the folders in it.
struct Archive {
    fs::path folder;
    std::set<std::wstring> damaged;   // apps that are not as they were saved, in lower case
};

// The other way round, for what is in one folder. False if one is not known.
bool UseOriginalNames(const fs::path& folder, const std::map<std::wstring, std::wstring>& names) {
    std::vector<Item> items;
    if (!ListFolder(folder, items)) return false;
    bool all = true;
    for (const auto& item : items) {
        if (item.folder) all = UseOriginalNames(item.path, names) && all;
        const auto name = item.path.filename().wstring();
        if (!StartsWith(name, kRenamed)) continue;
        const auto original = names.find(name);
        all = original != names.end() && Move(item.path, item.path.parent_path() / original->second) && all;
    }
    return all;
}

// Whether nothing in a folder leads out of it.
bool HasNoLinks(const fs::path& folder) {
    std::vector<Item> items;
    return ListFolder(folder, items) &&
           std::all_of(items.begin(), items.end(), [](const Item& item) { return !item.link && (!item.folder || HasNoLinks(item.path)); });
}

// "App\\folder\\file", with nothing that could lead anywhere else once it is
// added to the folder of the archive.
bool IsPathInArchive(std::wstring_view path) {
    for (bool first = true;; first = false) {
        const auto end = path.find(L'\\');
        const std::wstring name(path.substr(0, end));
        if (!IsFileName(name) || (first && !IsSafeFileName(name))) return false;
        if (end == std::wstring_view::npos) return true;
        path.remove_prefix(end + 1);
    }
}

// What the archive should have of each app. Nothing if the list is not whole,
// or has anything Vitool Box doesn't write.
std::optional<std::map<std::wstring, Contents>> ReadContents(const fs::path& file) {
    std::ifstream list(file, std::ios::binary);
    std::string line;
    if (!list || !std::getline(list, line)) return std::nullopt;
    const auto count = std::strtoull(line.c_str(), nullptr, 10);
    std::map<std::wstring, Contents> apps;
    unsigned long long read = 0;
    for (; std::getline(list, line); ++read) {
        const auto tab = line.find('\t');
        if (tab == std::string::npos) return std::nullopt;
        const auto path = Utf8ToWide(std::string_view(line).substr(tab + 1));
        const auto what = std::string_view(line).substr(0, tab);
        if (!IsPathInArchive(path) || (what != "folder" && !IsValidSha256(what))) return std::nullopt;
        apps[path.substr(0, path.find(L'\\'))][path] = line.substr(0, tab);
    }
    return read == count ? std::optional(std::move(apps)) : std::nullopt;
}

// Extracts one of the zips in the staging folder and checks each app, so what
// is wrong with one doesn't affect the others. tar.exe works inside that
// folder, with short names: the user's own can be one it can't handle. False
// if it is not one of our archives. exact: nothing can be there that is not in
// the list, as in an archive that was just made.
bool OpenArchive(const Staging& staging, const wchar_t* zip, const wchar_t* folder, bool exact, Archive& archive) {
    std::error_code error;
    archive.folder = staging.Path() / folder;
    if (!fs::create_directory(archive.folder, error)) return false;
    const bool whole = RunTool(L"tar.exe", std::wstring(L"-x -f ") + zip + L" -C " + folder, staging.Path());
    std::vector<Item> items;
    if (!ListFolder(archive.folder, items) || std::any_of(items.begin(), items.end(), [](const Item& item) { return item.link; })) return false;
    if (!fs::is_regular_file(archive.folder / kMarker, error)) return false;
    const auto contents = ReadContents(archive.folder / kContents);
    if (!contents && FindPath(archive.folder / kContents) != RegistryStore::Presence::Missing) return false;
    // Without the list there is no way to know which app has what is missing.
    if (!contents && (!whole || exact)) return false;

    std::map<std::wstring, std::wstring> names;
    const bool renamed = fs::exists(archive.folder / kFileNames, error);
    if (renamed) {
        std::ifstream list(archive.folder / kFileNames, std::ios::binary);
        std::string line;
        while (std::getline(list, line)) {
            const auto tab = line.find('\t');
            if (tab == std::string::npos) continue;
            const auto name = Utf8ToWide(std::string_view(line).substr(tab + 1));
            if (IsFileName(name)) names[kRenamed + Utf8ToWide(std::string_view(line).substr(0, tab))] = name;
        }
    }
    for (const auto& item : items) {
        const auto app = item.path.filename().wstring();
        if (!item.folder) continue;
        if (!HasNoLinks(item.path) || (renamed && !UseOriginalNames(item.path, names)) || (contents && !contents->contains(app) && (!whole || exact))) archive.damaged.insert(ToLower(app));
    }
    if (!contents) return true;
    for (const auto& [app, expected] : *contents) {
        Contents found;
        if (AddContents(archive.folder / app, app, found) && (!exact || found.size() == expected.size()) &&
            std::all_of(expected.begin(), expected.end(), [&](const auto& item) {
                const auto same = found.find(item.first);
                return same != found.end() && same->second == item.second;
            })) {
            continue;
        }
        archive.damaged.insert(ToLower(app));
    }
    return true;
}

// The same with a file of the user.
bool OpenBackup(const fs::path& zip, const Staging& staging, Archive& archive) {
    std::error_code error;
    if (!staging.Ready() || !fs::copy_file(Long(zip), staging.Path() / L"backup.zip", error)) return false;
    const bool opened = OpenArchive(staging, L"backup.zip", L"archive", false, archive);
    fs::remove(staging.Path() / L"backup.zip", error);
    return opened;
}

// Makes backup.zip out of the archive folder and opens it again to check it.
// Returns the apps that are not in it as they should, or nothing if it could
// not be made and no app is to blame.
std::optional<std::set<std::wstring>> MakeArchive(const Staging& staging, const PlainNames& names, const std::map<std::wstring, Contents>& contents) {
    const auto folder = staging.Path() / L"archive";
    {
        std::ofstream list(folder / kFileNames, std::ios::binary);
        for (size_t i = 0; i < names.originals.size(); ++i) list << i + 1 << "\t" << WideToUtf8(names.originals[i]) << "\n";
        std::ofstream files(folder / kContents, std::ios::binary);
        size_t count = 0;
        for (const auto& [app, items] : contents) count += items.size();
        files << count << "\n";
        for (const auto& [app, items] : contents) {
            for (const auto& [path, hash] : items) files << hash << "\t" << WideToUtf8(path) << "\n";
        }
        list.close();
        files.close();
        if (!list || !files) return std::nullopt;
    }
    const auto check = [&](const std::wstring& what, Archive& made) {
        std::error_code ignored;
        fs::remove(staging.Path() / L"backup.zip", ignored);
        // In UTF-8 the names don't depend on the language of the console.
        const bool good = RunTool(L"tar.exe", L"-a -c --options zip:hdrcharset=UTF-8 -f backup.zip -C archive " + what, staging.Path()) &&
                          OpenArchive(staging, L"backup.zip", L"check", true, made);
        fs::remove_all(Long(staging.Path() / L"check"), ignored);
        return good;
    };
    Archive all;
    if (check(L".", all)) return all.damaged;
    // One by one, to find which it was, if it can be made without any.
    const auto lists = std::wstring(kMarker) + L" " + kFileNames + L" " + kContents;
    Archive none;
    if (!check(lists, none)) return std::nullopt;
    std::set<std::wstring> damaged;
    for (const auto& [app, items] : contents) {
        Archive one;
        if (!check(lists + L" \"./" + app + L"\"", one) || one.damaged.contains(ToLower(app))) damaged.insert(ToLower(app));
    }
    return damaged.empty() ? std::nullopt : std::optional(damaged);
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

// Exports a key, if it can be imported again: reg.exe could take a line of a
// text that starts with "[" for another key, and there is no way to be sure it
// won't. Returns an error key.
std::wstring ExportKey(const std::wstring& name, const fs::path& file, const BackupPlaces& places) {
    const bool exported = places.registry->Export(name, file);
    if (exported && RegFileOnlyTouches(ReadRegFile(file), FullKey(name))) return {};
    std::error_code ignored;
    fs::remove(file, ignored);
    return exported ? L"registryText" : L"registryExport";
}

// Copies everything one app lists into a folder. found: it had something to
// copy. Returns an error key.
std::wstring CollectApp(const BackupApp& app, const fs::path& folder, const BackupPlaces& places, bool& found) {
    for (const auto& text : app.entries) {
        const auto entry = ParseEntry(text);
        if (!entry) continue;
        if (entry->place == Place::Registry) {
            const auto presence = places.registry->Find(entry->name);
            if (presence == RegistryStore::Presence::Missing) continue;
            found = true;
            std::error_code error;
            fs::create_directories(folder / L"registry", error);
            if (error || presence != RegistryStore::Presence::Present) return L"backupCopy";
            if (auto problem = ExportKey(entry->name, folder / L"registry" / (entry->name + L".reg"), places); !problem.empty()) return problem;
        } else {
            const auto& root = RootOf(entry->place, places);
            if (root.empty()) return L"backupCopy";
            const auto source = root / entry->name;
            std::error_code error;
            const auto type = fs::status(source, error).type();
            if (type == fs::file_type::not_found) continue;
            found = true;
            if (type != fs::file_type::directory) return L"backupCopy";
            if (!CopyFolder(source, folder / FolderInArchive(entry->place) / entry->name)) return L"backupCopy";
        }
    }
    return {};
}

// One thing an app gets back from the archive.
struct RestoreStep {
    Entry entry;
    fs::path source;            // in the archive
    fs::path target;            // the folder it replaces (empty for a registry key)
};

// What the archive has of an app. False if a part of it is not acceptable.
bool FindSteps(const BackupApp& app, const Archive& archive, const BackupPlaces& places, std::vector<RestoreStep>& steps) {
    std::error_code ignored;
    if (archive.damaged.contains(ToLower(app.name))) return false;
    for (const auto& text : app.entries) {
        const auto entry = ParseEntry(text);
        if (!entry) continue;
        RestoreStep step{*entry};
        if (entry->place == Place::Registry) {
            step.source = archive.folder / app.name / L"registry" / (entry->name + L".reg");
            if (!fs::is_regular_file(step.source, ignored)) continue;
            if (!RegFileOnlyTouches(ReadRegFile(step.source), FullKey(entry->name))) return false;
        } else {
            step.source = archive.folder / app.name / FolderInArchive(entry->place) / entry->name;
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
    return DatedName(original, kAsideName, extension);
}

// Whether a folder has files written after a moment. A copy keeps the dates of
// the files, so in one that was just restored those are the app's. What can't
// be read counts as written. The other way round it proves nothing: a file can
// have any date.
bool ChangedSince(const fs::path& folder, unsigned long long time) {
    std::error_code error;
    for (fs::recursive_directory_iterator it(Long(folder), error), end; !error && it != end; it.increment(error)) {
        if (it->is_directory(error)) continue;
        WIN32_FILE_ATTRIBUTE_DATA data{};
        if (!GetFileAttributesExW(it->path().c_str(), GetFileExInfoStandard, &data)) return true;
        if (ULARGE_INTEGER{{data.ftLastWriteTime.dwLowDateTime, data.ftLastWriteTime.dwHighDateTime}}.QuadPart > time) return true;
    }
    return static_cast<bool>(error);
}

using Presence = RegistryStore::Presence;

// The values of a .reg file by key and name, as they are written in it.
using KeyValues = std::map<std::wstring, std::wstring>;
std::optional<KeyValues> ReadKeyValues(std::wstring_view content, std::wstring_view key);

std::optional<KeyValues> ReadKeyFile(const fs::path& file, const std::wstring& name) {
    return ReadKeyValues(ReadRegFile(file), FullKey(name));
}

bool Apply(RestoreJournal& journal, size_t index, const BackupPlaces& places) {
    const auto& plan = journal.steps[index];
    if (plan.key.empty()) {
        const auto presence = FindPath(plan.target);
        if (presence == Presence::Unknown) return false;
        if (presence == Presence::Missing) {
            if (!journal.HadNone(index)) return false;
        } else if (!Move(plan.target, plan.previous)) {
            return false;   // with nothing touched: a file inside is open
        }
        Step(places);
        if (!Move(plan.fresh, plan.target)) return false;
        Step(places);
        return true;
    }
    // It was exported before starting.
    if (!(FindPath(plan.previous) == Presence::Present ? journal.Exported(index) : journal.HadNone(index))) return false;
    Step(places);
    if (!places.registry->Remove(plan.key)) return false;
    Step(places);
    if (!places.registry->Import(journal.KeyFile(index))) return false;
    Step(places);
    return true;
}

// Moves out of the way what is in the place of a folder. It is never deleted,
// even if it looks like the copy of the backup: there is no way to know that
// the app has not written in it.
bool ClearTarget(RestoreJournal& journal, size_t index) {
    const auto target = journal.steps[index].target;
    if (FindPath(target) == Presence::Missing) return true;
    const auto name = InterruptedName(target, L"");
    return journal.Aside(index, name) && Move(target, name);
}

enum class KeyNow {
    Unknown,
    AsBefore,   // as it was before the restore
    Ours,       // empty, or exactly what the restore wrote
    Partial,    // part of one of those, as when it is cut off
    Newer,      // something else
};

// Compares a key with what it had and with what the restore writes, from an
// export of it (now).
KeyNow CompareKey(const RestoreJournal& journal, size_t index, const BackupPlaces& places, const fs::path& now) {
    const auto& step = journal.steps[index];
    const auto presence = places.registry->Find(step.key);
    if (presence == Presence::Missing) return KeyNow::Ours;
    if (presence == Presence::Unknown || !places.registry->Export(step.key, now)) return KeyNow::Unknown;
    const auto values = ReadKeyFile(now, step.key);
    const auto before = step.exported ? ReadKeyFile(step.previous, step.key) : std::nullopt;
    const auto written = ReadKeyFile(journal.KeyFile(index), step.key);
    if (!values) return KeyNow::Newer;
    if (values == before) return KeyNow::AsBefore;
    if (values == written) return KeyNow::Ours;
    const auto isIn = [&](const std::optional<KeyValues>& all) {
        return all && std::all_of(values->begin(), values->end(), [&](const auto& value) {
            const auto same = all->find(value.first);
            return same != all->end() && same->second == value.second;
        });
    };
    return isIn(before) || isIn(written) ? KeyNow::Partial : KeyNow::Newer;
}

enum class Back { Yes, No, LeftNewer };

Back PutKeyBack(RestoreJournal& journal, size_t index, bool afterCut, const BackupPlaces& places) {
    const auto step = journal.steps[index];
    std::error_code ignored;
    auto now = journal.KeyFile(index);
    now += L".now";
    const auto state = CompareKey(journal, index, places, now);
    if (state == KeyNow::AsBefore || state == KeyNow::Ours) fs::remove(now, ignored);
    if (state == KeyNow::Unknown) {
        fs::remove(now, ignored);
        return Back::No;
    }
    if (state == KeyNow::AsBefore) return Back::Yes;
    if (state == KeyNow::Newer && afterCut) {
        // The app has used it since. The old one stays in its file.
        fs::remove(now, ignored);
        return step.exported ? Back::LeftNewer : Back::Yes;
    }
    if (state != KeyNow::Ours) {
        const auto name = InterruptedName(places.local / step.key, L".reg");
        if (!journal.Aside(index, name) || !MoveFileExW(now.c_str(), name.c_str(), MOVEFILE_COPY_ALLOWED | MOVEFILE_WRITE_THROUGH)) {
            fs::remove(now, ignored);
            return Back::No;
        }
    }
    Step(places);
    if (!places.registry->Remove(step.key)) return Back::No;
    Step(places);
    if (step.exported && !places.registry->Import(step.previous)) return Back::No;
    Step(places);
    return Back::Yes;
}

// Puts one thing back as it was before the restore. Works from what is on the
// disk, so it can be done again after stopping anywhere.
Back PutBack(RestoreJournal& journal, size_t index, bool afterCut, const BackupPlaces& places) {
    const auto step = journal.steps[index];
    if (step.undone) return Back::Yes;
    if (!step.key.empty()) {
        if (!step.exported && !step.hadNone) return Back::Yes;   // not touched
        if (const auto back = PutKeyBack(journal, index, afterCut, places); back != Back::Yes) return back;
    } else if (FindPath(step.previous) != Presence::Missing) {
        if (!ClearTarget(journal, index)) return Back::No;
        Step(places);
        if (!Move(step.previous, step.target)) return Back::No;
        Step(places);
    } else if (step.hadNone && FindPath(step.fresh) == Presence::Missing) {
        if (!ClearTarget(journal, index)) return Back::No;
        Step(places);
    } else {
        return Back::Yes;   // not touched
    }
    // If it can't be written, doing it again changes nothing.
    std::error_code ignored;
    if (journal.Undone(index) && step.exported) fs::remove(step.previous, ignored);
    Step(places);
    return Back::Yes;
}

// Every step is tried, the last one first. No if something is not back.
Back PutAllBack(RestoreJournal& journal, bool afterCut, const BackupPlaces& places) {
    Back all = Back::Yes;
    for (size_t index = journal.steps.size(); index-- > 0;) {
        const auto back = PutBack(journal, index, afterCut, places);
        if (back == Back::No || all == Back::Yes) all = back;
    }
    return all;
}

void TellAside(const RestoreJournal& journal, std::vector<fs::path>& aside) {
    for (const auto& step : journal.steps) {
        for (const auto& path : step.aside) {
            if (FindPath(path) != Presence::Missing) aside.push_back(path);
        }
    }
}

// The exports of keys that were not touched in the end.
void DeleteExports(const RestoreJournal& journal) {
    std::error_code ignored;
    for (const auto& step : journal.steps) {
        if (!step.key.empty() && !step.exported) fs::remove(step.previous, ignored);
    }
}

// The copies of the backup, which were never in use.
bool DeleteCopies(const RestoreJournal& journal) {
    bool deleted = true;
    std::error_code ignored;
    for (const auto& step : journal.steps) {
        if (step.fresh.empty()) continue;
        fs::remove_all(Long(step.fresh), ignored);
        deleted = FindPath(step.fresh) == Presence::Missing && deleted;
    }
    return deleted;
}

// The data from before the restore that is not in its place.
std::vector<fs::path> PreviousData(const RestoreJournal& journal) {
    std::vector<fs::path> paths;
    for (const auto& step : journal.steps) {
        const bool touched = step.key.empty() || step.exported;
        if (touched && !step.undone && FindPath(step.previous) != Presence::Missing) paths.push_back(step.previous);
    }
    return paths;
}

fs::path JournalOf(const std::wstring& app, const BackupPlaces& places) {
    return places.journals / (app + L".txt");
}

bool IsOpen(const RestoreJournal& journal, const BackupPlaces& places) {
    return places.isOpen && places.isOpen(journal.appId);
}

std::wstring NotUndone(const RestoreJournal& journal, const BackupPlaces& places) {
    const auto previous = PreviousData(journal);
    // Everything is in its place: only the copies are left to delete.
    if (previous.empty()) return IsOpen(journal, places) ? L"appOpen" : L"restoreFailed";
    // One path per "|", which no path can have.
    std::wstring error = L"restoreNotUndone";
    for (const auto& path : previous) error += L"|" + path.wstring();
    return error;
}

void RestoreApp(const BackupApp& app, const Archive& archive, const BackupPlaces& places, const std::function<std::wstring(const BackupApp&)>& before,
                const std::function<void(const BackupApp&)>& after, RestoreResult& result) {
    const auto fail = [&](std::wstring error) { result.failed.push_back({app.name, std::move(error)}); };

    std::vector<RestoreStep> steps;
    if (!FindSteps(app, archive, places, steps)) return fail(L"restoreInvalid");
    if (steps.empty()) return;

    // Its last restore is still halfway: another one would mix them up. If that
    // is because the app is open, closing it is all it takes.
    if (const auto old = RestoreJournal::Open(JournalOf(app.name, places), places.roaming, places.local); old && !old->settled && !old->done) {
        return fail(IsOpen(*old, places) ? L"appOpen" : NotUndone(*old, places));
    }

    RestoreJournal journal;
    journal.app = app.name;
    journal.appId = app.appId;
    std::error_code copyError;
    fs::create_directories(places.journals, copyError);
    for (const auto& step : steps) {
        if (step.entry.place == Place::Registry) {
            const auto file = RestoreJournal::KeyFile(JournalOf(app.name, places), journal.steps.size());
            if (!fs::copy_file(step.source, file, fs::copy_options::overwrite_existing, copyError)) return fail(L"restoreFailed");
            journal.steps.push_back({{}, {}, DatedName(places.local / step.entry.name, kPreviousName, L".reg"), step.entry.name});
        } else {
            auto fresh = step.target;
            journal.steps.push_back({step.target, FreeName(fresh += kFreshName, L""), DatedName(step.target, kPreviousName, L""), {}});
        }
    }
    if (!journal.Create(JournalOf(app.name, places), places.roaming, places.local)) return fail(L"restoreFailed");
    Step(places);
    const auto giveUp = [&](std::wstring error) {
        DeleteExports(journal);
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
    // The keys are saved before anything is touched too: one that can't be
    // must not leave the folders to put back.
    for (const auto& step : journal.steps) {
        if (step.key.empty()) continue;
        const auto presence = places.registry->Find(step.key);
        if (presence == Presence::Missing) continue;
        if (auto problem = presence == Presence::Unknown ? L"registryExport" : ExportKey(step.key, step.previous, places); !problem.empty()) {
            giveUp(std::move(problem));
            if (after) after(app);
            return;
        }
        Step(places);
    }
    bool restored = journal.Begin();
    Step(places);
    for (size_t index = 0; restored && index < steps.size(); ++index) restored = Apply(journal, index, places);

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
    } else {
        const auto back = PutAllBack(journal, false, places);
        TellAside(journal, result.aside);
        if (back == Back::Yes) {
            giveUp(L"restoreFailed");
        } else {
            // The journal stays: the next start tries again.
            DeleteCopies(journal);
            DeleteExports(journal);
            fail(NotUndone(journal, places));
        }
    }
    if (after) after(app);
}

void RecoverRestore(RestoreJournal& journal, const BackupPlaces& places, InterruptedRestores& result) {
    const auto add = [&](std::vector<fs::path>& list) {
        const auto previous = PreviousData(journal);
        list.insert(list.end(), previous.begin(), previous.end());
        return !previous.empty();
    };
    // Nothing left to say once the user has moved or deleted them.
    const auto tell = [&](std::vector<fs::path>& list) {
        if (!add(list)) journal.Delete();
    };
    if (journal.done) return tell(result.finished);
    if (journal.settled) return tell(result.pending);
    if (journal.begun) {
        if (IsOpen(journal, places)) {
            add(result.pending);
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
                if (step.exported && !step.undone && places.registry->Find(step.key) == Presence::Missing) PutBack(journal, index, true, places);
            }
            TellAside(journal, result.aside);
            DeleteCopies(journal);
            DeleteExports(journal);
            journal.Settled();
            return tell(result.pending);
        }
        const auto isTouched = [](const JournalStep& step) {
            return !step.undone && (step.hadNone || step.exported || (!step.target.empty() && FindPath(step.previous) != Presence::Missing));
        };
        const bool touched = std::any_of(journal.steps.begin(), journal.steps.end(), isTouched);
        const auto back = PutAllBack(journal, true, places);
        TellAside(journal, result.aside);
        DeleteExports(journal);
        if (back == Back::No) {
            add(result.pending);
            DeleteCopies(journal);
            return;
        }
        const bool undone = std::any_of(journal.steps.begin(), journal.steps.end(), [](const JournalStep& step) { return step.undone; });
        if (touched && undone) result.undone.push_back(journal.app);
        if (back == Back::LeftNewer) {
            DeleteCopies(journal);
            journal.Settled();
            return tell(result.pending);
        }
    }
    DeleteExports(journal);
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
        const auto at = name.rfind(kPreviousName);
        if (at == std::wstring::npos || at == 0 || name.back() != L')' || isKnown(folder)) continue;
        const auto original = name.substr(0, at);
        if (FindPath(root / original) == Presence::Missing && std::find(originals.begin(), originals.end(), original) == originals.end()) originals.push_back(original);
    }
    for (const auto& original : originals) {
        std::vector<fs::path> previous;
        for (const auto& folder : folders) {
            if (StartsWith(folder.filename().wstring(), original + kPreviousName)) previous.push_back(folder);
        }
        // Without the copy that was going to take its place, the user or an
        // uninstaller may have deleted the folder on purpose.
        const bool cutOff = FindPath(root / (original + kFreshName)) != Presence::Missing;
        if (cutOff && previous.size() == 1 && Move(previous[0], root / original)) result.undone.push_back(original);
        else result.pending.insert(result.pending.end(), previous.begin(), previous.end());
    }
    for (const auto& folder : folders) {
        const auto name = folder.filename().wstring();
        if (name.find(kFreshName) != std::wstring::npos && !isKnown(folder)) result.leftovers.push_back(folder);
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

    const KeyValues& Values() const { return values_; }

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
                const auto line = RestOfLine();
                if (!IsAllowedKey(line)) return false;
                keyName_ = ToLower(line);
                values_[keyName_];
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
        const size_t name = at_;
        if (!Take(L"@") && !Quoted()) return false;
        const size_t data = at_;
        if (!Take(L"=") || !Data()) return false;
        std::wstring text(text_.substr(data, at_ - data));
        // Where the lines of a long list of bytes are cut says nothing.
        if (text.starts_with(L"=hex")) std::erase_if(text, [](wchar_t c) { return c == L'\\' || c == L'\r' || c == L'\n' || c == L' '; });
        values_[keyName_ + L"\n" + ToLower(text_.substr(name, data - name))] = std::move(text);
        return true;
    }

    bool Data() {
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
    std::wstring keyName_;
    KeyValues values_;
    size_t at_ = 0;
};

std::optional<KeyValues> ReadKeyValues(std::wstring_view content, std::wstring_view key) {
    RegFileReader reader(content, key);
    return reader.Accept() ? std::optional(reader.Values()) : std::nullopt;
}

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

    const auto leaveOut = [&](const std::wstring& app, const fs::path& folder, const std::wstring& why) {
        std::error_code ignored;
        fs::remove_all(Long(folder), ignored);
        result.failed.push_back({app, why});
    };
    const auto giveUp = [&](const wchar_t* why) {
        result.saved.clear();
        result.error = why;
        return result;
    };
    PlainNames names{{}, RoomIn(archive)};
    std::map<std::wstring, Contents> contents;
    // Each app is gathered apart and only joins the archive once complete.
    for (const auto& app : apps) {
        const auto folder = partial / std::to_wstring(result.saved.size() + result.failed.size());
        bool found = false;
        auto problem = CollectApp(app, folder, places, found);
        if (!found && problem.empty()) continue;
        Contents own;
        if (problem.empty() && !AddContents(folder, app.name, own)) problem = L"backupCopy";
        if (!problem.empty()) {
            leaveOut(app.name, folder, problem);
            continue;
        }
        size_t longest = 0;
        const bool named = UsePlainNames(folder, app.name.size(), names, longest);
        const auto length = named ? LongestPath(folder, app.name.size()) : std::nullopt;
        if (!length || *length > names.room || !Move(folder, archive / app.name)) {
            leaveOut(app.name, folder, L"backupFile");
            continue;
        }
        result.saved.push_back(app.name);
        contents[app.name] = std::move(own);
    }

    for (bool made = false; !made;) {
        if (result.saved.empty() && !result.failed.empty()) return giveUp(L"backupFailed");
        // Only the list of apps: better than nothing, but not than another backup.
        if (result.saved.empty() && (!anyInstalled || FindPath(zip) != RegistryStore::Presence::Missing)) return giveUp(L"nothingToBackup");
        // A backup without one of the apps must not take the place of one that may have it.
        if (!result.failed.empty() && FindPath(zip) != RegistryStore::Presence::Missing) return giveUp(L"backupIncomplete");
        Step(places);
        const auto damaged = MakeArchive(staging, names, contents);
        if (!damaged) return giveUp(L"backupFailed");
        made = damaged->empty();
        // Again without the ones that didn't come out as they went in.
        const auto before = contents.size();
        for (const auto saved = result.saved; const auto& app : saved) {
            if (!damaged->contains(ToLower(app))) continue;
            leaveOut(app, archive / app, L"backupFile");
            std::erase(result.saved, app);
            contents.erase(app);
        }
        // What is wrong is not of any of them, and would be there again.
        if (!made && contents.size() == before) return giveUp(L"backupFailed");
    }

    // First next to the final file, so taking its place is a rename.
    const auto finished = staging.Path() / L"backup.zip";
    auto unfinished = zip;
    unfinished = FreeName(unfinished.replace_extension() += L".partial", L".zip");
    const auto hash = Sha256File(finished);
    const bool copied = !hash.empty() && MoveFileExW(finished.c_str(), Long(unfinished).c_str(), MOVEFILE_COPY_ALLOWED | MOVEFILE_WRITE_THROUGH);
    if (!copied || Sha256File(Long(unfinished)) != hash ||
        !MoveFileExW(Long(unfinished).c_str(), Long(zip).c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        if (copied) fs::remove(Long(unfinished), error);
        return giveUp(L"backupFailed");
    }
    return result;
}

BackupContents InspectBackup(const fs::path& zip, const std::vector<BackupApp>& apps, const BackupPlaces& places) {
    BackupContents contents;
    const Staging staging(places.staging);
    Archive archive;
    if (!OpenBackup(zip, staging, archive)) {
        contents.error = L"notABackup";
        return contents;
    }
    contents.installed = ReadInstalledList(archive.folder / kInstalledList);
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
    if (GetFileAttributesExW((archive.folder / kMarker).c_str(), GetFileExInfoStandard, &marker)) {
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
        auto journal = RestoreJournal::Open(file, places.roaming, places.local);
        if (!journal) {
            // Another Vitool Box is in the middle of it: this is not the time.
            if (RestoreJournal::IsInUse(file)) return result;
            continue;
        }
        for (const auto& step : journal->steps) {
            known.push_back(step.fresh);
            known.push_back(step.previous);
        }
        RecoverRestore(*journal, places, result);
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
    Archive archive;
    if (!OpenBackup(zip, staging, archive)) {
        result.error = L"notABackup";
        return result;
    }
    result.installed = ReadInstalledList(archive.folder / kInstalledList);
    result.interrupted = RecoverRestores(places);
    for (const auto& app : apps) RestoreApp(app, archive, places, before, after, result);
    if (result.restored.empty() && result.failed.empty() && result.installed.empty()) result.error = L"nothingRestored";
    return result;
}

}  // namespace vitool
