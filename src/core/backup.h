// Backing up and restoring the settings of the apps to a .zip file. Each app
// lists its settings in vitool.json:
//   "%APPDATA%\Name", "%LOCALAPPDATA%\Name"  a folder
//   "HKCU\Software\Name"                     a registry key
// The archive is made and read with Windows' own tar.exe and reg.exe.
//
// Those folders can hold data that exists nowhere else (a password vault, a
// history), so neither side ever leaves it half done: a backup only replaces
// an older file once it is complete, and a restore moves the current data
// aside, keeps it, and puts it back if anything fails, even if Vitool Box is
// ended halfway (see restore_journal.h).
#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace vitool {

struct BackupApp {
    std::wstring name;      // folder inside the archive (the repository name)
    std::wstring appId;
    std::wstring exe;       // started again after a restore that closed it
    std::vector<std::wstring> entries;
};

// The keys under HKCU\Software. The tests use one in memory.
class RegistryStore {
public:
    enum class Presence { Missing, Present, Unknown };
    virtual ~RegistryStore() = default;
    virtual Presence Find(const std::wstring& name) = 0;
    virtual bool Export(const std::wstring& name, const std::filesystem::path& file) = 0;
    virtual bool Import(const std::filesystem::path& file) = 0;
    // The key and everything in it. A key that is not there counts as removed.
    virtual bool Remove(const std::wstring& name) = 0;
};

// Where the settings live. The tests use folders of their own.
struct BackupPlaces {
    std::filesystem::path roaming;
    std::filesystem::path local;
    std::filesystem::path staging;   // emptied on every use
    std::filesystem::path journals;  // one file per app being restored
    RegistryStore* registry = nullptr;
    // Whether the app is running: a restore cut off is not put back under it.
    std::function<bool(const std::wstring& appId)> isOpen;
    // For the tests: called after each change made to an app or its journal,
    // and before a backup is made of what was gathered.
    std::function<void()> onStep;
};
BackupPlaces UserPlaces();

// An app that was left out, and why (an error key for the UI).
struct AppProblem {
    std::wstring app;
    std::wstring error;
};

struct BackupResult {
    std::wstring error;               // empty on success, otherwise an error key for the UI
    std::vector<std::wstring> saved;
    std::vector<AppProblem> failed;   // apps with settings that could not be saved
};

struct BackupContents {
    std::wstring error;
    std::vector<std::wstring> apps;
    std::vector<std::wstring> withData;   // the ones that bring a folder, not just registry settings
    std::vector<std::wstring> installed;  // the AppIds the archive lists (none in older backups)
    long long madeAt = 0;                 // Unix time in milliseconds, 0 if unknown
};

// What became of the restores that were cut off.
struct InterruptedRestores {
    std::vector<std::wstring> undone;               // these apps have their data from before again
    std::vector<std::filesystem::path> finished;    // they had ended: the data from before, kept
    std::vector<std::filesystem::path> pending;     // the data from before of the ones to put back by hand
    std::vector<std::filesystem::path> aside;       // moved out of the way to put the data back
    std::vector<std::filesystem::path> leftovers;   // unfinished copies of a backup, of unknown origin
};

struct RestoreResult {
    std::wstring error;
    std::vector<std::wstring> restored;
    std::vector<AppProblem> failed;               // left as they were before the restore
    std::vector<std::filesystem::path> kept;      // the data from before the restore
    std::vector<std::filesystem::path> aside;     // written by an app during its restore, moved out of the way
    std::vector<std::wstring> installed;
    InterruptedRestores interrupted;              // found before starting
};

bool IsValidSettingsEntry(std::wstring_view entry);

// "name\tappId\texe\tentry\tentry\nname\t..." as sent by the UI. Apps or entries
// that are not valid are left out.
std::vector<BackupApp> ParseBackupSpec(std::wstring_view spec);

// Whether a .reg file is one as "reg export" writes them and only has the key
// and its subkeys. Anything reg.exe might read otherwise is refused.
bool RegFileOnlyTouches(std::wstring_view content, std::wstring_view key);

// installed: the AppIds of the apps installed now, kept in the archive so a
// restore on another PC can install them too. The file is only good, and only
// takes the place of an older one, once it has been opened again and everything
// in it is as it was.
BackupResult BackupSettings(const std::vector<BackupApp>& apps, const std::vector<std::wstring>& installed,
                            const std::filesystem::path& zip, const BackupPlaces& places);

// Which of the apps the archive has settings for. Changes nothing.
BackupContents InspectBackup(const std::filesystem::path& zip, const std::vector<BackupApp>& apps, const BackupPlaces& places);

// Puts back what a restore that was cut off left halfway, when there is no
// doubt about it, and says where the data is otherwise. Never deletes or
// overwrites anything but the copies the restore had made. For when Vitool
// Box starts; RestoreSettings does it too.
InterruptedRestores RecoverRestores(const BackupPlaces& places);

// before() runs right before an app's settings are replaced (to close it) and
// returns an error key if it is not safe to go on; after() runs once the app
// is done, restored or not, if before() returned none.
RestoreResult RestoreSettings(const std::filesystem::path& zip, const std::vector<BackupApp>& apps, const BackupPlaces& places,
                              const std::function<std::wstring(const BackupApp&)>& before,
                              const std::function<void(const BackupApp&)>& after);

}  // namespace vitool
