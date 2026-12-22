// Vitool Box's automated tests: a minimal runner without dependencies.
//
//   VitoolBoxTests.exe

#include "core/backup.h"
#include "core/download.h"
#include "core/executable_swap.h"
#include "core/json.h"
#include "core/packages.h"
#include "core/paths.h"
#include "core/processes.h"
#include "core/restore_journal.h"
#include "core/task_queue.h"
#include "core/text.h"
#include "core/ui_folder.h"

#include <windows.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace vitool;
namespace fs = std::filesystem;

namespace {

struct TestCase {
    const char* name;
    std::function<void()> run;
};

std::vector<TestCase>& Tests() {
    static std::vector<TestCase> tests;
    return tests;
}

struct Registrar {
    Registrar(const char* name, std::function<void()> run) { Tests().push_back({name, std::move(run)}); }
};

struct Failure {
    std::string message;
};

#define TEST(name) \
    void name(); \
    Registrar name##_registrar(#name, name); \
    void name()

#define CHECK(condition) \
    do { \
        if (!(condition)) throw Failure{std::string(#condition) + " (line " + std::to_string(__LINE__) + ")"}; \
    } while (false)

TEST(LaunchErrorsExplainSmartAppControl) {
    // A declined UAC prompt is never blamed on Smart App Control.
    CHECK(LaunchErrorKey(ERROR_CANCELLED, SmartAppControl::On) == L"noAdmin");
    CHECK(LaunchErrorKey(ERROR_SYSTEM_INTEGRITY_POLICY_VIOLATION, SmartAppControl::On) == L"smartAppControl");
    CHECK(LaunchErrorKey(ERROR_INVALID_IMAGE_HASH, SmartAppControl::On) == L"smartAppControl");
    CHECK(LaunchErrorKey(ERROR_ACCESS_DENIED, SmartAppControl::On) == L"smartAppControl");
    // Off, in evaluation or not on this Windows: another policy, or something else.
    CHECK(LaunchErrorKey(ERROR_SYSTEM_INTEGRITY_REPUTATION_UNFRIENDLY_FILE, SmartAppControl::Off) == L"appControl|4580");
    CHECK(LaunchErrorKey(ERROR_INVALID_IMAGE_HASH, SmartAppControl::Unknown) == L"appControl|577");
    CHECK(LaunchErrorKey(ERROR_ACCESS_DENIED, SmartAppControl::Evaluation) == L"installerStart|5");
    CHECK(LaunchErrorKey(ERROR_FILE_NOT_FOUND, SmartAppControl::Off) == L"installerStart|2");
}

TEST(JsonParsesFlatObjects) {
    const auto object = ParseFlatObject(R"( {"type": "install", "url":"https:\/\/x", "name":"caf\u00e9 \ud83d\ude00", "empty":""} )");
    CHECK(object.has_value());
    CHECK(object->at("type") == "install");
    CHECK(object->at("url") == "https://x");
    CHECK(object->at("name") == "caf\xC3\xA9 \xF0\x9F\x98\x80");
    CHECK(object->at("empty").empty());
    CHECK(ParseFlatObject("{}").has_value());
}

TEST(JsonRejectsOtherShapes) {
    CHECK(!ParseFlatObject("").has_value());
    CHECK(!ParseFlatObject(R"({"a":1})").has_value());
    CHECK(!ParseFlatObject(R"({"a":"b"} trailing)").has_value());
    CHECK(!ParseFlatObject(R"({"a":"unterminated)").has_value());
    CHECK(!ParseFlatObject(R"(["a"])").has_value());
}

TEST(JsonQuotesStrings) {
    CHECK(JsonQuote("plain") == "\"plain\"");
    CHECK(JsonQuote("a\"b\\c\nd") == "\"a\\\"b\\\\c\\nd\"");
    CHECK(JsonQuote(std::string("\x01", 1)) == "\"\\u0001\"");
    // Round trip.
    CHECK(ParseFlatObject("{\"k\":" + JsonQuote("tab\there \"q\"") + "}")->at("k") == "tab\there \"q\"");
}

TEST(AppIdsAreGuidsInBraces) {
    CHECK(IsValidAppId(L"{B3E5A1C7-2D84-4F6B-9A0E-7C1D5F38E462}"));
    CHECK(IsValidAppId(L"{b3e5a1c7-2d84-4f6b-9a0e-7c1d5f38e462}"));
    CHECK(!IsValidAppId(L"{{B3E5A1C7-2D84-4F6B-9A0E-7C1D5F38E462}"));
    CHECK(!IsValidAppId(L"B3E5A1C7-2D84-4F6B-9A0E-7C1D5F38E462"));
    CHECK(!IsValidAppId(L"{B3E5A1C7-2D84-4F6B-9A0E-7C1D5F38E46Z}"));
    CHECK(!IsValidAppId(L"{..\\..\\Run}"));
}

TEST(OnlyVitomDevReleaseAssetsAreDownloaded) {
    CHECK(IsAllowedDownloadUrl(L"https://github.com/VitomDev/Kodo-QR-Instant/releases/download/v1.0.0/KodoSetup.exe"));
    CHECK(!IsAllowedDownloadUrl(L"http://github.com/VitomDev/Kodo-QR-Instant/releases/download/v1.0.0/KodoSetup.exe"));
    CHECK(!IsAllowedDownloadUrl(L"https://github.com/Someone/Repo/releases/download/v1/Setup.exe"));
    CHECK(!IsAllowedDownloadUrl(L"https://github.com/VitomDev/Repo/archive/main.zip"));
    CHECK(!IsAllowedDownloadUrl(L"https://github.com/VitomDev//releases/download/v1/Setup.exe"));
    CHECK(!IsAllowedDownloadUrl(L"https://github.com/VitomDev/Repo/releases/download/../../x"));
    CHECK(!IsAllowedDownloadUrl(L"https://github.com.evil.example/VitomDev/Repo/releases/download/v1/Setup.exe"));
}

TEST(Sha256AndFileNamesAreValidated) {
    CHECK(IsValidSha256("4b78e2ac0a4cfca38c09343dc96fad0ec9c7e209dc7dd7fa144a606e81157db8"));
    CHECK(!IsValidSha256("4B78E2AC0A4CFCA38C09343DC96FAD0EC9C7E209DC7DD7FA144A606E81157DB8"));
    CHECK(!IsValidSha256("abc"));
    CHECK(IsSafeFileName(L"KodoSetup.exe"));
    CHECK(IsSafeFileName(L"MuraConverter-Setup-2.2.0.exe"));
    CHECK(!IsSafeFileName(L"..\\evil.exe"));
    CHECK(!IsSafeFileName(L"sub/evil.exe"));
    CHECK(!IsSafeFileName(L"C:evil.exe"));
    CHECK(!IsSafeFileName(L""));
    CHECK(!IsSafeFileName(L"trailing."));
}

TEST(UninstallerIsFoundInTheCommand) {
    CHECK(UninstallerFromCommand(L"\"C:\\Program Files\\Kodo\\unins000.exe\"") == fs::path(L"C:\\Program Files\\Kodo\\unins000.exe"));
    CHECK(UninstallerFromCommand(L"\"C:\\A B\\unins000.exe\" /x") == fs::path(L"C:\\A B\\unins000.exe"));
    CHECK(UninstallerFromCommand(L"C:\\Apps\\unins000.exe /SILENT") == fs::path(L"C:\\Apps\\unins000.exe"));
    CHECK(UninstallerFromCommand(L"").empty());
    CHECK(UninstallerFromCommand(L"\"unterminated").empty());
}

TEST(UnknownAppsAreNotInstalled) {
    CHECK(!FindInstalled(L"{00000000-0000-0000-0000-000000000000}").has_value());
    CHECK(!FindInstalled(L"not an id").has_value());
}

TEST(Sha256OfAFile) {
    const auto file = fs::temp_directory_path() / L"vitoolbox-test-sha.txt";
    std::ofstream(file, std::ios::binary) << "abc";
    CHECK(Sha256File(file) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    fs::remove(file);
    CHECK(Sha256File(file).empty());
}

TEST(CheckedInstallersCannotBeSwapped) {
    const auto folder = fs::temp_directory_path() / (L"vitoolbox-test-setup-" + std::to_wstring(GetCurrentProcessId()));
    const auto file = folder / L"Setup.exe";
    const char* sha = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
    fs::create_directories(folder);
    std::ofstream(file, std::ios::binary) << "abc";
    {
        VerifiedSetup setup;
        CHECK(LockAndVerify(file, sha, setup).empty() && setup.file == file);
        const auto other = folder / L"other.exe";
        std::ofstream(other, std::ios::binary) << "evil";
        CHECK(!std::ofstream(file, std::ios::binary | std::ios::app));
        CHECK(!DeleteFileW(file.c_str()));
        CHECK(!MoveFileExW(other.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING));
        CHECK(!MoveFileExW(folder.c_str(), (folder.wstring() + L"-moved").c_str(), 0));
        CHECK(Sha256File(file) == sha);
        fs::remove(other);
    }
    // Done with it: the file and its folder are gone.
    CHECK(!fs::exists(folder));

    fs::create_directories(folder);
    std::ofstream(file, std::ios::binary) << "abd";
    VerifiedSetup setup;
    CHECK(LockAndVerify(file, sha, setup) == L"checksum" && !setup.lock);
    fs::remove_all(folder);
}

TEST(InstallRejectsBadReleaseData) {
    const auto id = L"{00000000-0000-0000-0000-000000000000}";
    const std::string sha(64, 'a');
    CHECK(!InstallApp(id, L"https://example.com/Setup.exe", sha, L"Setup.exe", nullptr).empty());
    CHECK(!InstallApp(id, L"https://github.com/VitomDev/R/releases/download/v1/Setup.exe", "bad", L"Setup.exe", nullptr).empty());
    CHECK(!InstallApp(id, L"https://github.com/VitomDev/R/releases/download/v1/Setup.zip", sha, L"Setup.zip", nullptr).empty());
}

TEST(SettingsEntriesStayInTheirPlace) {
    CHECK(IsValidSettingsEntry(L"%APPDATA%\\MuraConverter"));
    CHECK(IsValidSettingsEntry(L"%LOCALAPPDATA%\\Kodo QR Instant"));
    CHECK(IsValidSettingsEntry(L"HKCU\\Software\\Vela System Monitor"));
    CHECK(!IsValidSettingsEntry(L"%APPDATA%\\..\\Startup"));
    CHECK(!IsValidSettingsEntry(L"%APPDATA%\\Microsoft\\Windows"));
    CHECK(!IsValidSettingsEntry(L"HKCU\\Software\\Microsoft\\Windows\\CurrentVersion\\Run"));
    CHECK(!IsValidSettingsEntry(L"HKLM\\Software\\Vela"));
    CHECK(!IsValidSettingsEntry(L"C:\\Windows"));
}

TEST(BackupSpecIsParsed) {
    const auto apps = ParseBackupSpec(L"Vela\t{9E3B6A14-2C7D-4F58-B1A9-6D0E8F2C4B37}\tVela.exe\tHKCU\\Software\\Vela System Monitor\t%APPDATA%\\..\n"
                                      L"..\\bad\t{9E3B6A14-2C7D-4F58-B1A9-6D0E8F2C4B37}\tx.exe\t%APPDATA%\\X\n"
                                      L"NoEntries\t{9E3B6A14-2C7D-4F58-B1A9-6D0E8F2C4B37}\tx.exe");
    CHECK(apps.size() == 1);
    CHECK(apps[0].name == L"Vela");
    CHECK(apps[0].exe == L"Vela.exe");
    CHECK(apps[0].entries.size() == 1);
}

TEST(TheQueueRunsTasksInOrderAndOnce) {
    TaskQueue queue;
    queue.Run();   // a forged message: nothing waits
    std::string order;
    std::thread([&] {
        queue.Push([&] { order += 'a'; });
        queue.Push([&] {
            order += 'b';
            queue.Push([&] { order += 'c'; });
        });
    }).join();
    queue.Run();
    queue.Run();
    CHECK(order == "abc");
}

const std::wstring kHeader = L"Windows Registry Editor Version 5.00\r\n\r\n";
const std::wstring kVault = L"HKEY_CURRENT_USER\\Software\\Vault";
const std::wstring kRun = L"[HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Run]";

TEST(GenuineRegistryExportsPass) {
    // As reg.exe writes them.
    CHECK(RegFileOnlyTouches(kHeader + L"[HKEY_CURRENT_USER\\Software\\Vault]\r\n\r\n", kVault));
    CHECK(RegFileOnlyTouches(kHeader +
        L"[HKEY_CURRENT_USER\\Software\\Vault]\r\n"
        L"@=\"default\"\r\n"
        L"\"Dword\"=dword:0000ff01\r\n"
        L"\"Path\"=\"C:\\\\Users\\\\x\\\\a.txt\"\r\n"
        L"\"Quote \\\"and\\\" [bracket]\"=\"say \\\"hi\\\" [HKEY_LOCAL_MACHINE\\\\x] ; = \\\\\"\r\n"
        L"\"Empty\"=\"\"\r\n"
        L"\"Lines\"=\"first\r\nsecond [x]\r\n\r\nlast\"\r\n"
        L"\"Unicode \u00f1 \u65e5\"=\"\u65e5\u672c \u20ac\"\r\n"
        L"\"None\"=hex(0):\r\n"
        L"\"NoBytes\"=hex:\r\n"
        L"\"Expand\"=hex(2):25,00,41,00,00,00\r\n"
        L"\"Long name that leaves no room for bytes in the first line of the value\"=hex:\\\r\n  01,02\r\n"
        L"\"Bytes\"=hex:37,37,32,30,31,36,37,38,30,39,33,36,\\\r\n  37,39,31,39,\\\r\n  39,00\r\n"
        L"\"Qword\"=hex(b):01,00,00,00,00,00,00,00\r\n"
        L"\r\n"
        L"[HKEY_CURRENT_USER\\Software\\Vault\\Sub [1]]\r\n"
        L"\"A\"=dword:00000001\r\n\r\n", kVault));
    CHECK(RegFileOnlyTouches(kHeader + L"[HKEY_CURRENT_USER\\SOFTWARE\\vault]\r\n", kVault));
}

TEST(HostileRegistryFilesAreRefused) {
    const auto good = kHeader + L"[HKEY_CURRENT_USER\\Software\\Vault]\r\n\"a\"=\"b\"\r\n";
    CHECK(RegFileOnlyTouches(good, kVault));
    CHECK(!RegFileOnlyTouches(good + kRun + L"\r\n", kVault));
    // What can come before a key, and what can end the line before it.
    for (const wchar_t* before : {L"\t", L" ", L"\u00a0", L"\v", L"\f", L"\ufeff", L"\u3000", L"\x01", L"\t \t", L"\r", L"\r\r", L"\n\t"}) {
        CHECK(!RegFileOnlyTouches(good + before + kRun + L"\r\n", kVault));
        CHECK(!RegFileOnlyTouches(good + L";c" + L"\r" + before + kRun + L"\r\n", kVault));
    }
    for (const wchar_t* line : {L";c\r", L";c\n", L";c\v", L";c\f", L";c\u0085", L";c\u2028", L";c\u2029", L";c\\\r\n", L"\"x\"=hex:01,\\\r\n", L"\"x\"=\"y\r\n",
                                L"\"x\"=\"y\\\r\n", L"\"x\"=dword:00000001\r", L"\"x\"=\"y\"\r"}) {
        CHECK(!RegFileOnlyTouches(good + line + kRun + L"\r\n\"z\"=\"w\"\r\n", kVault));
    }
    CHECK(!RegFileOnlyTouches(good + std::wstring(L";c\0", 3) + kRun + L"\r\n", kVault));
    // Neither of these is something reg.exe exports.
    for (const wchar_t* line : {L"garbage", L"\"x\"", L"\"x\"=", L"\"x\"=-", L"\"x\"=\"y\"z", L"\"x\"=\"y", L"\"x\"=dword:", L"\"x\"=dword:123456789", L"\"x\"=dword:0z",
                                L"\"x\"=hex:1", L"\"x\"=hex:01 02", L"\"x\"=hex:01,\\", L"\"x\"=hex(:01", L"\"x\"=\"\\n\"", L" \"x\"=\"y\"", L"x=\"y\"",
                                L"[-HKEY_CURRENT_USER\\Software\\Vault]", L"[HKEY_CURRENT_USER\\Software\\Vault", L"[HKEY_CURRENT_USER\\Software\\Vault] x",
                                L"[HKEY_CURRENT_USER\\Software\\Vault Evil]", L"[HKEY_CURRENT_USER\\Software]", L"[HKCU\\Software\\Vault]"}) {
        CHECK(!RegFileOnlyTouches(good + line + L"\r\n", kVault));
    }
    CHECK(!RegFileOnlyTouches(L"", kVault));
    CHECK(!RegFileOnlyTouches(L"REGEDIT4\r\n\r\n[HKEY_CURRENT_USER\\Software\\Vault]\r\n", kVault));
    CHECK(!RegFileOnlyTouches(L"[HKEY_CURRENT_USER\\Software\\Vault]\r\n", kVault));
    CHECK(!RegFileOnlyTouches(kHeader + L"\"a\"=\"b\"\r\n", kVault));
    CHECK(!RegFileOnlyTouches(L"Windows Registry Editor Version 5.00 \r\n" + kRun, kVault));
}

// The registry, in memory: an exported key is a .reg file with one value.
class FakeRegistry : public RegistryStore {
public:
    std::map<std::wstring, std::string> keys;
    bool failImport = false;       // every import fails...
    bool failFirstImport = false;  // ...or only the next one
    bool failExport = false;

    Presence Find(const std::wstring& name) override { return keys.count(name) ? Presence::Present : Presence::Missing; }
    bool Export(const std::wstring& name, const fs::path& file) override {
        if (failExport) return false;
        std::ofstream(file, std::ios::binary) << "Windows Registry Editor Version 5.00\r\n\r\n[HKEY_CURRENT_USER\\Software\\" << WideToUtf8(name)
                                              << "]\r\n\"Value\"=\"" << keys.at(name) << "\"\r\n";
        return true;
    }
    std::function<void()> onImport;

    bool Import(const fs::path& file) override {
        if (onImport) onImport();
        if (failImport || failFirstImport) {
            failFirstImport = false;
            return false;
        }
        std::ifstream input(file, std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
        const std::string root = "[HKEY_CURRENT_USER\\Software\\";
        const auto name = text.find(root) + root.size();
        const auto value = text.find("\"Value\"=\"") + 9;
        keys[Utf8ToWide(text.substr(name, text.find(']', name) - name))] = text.substr(value, text.find('"', value) - value);
        return true;
    }
    bool Remove(const std::wstring& name) override {
        keys.erase(name);
        return true;
    }
};

void WriteFile(const fs::path& file, const std::string& text) {
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << text;
}

std::string ReadFile(const fs::path& file) {
    std::ifstream input(file, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
}

// Keeps a file open with nothing shared, as an app that is using it.
class LockedFile {
public:
    explicit LockedFile(const fs::path& file) : handle_(CreateFileW(file.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr)) {}
    ~LockedFile() { Close(); }
    LockedFile(const LockedFile&) = delete;
    LockedFile& operator=(const LockedFile&) = delete;
    void Close() {
        if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
        handle_ = INVALID_HANDLE_VALUE;
    }

private:
    HANDLE handle_;
};

// An app folder with the given UI folders, each with a file that says which.
struct AppFolder {
    fs::path path = fs::temp_directory_path() / (L"vitoolbox-swap-test-" + std::to_wstring(GetCurrentProcessId()));
    AppFolder(std::initializer_list<const char*> folders) {
        fs::remove_all(path);
        fs::create_directories(path);
        for (const auto* folder : folders) WriteFile(path / folder / "app.js", folder);
    }
    ~AppFolder() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
    std::string Ui() { return ReadFile(path / L"ui" / L"app.js"); }
};

// Backups and restores on folders of their own, with nothing of the user's PC:
// "Vault" has a folder and a key, "Notes" a folder and "Meter" only a key.
struct BackupSandbox {
    fs::path root = fs::temp_directory_path() / (L"vitoolbox-backup-test-" + std::to_wstring(GetCurrentProcessId()));
    FakeRegistry registry;
    BackupPlaces places{root / L"Roaming", root / L"Local", root / L"staging", root / L"journals", &registry, nullptr, nullptr};
    fs::path zip = root / L"backup.zip";
    fs::path vault = places.local / L"Vault";
    fs::path notes = places.roaming / L"Notes";
    std::vector<BackupApp> apps{
        {L"Vault-App", L"{00000000-0000-0000-0000-000000000001}", L"", {L"%LOCALAPPDATA%\\Vault", L"HKCU\\Software\\Vault"}},
        {L"Notes-App", L"{00000000-0000-0000-0000-000000000002}", L"", {L"%APPDATA%\\Notes"}},
        {L"Meter-App", L"{00000000-0000-0000-0000-000000000003}", L"", {L"HKCU\\Software\\Meter"}},
    };

    BackupSandbox() {
        fs::remove_all(root);
        fs::create_directories(places.roaming);
        fs::create_directories(places.local);
        Write("old");
    }
    ~BackupSandbox() {
        std::error_code ignored;
        fs::remove_all(root, ignored);
    }

    void Write(const std::string& text) {
        WriteFile(vault / L"vault.dat", text);
        WriteFile(vault / L"sub" / L"extra.dat", text);
        WriteFile(notes / L"caf\u00e9.txt", text);
        registry.keys[L"Vault"] = text;
        registry.keys[L"Meter"] = text;
    }
    bool VaultIs(const std::string& text) {
        return ReadFile(vault / L"vault.dat") == text && ReadFile(vault / L"sub" / L"extra.dat") == text && registry.keys[L"Vault"] == text;
    }
    bool NotesAre(const std::string& text) { return ReadFile(notes / L"caf\u00e9.txt") == text; }
    // Entries in Roaming and Local: 2 when nothing was left over.
    size_t Folders() {
        return std::distance(fs::directory_iterator(places.roaming), {}) + std::distance(fs::directory_iterator(places.local), {});
    }
    // What was moved out of the way to put the data back.
    size_t Asides() {
        size_t count = 0;
        for (const auto& folder : {places.roaming, places.local}) {
            for (const auto& entry : fs::directory_iterator(folder)) count += entry.path().wstring().find(L" (interrupted restore ") != std::wstring::npos ? 1 : 0;
        }
        return count;
    }
    BackupResult Backup() { return BackupSettings(apps, {}, zip, places); }
    RestoreResult Restore() { return RestoreSettings(zip, apps, places, nullptr, nullptr); }
};

using Names = std::vector<std::wstring>;

TEST(SettingsBackupRoundTrip) {
    BackupSandbox box;
    const Names installed{L"{9E3B6A14-2C7D-4F58-B1A9-6D0E8F2C4B37}", L"not an AppId", L"{11111111-2222-3333-4444-555555555555}"};
    const auto saved = BackupSettings(box.apps, installed, box.zip, box.places);
    CHECK(saved.error.empty() && saved.failed.empty());
    CHECK((saved.saved == Names{L"Vault-App", L"Notes-App", L"Meter-App"}));

    const auto contents = InspectBackup(box.zip, box.apps, box.places);
    CHECK(contents.error.empty() && contents.apps == saved.saved);
    CHECK((contents.withData == Names{L"Vault-App", L"Notes-App"}));
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    const long long nowMs = static_cast<long long>(ULARGE_INTEGER{{now.dwLowDateTime, now.dwHighDateTime}}.QuadPart / 10000) - 11644473600000LL;
    CHECK(contents.madeAt > nowMs - 60000 && contents.madeAt < nowMs + 60000);
    CHECK(box.VaultIs("old") && box.Folders() == 2);

    box.Write("new");
    WriteFile(box.vault / L"added later.dat", "x");
    int before = 0, after = 0;
    const auto result = RestoreSettings(box.zip, box.apps, box.places, [&](const BackupApp&) { ++before; return std::wstring(); }, [&](const BackupApp&) { ++after; });
    CHECK(result.error.empty() && result.failed.empty() && result.restored == saved.saved);
    CHECK(before == 3 && after == 3);
    CHECK(box.VaultIs("old") && box.NotesAre("old") && box.registry.keys[L"Meter"] == "old");
    CHECK(!fs::exists(box.vault / L"added later.dat"));
    CHECK(result.installed.size() == 2 && result.installed[0] == installed[0] && result.installed[1] == installed[2]);

    // The data from before is kept: the vault's folder and key, and the notes.
    CHECK(result.kept.size() == 3 && box.Folders() == 5);
    CHECK(ReadFile(result.kept[0] / L"vault.dat") == "new" && fs::exists(result.kept[0] / L"added later.dat"));
    CHECK(ReadFile(result.kept[1]).find("\"new\"") != std::string::npos);
    CHECK(ReadFile(result.kept[2] / L"caf\u00e9.txt") == "new");
    CHECK(fs::is_empty(box.places.staging));

    CHECK(FolderSize(box.vault) == 6);
    CHECK(FolderSize(box.root / L"missing") == 0);
}

TEST(RestoreOnANewPcKeepsNothingAside) {
    BackupSandbox box;
    CHECK(box.Backup().error.empty());
    fs::remove_all(box.vault);
    fs::remove_all(box.notes);
    box.registry.keys.clear();
    const auto result = box.Restore();
    CHECK(result.restored.size() == 3 && result.failed.empty() && result.kept.empty());
    CHECK(box.VaultIs("old") && box.NotesAre("old") && box.Folders() == 2);
}

TEST(BackupsThatAreNotOurs) {
    BackupSandbox box;
    WriteFile(box.root / L"other.zip", "not a zip");
    CHECK(RestoreSettings(box.root / L"other.zip", box.apps, box.places, nullptr, nullptr).error == L"notABackup");
    CHECK(InspectBackup(box.root / L"other.zip", box.apps, box.places).error == L"notABackup");
    CHECK(box.VaultIs("old") && box.Folders() == 2);
}

// Windows' tar.exe, as versions up to 1.4.1 used it.
bool Tar(const std::wstring& arguments) {
    return _wsystem((L"%SystemRoot%\\System32\\tar.exe " + arguments).c_str()) == 0;
}
bool Zip(const fs::path& zip, const fs::path& folder) {
    return Tar(L"-a -c -f \"" + zip.wstring() + L"\" -C \"" + folder.wstring() + L"\" .");
}
bool Unzip(const fs::path& zip, const fs::path& folder) {
    fs::create_directories(folder);
    return Tar(L"-x -f \"" + zip.wstring() + L"\" -C \"" + folder.wstring() + L"\"");
}

TEST(FilesWithAnyNameAreBackedUp) {
    BackupSandbox box;
    // The names of another language, an emoji, folders, and two that look like
    // the ones used in the archive.
    const std::vector<fs::path> files{L"\u65e5\u672c\u8a9e.txt", L"\U0001F600.dat", L"\u0416\u03b1 \u00e9.txt", fs::path(L"\u65e5\u8a18") / L"\u4e00.txt",
                                      fs::path(L"\u65e5\u8a18") / L"plain.txt", L"~v1", fs::path(L"~v2") / L"\u65e5\u672c\u8a9e.txt"};
    const auto check = [&](const fs::path& folder, const std::string& text) {
        return std::all_of(files.begin(), files.end(), [&](const fs::path& file) { return ReadFile(folder / file) == text; });
    };
    for (const auto& file : files) WriteFile(box.vault / file, "old");
    const auto saved = box.Backup();
    CHECK(saved.error.empty() && saved.failed.empty() && saved.saved.size() == 3);
    CHECK(check(box.vault, "old"));
    for (const auto& file : files) WriteFile(box.vault / file, "new");
    const auto result = box.Restore();
    CHECK(result.restored.size() == 3 && check(box.vault, "old") && check(result.kept[0], "new"));
    CHECK(FolderSize(box.vault) == FolderSize(result.kept[0]) && fs::is_empty(box.places.staging));

    // Nor does the place of the backup, or of the user's folders, matter.
    const auto other = box.root / L"\u65e5\u672c \u0416";
    fs::create_directories(other);
    box.zip = other / L"\u8a2d\u5b9a.zip";
    box.places.staging = other / L"staging";
    CHECK(box.Backup().error.empty() && box.Restore().restored.size() == 3 && check(box.vault, "old"));
}

TEST(NamesInAnArchiveStayInTheirFolder) {
    BackupSandbox box;
    const auto archive = box.root / L"made up";
    WriteFile(archive / L"vitool-backup.txt", "x");
    WriteFile(archive / L"Notes-App" / L"APPDATA" / L"Notes" / L"~v1", "evil");
    WriteFile(archive / L"Vault-App" / L"LOCALAPPDATA" / L"Vault" / L"~v2", "good");
    for (const char* name : {"..\\..\\x", "../x", "C:x", "..", ".. ", ". .", "...", ""}) {
        WriteFile(archive / L"file-names.txt", std::string("1\t") + name + "\n2\tvault.dat\n");
        fs::remove(box.zip);
        CHECK(Zip(box.zip, archive));
        const auto result = box.Restore();
        CHECK(result.failed.size() == 1 && result.failed[0].app == L"Notes-App" && result.failed[0].error == L"restoreInvalid" && box.NotesAre("old"));
        CHECK((result.restored == Names{L"Vault-App"}) && ReadFile(box.vault / L"vault.dat") == "good");
    }
}

// Any path, however long.
fs::path Long(const fs::path& path) {
    return L"\\\\?\\" + path.wstring();
}

TEST(LongPathsAreBackedUp) {
    BackupSandbox box;
    const std::wstring letters(49, L'd'), accents(49, L'\u00f1'), japanese(49, L'\u65e5');
    const std::vector<fs::path> files{
        std::wstring(240 - box.vault.wstring().size(), L'\u00f1'),   // just within what Windows takes without asking
        std::wstring(240 - box.vault.wstring().size(), L'f'),
        fs::path(letters) / letters / letters / letters / letters / letters / L"plain.txt",
        fs::path(accents) / letters / accents / letters / japanese / L"\u65e5.txt",
        std::wstring(250, L'x'),
    };
    const auto write = [&](const std::string& text) {
        for (const auto& file : files) {
            auto folder = Long(box.vault);
            for (const auto& part : file.parent_path()) CreateDirectoryW((folder /= part).c_str(), nullptr);
            std::ofstream(Long(box.vault / file), std::ios::binary) << text;
        }
    };
    const auto are = [&](const fs::path& folder, const std::string& text) {
        return std::all_of(files.begin(), files.end(), [&](const fs::path& file) { return ReadFile(Long(folder / file)) == text; });
    };
    write("old");
    CHECK(are(box.vault, "old"));
    const auto saved = box.Backup();
    CHECK(saved.error.empty() && saved.failed.empty() && saved.saved.size() == 3);
    CHECK((InspectBackup(box.zip, box.apps, box.places).apps == saved.saved));
    write("new");
    const auto result = box.Restore();
    CHECK(result.restored.size() == 3 && result.failed.empty() && are(box.vault, "old") && are(result.kept[0], "new"));

    // tar.exe never sees a path it may not be able to write.
    CHECK(Unzip(box.zip, box.root / L"x"));
    for (const auto& entry : fs::recursive_directory_iterator(box.root / L"x")) CHECK(entry.path().wstring().size() < 259);
    std::error_code ignored;
    fs::remove_all(Long(box.root), ignored);
}

TEST(OlderVersionsReadTheNamesTheyCould) {
    BackupSandbox box;
    // Whatever the language of Windows, its own letters.
    const bool western = GetACP() == 1252;
    WriteFile(box.vault / L"contrase\u00f1as" / L"\u00fc.txt", "x");
    WriteFile(box.vault / L"\u20ac \u017e.txt", "x");
    WriteFile(box.vault / L"e\u0301.txt", "x");
    WriteFile(box.vault / L"\u0142.txt", "x");
    CHECK(box.Backup().failed.empty());
    CHECK(Unzip(box.zip, box.root / L"x"));
    const auto vault = box.root / L"x" / L"Vault-App" / L"LOCALAPPDATA" / L"Vault";
    CHECK(fs::exists(vault / L"vault.dat"));
    CHECK(!western || (fs::exists(vault / L"contrase\u00f1as" / L"\u00fc.txt") && fs::exists(vault / L"\u20ac \u017e.txt")));
    CHECK(!western || (!fs::exists(vault / L"\u0142.txt") && !fs::exists(vault / L"l.txt")));
    CHECK(ReadFile(box.root / L"x" / L"file-names.txt").find(WideToUtf8(L"\te\u0301.txt\n")) != std::string::npos);
    CHECK(box.Restore().restored.size() == 3 && ReadFile(box.vault / L"e\u0301.txt") == "x");
}

TEST(WhatIsWrongWithAnAppStaysWithIt) {
    BackupSandbox box;
    CHECK(box.Backup().error.empty());
    const auto archive = box.root / L"x";
    CHECK(Unzip(box.zip, archive));
    const auto file = archive / L"Vault-App" / L"LOCALAPPDATA" / L"Vault" / L"vault.dat";
    const auto check = [&] {
        fs::remove(box.zip);
        CHECK(Zip(box.zip, archive));
        box.Write("new");
        CHECK(InspectBackup(box.zip, box.apps, box.places).apps.size() == 3);
        const auto result = box.Restore();
        CHECK(result.failed.size() == 1 && result.failed[0].app == L"Vault-App" && result.failed[0].error == L"restoreInvalid" && box.VaultIs("new"));
        CHECK((result.restored == Names{L"Notes-App", L"Meter-App"}) && box.NotesAre("old"));
        for (const auto& path : result.kept) fs::remove_all(path);
    };
    WriteFile(file, "bad");
    check();
    fs::remove(file);
    check();
    fs::remove_all(archive / L"Vault-App");
    check();
}

TEST(TheListOfAnArchiveOnlyNamesWhatIsInIt) {
    BackupSandbox box;
    CHECK(box.Backup().error.empty());
    const auto archive = box.root / L"x";
    CHECK(Unzip(box.zip, archive));
    const auto list = ReadFile(archive / L"file-list.txt");
    const auto count = std::strtoull(list.c_str(), nullptr, 10);
    const auto outside = box.root / L"outside";
    WriteFile(outside / L"a.txt", "x");
    const auto text = [](const fs::path& path) { return WideToUtf8(path.wstring()); };
    auto slashes = text(outside);
    std::replace(slashes.begin(), slashes.end(), '\\', '/');
    const std::string file = "2d711642b726b04401627ca9fbac32f5c8530fb1903cc4db02258717921a4881";   // of "x"
    const auto refused = [&](const std::string& what, const std::string& path) {
        WriteFile(archive / L"file-list.txt", std::to_string(count + 1) + list.substr(list.find('\n')) + what + "\t" + path + "\n");
        fs::remove(box.zip);
        CHECK(Zip(box.zip, archive));
        CHECK(InspectBackup(box.zip, box.apps, box.places).error == L"notABackup");
        CHECK(box.Restore().error == L"notABackup" && box.VaultIs("old") && box.Folders() == 2);
    };
    // Nothing is behind that server: the name can't exist, and is not looked up.
    for (const std::string& path : {
             text(outside), slashes, std::string("C:"), std::string("C:\\"), std::string("C:x"), std::string("C:/"), std::string("\\"), std::string("/"),
             std::string("//vitool-box-test.invalid/share"), std::string("\\\\vitool-box-test.invalid\\share"), std::string("/\\vitool-box-test.invalid/share"),
             std::string("\\\\?\\C:\\"), std::string("\\\\.\\pipe"), std::string(".."), std::string("../outside"), std::string("..\\outside"),
             std::string("App\\..\\..\\outside"), std::string("App/../../outside"), std::string("App\\../..\\outside"), std::string("App\\.. \\x"),
             std::string("."), std::string(""), std::string("App\\"), std::string("App\\\\x"), std::string("App."), std::string("App\\a:b")}) {
        refused("folder", path);
        refused(file, path);
    }
    refused("..", "App\\x");
    refused("", "App\\x");
    // As it was, it is good.
    WriteFile(archive / L"file-list.txt", list);
    fs::remove(box.zip);
    CHECK(Zip(box.zip, archive) && box.Restore().restored.size() == 3);
}

TEST(ABackupIsCheckedBeforeItIsGood) {
    BackupSandbox box;
    CHECK(box.Backup().error.empty());
    const auto old = ReadFile(box.zip);
    // Half of a character can't be written in the archive: that app is named.
    WriteFile(box.notes / L"\xD83D.txt", "x");
    auto saved = box.Backup();
    CHECK(saved.error == L"backupIncomplete" && saved.failed.size() == 1 && saved.failed[0].app == L"Notes-App" && saved.failed[0].error == L"backupFile");
    CHECK(ReadFile(box.zip) == old);
    fs::remove(box.zip);
    saved = box.Backup();
    CHECK(saved.error.empty() && saved.failed.size() == 1 && (saved.saved == Names{L"Vault-App", L"Meter-App"}));
    CHECK((InspectBackup(box.zip, box.apps, box.places).apps == saved.saved));
    fs::remove(box.notes / L"\xD83D.txt");

    // The one that doesn't come out as it went in is left out, and so is the
    // one tar.exe can't read.
    const auto notes = box.places.staging / L"1" / L"archive" / L"Notes-App" / L"APPDATA" / L"Notes" / L"caf\u00e9.txt";
    int times = 0;
    box.places.onStep = [&] { if (++times == 1) WriteFile(notes, "bad"); };
    fs::remove(box.zip);
    saved = box.Backup();
    CHECK(times == 2 && saved.error.empty() && saved.failed.size() == 1 && saved.failed[0].app == L"Notes-App" && saved.saved.size() == 2);
    std::optional<LockedFile> lock;
    box.places.onStep = [&] { if (++times == 3) lock.emplace(notes); else lock.reset(); };
    fs::remove(box.zip);
    saved = box.Backup();
    lock.reset();
    CHECK(times == 4 && saved.error == L"backupFailed" && saved.failed.size() == 1 && saved.failed[0].app == L"Notes-App" && !fs::exists(box.zip));
}

TEST(BackupsOfOlderVersionsAreRestored) {
    // Made by tar.exe with the names as they are, and no list of them.
    BackupSandbox box;
    const auto archive = box.root / L"older";
    WriteFile(archive / L"vitool-backup.txt", "x");
    WriteFile(archive / L"Notes-App" / L"APPDATA" / L"Notes" / L"caf\u00e9.txt", "older");
    CHECK(Zip(box.zip, archive));
    CHECK((box.Restore().restored == Names{L"Notes-App"}) && box.NotesAre("older"));
}

TEST(BackupOfOnlyTheInstalledList) {
    BackupSandbox box;
    fs::remove_all(box.vault);
    fs::remove_all(box.notes);
    box.registry.keys.clear();
    CHECK(box.Backup().error == L"nothingToBackup" && !fs::exists(box.zip));
    const auto saved = BackupSettings(box.apps, {L"{11111111-2222-3333-4444-555555555555}"}, box.zip, box.places);
    CHECK(saved.error.empty() && saved.saved.empty());
    CHECK(InspectBackup(box.zip, box.apps, box.places).apps.empty());
    const auto result = box.Restore();
    CHECK(result.error.empty() && result.restored.empty() && result.installed.size() == 1);

    // It never takes the place of a file that is there.
    WriteFile(box.zip, "a good backup");
    CHECK(BackupSettings(box.apps, {L"{11111111-2222-3333-4444-555555555555}"}, box.zip, box.places).error == L"nothingToBackup");
    CHECK(ReadFile(box.zip) == "a good backup");
}

TEST(RestoreWithALockedFileChangesNothing) {
    BackupSandbox box;
    CHECK(box.Backup().error.empty());
    box.Write("new");
    LockedFile lock(box.vault / L"sub" / L"extra.dat");
    int after = 0;
    const auto result = RestoreSettings(box.zip, box.apps, box.places, nullptr, [&](const BackupApp&) { ++after; });
    lock.Close();
    CHECK(result.failed.size() == 1 && result.failed[0].app == L"Vault-App" && result.failed[0].error == L"restoreFailed");
    CHECK(box.VaultIs("new"));
    // The others go on, and the one that failed is started again too.
    CHECK((result.restored == Names{L"Notes-App", L"Meter-App"}) && box.NotesAre("old") && after == 3);
    CHECK(result.kept.size() == 1 && box.Folders() == 3);
}

TEST(RestoreRollsBackWhenALaterStepFails) {
    BackupSandbox box;
    CHECK(box.Backup().error.empty());
    box.Write("new");
    box.apps.resize(1);
    // The folder is already the old one when the key can't be imported.
    box.registry.failFirstImport = true;
    auto result = box.Restore();
    CHECK(result.restored.empty() && result.kept.empty() && result.failed.size() == 1 && result.failed[0].error == L"restoreFailed");
    CHECK(box.VaultIs("new") && box.Folders() == 3);
    // The folder that had taken its place is not deleted: the app may have used it.
    CHECK(result.aside.size() == 1 && ReadFile(result.aside[0] / L"vault.dat") == "old");
    fs::remove_all(result.aside[0]);

    // Without an export to go back to, the key is not touched.
    box.registry.failExport = true;
    result = box.Restore();
    CHECK(result.failed.size() == 1 && result.failed[0].error == L"registryExport" && box.VaultIs("new") && box.Folders() == 2);
    box.registry.failExport = false;

    // Not even the old key can be put back: the folder is, and the export stays.
    box.registry.failImport = true;
    result = box.Restore();
    CHECK(result.failed.size() == 1 && StartsWith(result.failed[0].error, L"restoreNotUndone|"));
    const fs::path file = result.failed[0].error.substr(wcslen(L"restoreNotUndone|"));
    CHECK(ReadFile(file).find("\"new\"") != std::string::npos);
    CHECK(ReadFile(box.vault / L"vault.dat") == "new" && box.Folders() == 4 && box.Asides() == 1);

    // Once it can be, the next start does it.
    box.registry.failImport = false;
    const auto found = RecoverRestores(box.places);
    CHECK((found.undone == Names{L"Vault-App"}) && found.pending.empty() && box.VaultIs("new") && box.Folders() == 3 && box.Asides() == 1);
}

TEST(BothPathsAreGivenWhenNothingCanBePutBack) {
    BackupSandbox box;
    CHECK(box.Backup().error.empty());
    box.Write("new");
    box.apps.resize(1);
    // The app opens again right after the folders are swapped, and the
    // registry refuses everything.
    std::optional<LockedFile> open;
    box.registry.failImport = true;
    box.registry.onImport = [&] { if (!open) open.emplace(box.vault / L"vault.dat"); };
    const auto result = box.Restore();
    CHECK(result.failed.size() == 1);
    const auto& error = result.failed[0].error;
    CHECK(StartsWith(error, L"restoreNotUndone|") && std::count(error.begin(), error.end(), L'|') == 2);
    const auto second = error.rfind(L'|');
    const fs::path folder = error.substr(17, second - 17), file = error.substr(second + 1);
    CHECK(ReadFile(folder / L"vault.dat") == "new" && ReadFile(file).find("\"new\"") != std::string::npos);

    // It is not started over on top of that.
    box.registry.onImport = nullptr;
    const auto again = box.Restore();
    CHECK(again.failed.size() == 1 && StartsWith(again.failed[0].error, L"restoreNotUndone|") && ReadFile(folder / L"vault.dat") == "new");
    open.reset();
    box.registry.failImport = false;
    CHECK(RecoverRestores(box.places).undone.size() == 1 && box.VaultIs("new"));
}

TEST(AnAppThatOpensDuringItsRestoreLosesNothing) {
    BackupSandbox box;
    CHECK(box.Backup().error.empty());
    box.Write("new");
    box.apps.resize(1);
    // Between the two renames there is no folder: it makes one of its own.
    bool opened = false;
    box.places.onStep = [&] {
        if (!opened && (opened = !fs::exists(box.vault))) WriteFile(box.vault / L"vault.dat", "just made");
    };
    const auto result = box.Restore();
    CHECK(result.failed.size() == 1 && result.failed[0].error == L"restoreFailed" && box.VaultIs("new"));
    CHECK(result.aside.size() == 1 && ReadFile(result.aside[0] / L"vault.dat") == "just made");
    CHECK(box.Folders() == 3 && fs::is_empty(box.places.journals));
}

// Keeps the keys in a file, so another process finds them.
class FileRegistry : public FakeRegistry {
public:
    explicit FileRegistry(fs::path file) : file_(std::move(file)) {
        std::ifstream input(file_);
        std::string name, value;
        while (input >> name >> value) keys[Utf8ToWide(name)] = value;
    }
    bool Import(const fs::path& file) override { return FakeRegistry::Import(file) && Save(); }
    bool Remove(const std::wstring& name) override { return FakeRegistry::Remove(name) && Save(); }
    bool Save() {
        std::ofstream output(file_);
        for (const auto& [name, value] : keys) output << WideToUtf8(name) << " " << value << "\n";
        return true;
    }

private:
    fs::path file_;
};

std::wstring OwnPath() {
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    return path;
}

DWORD RunChild(const std::wstring& arguments) {
    std::wstring command = L"\"" + OwnPath() + L"\" " + arguments;
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process)) return DWORD(-1);
    DWORD code = DWORD(-1);
    if (WaitForSingleObject(process.hProcess, 60000) == WAIT_OBJECT_0) GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return code;
}

constexpr DWORD kKilled = 77;

// Runs in a process of its own: restores the vault, or puts back what a
// restore left, and ends without warning after some steps.
int KilledChild(const fs::path& root, const std::wstring& what, int steps) {
    FileRegistry registry(root / L"registry.txt");
    BackupPlaces places{root / L"Roaming", root / L"Local", root / L"staging", root / L"journals", &registry, nullptr, nullptr};
    places.onStep = [&] {
        if (--steps == 0) TerminateProcess(GetCurrentProcess(), kKilled);
    };
    const std::vector<BackupApp> apps{
        {L"Vault-App", L"{00000000-0000-0000-0000-000000000001}", L"", {L"%LOCALAPPDATA%\\Vault", L"HKCU\\Software\\Vault"}}};
    if (what == L"recover") {
        RecoverRestores(places);
        return 0;
    }
    registry.failFirstImport = what == L"undo";
    RestoreSettings(root / L"backup.zip", apps, places, nullptr, nullptr);
    return 0;
}

// A vault with a backup of "old" and "new" in use, and its keys in a file.
struct KillSandbox : BackupSandbox {
    KillSandbox() {
        if (!Backup().error.empty()) throw Failure{"no backup"};
        Write("new");
        SaveKeys();
    }
    void SaveKeys() {
        FileRegistry file(root / L"registry.txt");
        file.keys = registry.keys;
        file.Save();
    }
    DWORD Kill(const wchar_t* what, int steps) {
        const auto code = RunChild(L"--kill \"" + root.wstring() + L"\" " + what + L" " + std::to_wstring(steps));
        LoadKeys();
        return code;
    }
    void LoadKeys() { registry.keys = FileRegistry(root / L"registry.txt").keys; }
    // Somewhere on the disk there is always a whole vault with "new" in it.
    bool NewDataExists() {
        for (const auto& entry : fs::directory_iterator(places.local)) {
            if (ReadFile(entry.path() / L"vault.dat") == "new" && ReadFile(entry.path() / L"sub" / L"extra.dat") == "new") return true;
        }
        return false;
    }
    bool Exists(const std::string& text) {
        for (const auto& entry : fs::recursive_directory_iterator(root)) {
            if (entry.is_regular_file() && ReadFile(entry.path()) == text) return true;
        }
        return false;
    }
    bool NewKeyExists() {
        if (const auto key = registry.keys.find(L"Vault"); key != registry.keys.end() && key->second == "new") return true;
        for (const auto& entry : fs::directory_iterator(places.local)) {
            if (entry.path().extension() == L".reg" && ReadFile(entry.path()).find("\"new\"") != std::string::npos) return true;
        }
        return false;
    }
};

TEST(ARestoreKilledAnywhereIsPutBack) {
    for (const wchar_t* what : {L"restore", L"undo"}) {
        int steps = 1;
        for (;; ++steps) {
            KillSandbox box;
            const auto code = box.Kill(what, steps);
            CHECK(code == 0 || code == kKilled);
            CHECK(box.NewDataExists() && box.NewKeyExists());
            const auto found = RecoverRestores(box.places);
            CHECK(found.pending.empty() && found.leftovers.empty());
            if (!found.finished.empty() || (code == 0 && *what == L'r')) {
                CHECK(box.VaultIs("old") && box.NewDataExists());   // it had ended, and the old data is told
            } else {
                CHECK(box.VaultIs("new"));
                CHECK(box.Folders() == 2 + box.Asides() && fs::is_empty(box.places.journals));
            }
            if (code == 0) break;
        }
        CHECK(steps > 8);
        std::cout << "  " << WideToUtf8(what) << ": " << steps - 1 << " kill points\n";
    }
}

TEST(PuttingBackCanBeKilledTooAndSaysSo) {
    // From each place a restore can be killed at, the recovery is killed at
    // each of its own, and the one after that finishes.
    int combinations = 0;
    for (int steps = 1;; ++steps) {
        for (int recovery = 1;; ++recovery) {
            KillSandbox box;
            if (box.Kill(L"restore", steps) == 0) {
                CHECK(combinations > 20);
                std::cout << "  " << combinations << " combinations\n";
                return;
            }
            const auto code = box.Kill(L"recover", recovery);
            CHECK(code == 0 || code == kKilled);
            CHECK(box.NewDataExists() && box.NewKeyExists());
            const auto found = RecoverRestores(box.places);
            CHECK(found.pending.empty() && found.leftovers.empty());
            CHECK(box.VaultIs(found.finished.empty() ? "new" : "old"));
            ++combinations;
            if (code == 0) break;
        }
    }
}

// Kills a restore once the folder is the one of the backup.
void KillAfterFolder(KillSandbox& box) {
    for (int steps = 1;; ++steps) {
        box.Write("new");
        box.SaveKeys();
        if (box.Kill(L"restore", steps) != kKilled) throw Failure{"never got there"};
        if (ReadFile(box.vault / L"vault.dat") == "old") return;
        RecoverRestores(box.places);
    }
}

TEST(DataUsedAfterACutIsNotReplaced) {
    KillSandbox box;
    KillAfterFolder(box);
    Sleep(50);
    WriteFile(box.vault / L"vault.dat", "used since");
    auto found = RecoverRestores(box.places);
    CHECK(found.undone.empty() && found.pending.size() == 1 && ReadFile(found.pending[0] / L"vault.dat") == "new");
    CHECK(ReadFile(box.vault / L"vault.dat") == "used since");
    CHECK(RecoverRestores(box.places).pending == found.pending);
    // The user takes care of it, and nothing more is said.
    fs::remove_all(found.pending[0]);
    CHECK(RecoverRestores(box.places).pending.empty() && fs::is_empty(box.places.journals));
}

TEST(NothingWrittenAfterACutIsLostWhateverItsDate) {
    const auto longAgo = fs::file_time_type::clock::now() - std::chrono::hours(24 * 30);
    for (int steps = 1;; ++steps) {
        for (const bool replaced : {false, true}) {
            KillSandbox box;
            if (box.Kill(L"restore", steps) == 0) {
                CHECK(steps > 8);
                return;
            }
            // Copied from elsewhere, or with the clock set back.
            const auto file = box.vault / (replaced ? L"vault.dat" : L"added.dat");
            WriteFile(file, "since");
            fs::last_write_time(file, longAgo);
            // Where the data from before was not in its place, that is what it replaced.
            const auto found = RecoverRestores(box.places);
            CHECK(box.Exists("since") && (replaced || box.NewDataExists()) && found.leftovers.empty());
            for (const auto& path : found.aside) CHECK(fs::exists(path));
        }
    }
}

TEST(AKeyChangedAfterACutStays) {
    for (int steps = 1;; ++steps) {
        KillSandbox box;
        if (box.Kill(L"restore", steps) == 0) break;
        const bool touched = box.registry.keys[L"Vault"] != "new";
        box.registry.keys[L"Vault"] = "since";
        const auto found = RecoverRestores(box.places);
        CHECK(box.registry.keys[L"Vault"] == "since");
        if (!found.finished.empty()) continue;
        CHECK(ReadFile(box.vault / L"vault.dat") == "new");
        // The old one is told, on each start, until the user has seen to it.
        const auto isKey = [](const fs::path& path) { return path.extension() == L".reg" && ReadFile(path).find("\"new\"") != std::string::npos; };
        CHECK(!touched || (found.pending.size() == 1 && isKey(found.pending[0]) && RecoverRestores(box.places).pending == found.pending));
        for (const auto& path : found.pending) fs::remove(path);
        CHECK(RecoverRestores(box.places).pending.empty() && box.registry.keys[L"Vault"] == "since" && fs::is_empty(box.places.journals));
    }
}

TEST(OnlyOurOwnJournalsAreFollowed) {
    KillSandbox box;
    KillAfterFolder(box);
    const auto file = box.places.journals / L"Vault-App.txt";
    const auto journal = ReadFile(file);
    const auto files = [&] {
        std::vector<fs::path> all;
        for (const auto& entry : fs::recursive_directory_iterator(box.places.local)) all.push_back(entry.path());
        return all;
    };
    const auto before = files();
    const auto documents = box.root / L"Documents";
    WriteFile(documents / L"thesis.txt", "x");
    const auto text = [](const fs::path& path) { return WideToUtf8(path.wstring()); };
    const auto target = text(box.vault);
    const auto with = [&](const std::string& from, const std::string& to) {
        auto changed = journal;
        const auto at = changed.find(from);
        CHECK(at != std::string::npos);
        return changed.replace(at, from.size(), to);
    };
    const std::string date = " (before restore 2026-12-22 10.00.00)";
    const auto folder = [&](const std::string& a, const std::string& b, const std::string& c) {
        return "vitool-restore 1\napp\t{00000000-0000-0000-0000-000000000001}\tVault-App\ntime\t1\nfolder\t" + a + "\t" + b + "\t" + c + "\nbegin\nnone\t0\n";
    };
    for (const auto& bad : {
             folder(target, text(documents), target + date), folder(text(documents), text(documents) + ".vitool-restoring", text(documents) + date),
             folder(target, target + ".vitool-restoring", text(documents)), folder(target, target + ".vitool-restoring\\..\\Vault", target + date),
             folder(target, target, target + date), folder(target, ".", target + date), folder("", "", ""),
             folder(target, target + ".vitool-restoring", target + " (before restore x)"), folder(target, target + ".vitool-restoring x", target + date),
             folder(target + "\\sub", target + "\\sub.vitool-restoring", target + "\\sub" + date),
             folder(text(box.places.local / L".."), text(box.places.local / L"..") + ".vitool-restoring", text(box.places.local / L"..") + date),
             with("\tVault-App\n", "\tNotes-App\n"), with("{0000", "{zzzz"), with("vitool-restore 1", "vitool-restore 2"),
             journal + "aside\t0\t" + text(documents) + "\n", journal + "none\tx\n"}) {
        WriteFile(file, bad);
        const auto found = RecoverRestores(box.places);
        CHECK(found.undone.empty() && found.aside.empty() && files() == before && ReadFile(documents / L"thesis.txt") == "x");
        CHECK(ReadFile(file) == bad);
    }
    // One that is being used is left to its owner.
    WriteFile(file, journal);
    {
        LockedFile lock(file);
        const auto found = RecoverRestores(box.places);
        CHECK(found.undone.empty() && found.pending.empty() && files() == before);
    }
    CHECK(RecoverRestores(box.places).undone.size() == 1 && box.VaultIs("new"));
}

TEST(NothingIsPutBackUnderAnOpenApp) {
    KillSandbox box;
    KillAfterFolder(box);
    bool isOpen = true;
    box.places.isOpen = [&](const std::wstring& appId) { return isOpen && appId == box.apps[0].appId; };
    const auto found = RecoverRestores(box.places);
    CHECK(found.undone.empty() && found.pending.size() == 1 && ReadFile(box.vault / L"vault.dat") == "old");
    // Another restore says what to do, and does it once it is closed.
    box.apps.resize(1);
    auto result = box.Restore();
    CHECK(result.failed.size() == 1 && result.failed[0].error == L"appOpen" && result.interrupted.pending == found.pending);
    CHECK(ReadFile(box.vault / L"vault.dat") == "old" && ReadFile(found.pending[0] / L"vault.dat") == "new");
    isOpen = false;
    result = box.Restore();
    CHECK(result.interrupted.undone.size() == 1 && result.restored.size() == 1 && box.VaultIs("old") && ReadFile(result.kept[0] / L"vault.dat") == "new");
}

TEST(NoPathIsPromisedWhenNothingWasTouched) {
    BackupSandbox box;
    CHECK(box.Backup().error.empty());
    box.Write("new");
    box.apps.resize(1);
    // The copy can't be made, nor deleted: what is left of it waits.
    const auto file = box.places.local / L"Vault.vitool-restoring" / L"vault.dat";
    std::optional<LockedFile> lock;
    box.places.onStep = [&] {
        if (lock) return;
        WriteFile(file, "in the way");
        lock.emplace(file);
    };
    CHECK(box.Restore().failed.size() == 1);
    bool isOpen = false;
    box.places.isOpen = [&](const std::wstring&) { return isOpen; };
    auto result = box.Restore();
    CHECK(result.failed.size() == 1 && result.failed[0].error == L"restoreFailed" && box.VaultIs("new"));
    isOpen = true;
    result = box.Restore();
    CHECK(result.failed.size() == 1 && result.failed[0].error == L"appOpen" && box.VaultIs("new"));
    isOpen = false;
    lock->Close();
    CHECK(box.Restore().restored.size() == 1 && box.VaultIs("old"));
}

TEST(CutRestoresWithoutAJournalGoByTheirNames) {
    BackupSandbox box;
    const auto& local = box.places.local;
    const auto before = local / L"Vault (before restore 2026-12-20 10.00.00)";
    // The folder, and only one candidate: back it goes. The copy stays.
    fs::rename(box.vault, before);
    WriteFile(local / L"Vault.vitool-restoring" / L"vault.dat", "copy");
    auto found = RecoverRestores(box.places);
    CHECK((found.undone == Names{L"Vault"}) && found.pending.empty() && box.VaultIs("old"));
    CHECK(found.leftovers.size() == 1 && fs::exists(found.leftovers[0]));
    // Two of them: the user decides.
    fs::rename(box.vault, before);
    WriteFile(local / L"Vault (before restore 2026-12-21 10.00.00)" / L"vault.dat", "other");
    found = RecoverRestores(box.places);
    CHECK(found.undone.empty() && found.pending.size() == 2 && !fs::exists(box.vault));
    // A restore doesn't touch them either, nor the copy of unknown origin.
    fs::rename(before, box.vault);
    CHECK(box.Backup().error.empty());
    const auto result = box.Restore();
    CHECK(result.restored.size() == 3 && ReadFile(local / L"Vault.vitool-restoring" / L"vault.dat") == "copy");
    CHECK(ReadFile(local / L"Vault (before restore 2026-12-21 10.00.00)" / L"vault.dat") == "other");
}

TEST(AJournalCutWhileItWasWrittenIsRead) {
    BackupSandbox box;
    const auto file = box.places.journals / L"App.txt";
    const auto folder = box.places.roaming / L"\u65e5 a";
    {
        RestoreJournal journal;
        journal.app = L"App";
        journal.appId = L"{00000000-0000-0000-0000-000000000001}";
        auto fresh = folder, previous = folder;
        journal.steps.push_back({folder, fresh += L".vitool-restoring 2", previous += L" (before restore 2026-12-22 10.00.00 3)"});
        journal.steps.push_back({{}, {}, box.places.local / L"Key (before restore 2026-12-22 10.00.00).reg", L"Key"});
        CHECK(journal.Create(file, box.places.roaming, box.places.local) && journal.Begin() && journal.HadNone(0) && journal.Exported(1));
    }
    const auto text = ReadFile(file);
    WriteFile(file, text + "undone\t");   // cut here
    {
        auto journal = RestoreJournal::Open(file, box.places.roaming, box.places.local);
        CHECK(journal && journal->begun && !journal->done && journal->steps.size() == 2 && journal->steps[0].target == folder);
        CHECK(journal->steps[0].hadNone && journal->steps[1].exported && journal->steps[1].key == L"Key" && !journal->steps[1].undone);
        CHECK(journal->Undone(1));
    }
    CHECK(ReadFile(file) == text + "undone\t1\n");
    for (const char* damaged : {"", "x", "x\n", "vitool-restore 1\nnone\t0\n", "vitool-restore 1\nwhat\n"}) {
        WriteFile(file, damaged);
        CHECK(!RestoreJournal::Open(file, box.places.roaming, box.places.local));
        CHECK(RecoverRestores(box.places).pending.empty() && box.VaultIs("old"));
    }
}

// A small app of another process. How it takes being asked to close:
int FakeApp(const std::wstring& manner) {
    static std::wstring how;
    how = manner;
    WNDCLASSW windowClass{};
    windowClass.lpszClassName = L"VitoolBoxTests.FakeApp";
    windowClass.hInstance = GetModuleHandleW(nullptr);
    windowClass.lpfnWndProc = [](HWND window, UINT message, WPARAM wParam, LPARAM lParam) -> LRESULT {
        if (message == WM_CLOSE) {
            if (how == L"polite") DestroyWindow(window);
            if (how == L"asks") ShowWindow(window, SW_SHOWNOACTIVATE);   // "Save before closing?"
            if (how == L"slow") SetTimer(window, 1, 700, nullptr);
            if (how == L"busy") Sleep(3000), DestroyWindow(window);      // it is saving
            if (how == L"late") DestroyWindow(window);
            if (how == L"saving" || how == L"endless") {                 // hard at work, without answering
                for (const auto start = GetTickCount64(); GetTickCount64() - start < (how == L"saving" ? 8000u : 60000u);) {}
                DestroyWindow(window);
            }
            if (how == L"hung" || how == L"hungVisible") Sleep(60000);
            return 0;                                                    // "tray" stays, hidden
        }
        if (message == WM_TIMER) DestroyWindow(window);
        if (message == WM_DESTROY) PostQuitMessage(0);
        return DefWindowProcW(window, message, wParam, lParam);
    };
    RegisterClassW(&windowClass);
    // Out of the screen: the tests don't show anything.
    HWND window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, windowClass.lpszClassName, L"Fake app", WS_POPUP, -30000, -30000, 100, 100, nullptr,
                                  nullptr, windowClass.hInstance, nullptr);
    if (how == L"hungVisible") ShowWindow(window, SW_SHOWNOACTIVATE);
    SetTimer(window, 2, 60000, nullptr);   // never left behind
    HANDLE ready = OpenEventW(EVENT_MODIFY_STATE, FALSE, L"VitoolBoxTests.FakeAppReady");
    SetEvent(ready);
    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0) DispatchMessageW(&message);
    if (how == L"late") Sleep(1000);
    if (how == L"windowless") Sleep(60000);
    return 0;
}

TEST(OnlyAHungAppIsEnded) {
    AppFolder app{};
    const auto exe = app.path / L"Fake.exe";
    CHECK(CopyFileW(OwnPath().c_str(), exe.c_str(), FALSE));
    const CloseTimeouts timeouts{2500, 1500, 2000, 2000, 7000};
    const struct { const wchar_t* manner; CloseResult result; bool alive; } cases[] = {
        {L"polite", CloseResult::Closed, false},       {L"slow", CloseResult::Closed, false},
        {L"asks", CloseResult::StillOpen, true},       {L"tray", CloseResult::StillOpen, true},
        {L"busy", CloseResult::Closed, false},         {L"hungVisible", CloseResult::StillOpen, true},
        {L"hung", CloseResult::Closed, false},         {L"windowless", CloseResult::StillOpen, true},
        {L"saving", CloseResult::Closed, false},       {L"endless", CloseResult::Busy, true},
    };
    for (const auto& test : cases) {
        HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, L"VitoolBoxTests.FakeAppReady");
        std::wstring command = L"\"" + exe.wstring() + L"\" --fake-app " + test.manner;
        STARTUPINFOW startup{sizeof(startup)};
        PROCESS_INFORMATION process{};
        CHECK(CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process));
        const bool started = WaitForSingleObject(ready, 30000) == WAIT_OBJECT_0;
        CloseHandle(ready);
        const auto result = CloseProgramsIn(app.path, timeouts);
        const bool alive = WaitForSingleObject(process.hProcess, 0) == WAIT_TIMEOUT;
        TerminateProcess(process.hProcess, 0);   // our own fake app
        WaitForSingleObject(process.hProcess, 5000);
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        std::cout << "  " << WideToUtf8(test.manner) << (started ? "" : " (did not start)") << (alive ? ": left open\n" : ": closed\n");
        CHECK(started && result == test.result && (alive || !test.alive));
        CHECK(test.alive || !alive);
    }
    CHECK(CloseProgramsIn(app.path, timeouts) == CloseResult::Closed);

    // Its windows are gone at once and it ends a second later: it is waited for.
    CloseTimeouts hurried = timeouts;
    hurried.close = 200;
    std::wstring command = L"\"" + exe.wstring() + L"\" --fake-app late";
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, L"VitoolBoxTests.FakeAppReady");
    CHECK(CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process));
    CHECK(WaitForSingleObject(ready, 30000) == WAIT_OBJECT_0);
    CloseHandle(ready);
    CHECK(CloseProgramsIn(app.path, hurried) == CloseResult::Closed);
    CHECK(WaitForSingleObject(process.hProcess, 0) == WAIT_OBJECT_0);
    DWORD code = 1;
    GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    CHECK(code == 0);
}

TEST(RestoreThatCannotCopyChangesNothing) {
    BackupSandbox box;
    CHECK(box.Backup().error.empty());
    box.Write("new");
    // The copy stops halfway: one of the files it writes can't be created.
    std::optional<LockedFile> lock;
    box.places.onStep = [&] {
        if (lock) return;
        WriteFile(box.places.local / L"Vault.vitool-restoring" / L"vault.dat", "in the way");
        lock.emplace(box.places.local / L"Vault.vitool-restoring" / L"vault.dat");
    };
    int before = 0;
    const auto result = RestoreSettings(box.zip, box.apps, box.places, [&](const BackupApp&) { ++before; return std::wstring(); }, nullptr);
    lock->Close();
    CHECK(result.failed.size() == 1 && result.failed[0].error == L"restoreFailed" && before == 2);
    CHECK(box.VaultIs("new"));
    // The copy could not be deleted then. It is known to be one, so it is now.
    CHECK(fs::exists(box.places.local / L"Vault.vitool-restoring"));
    const auto found = RecoverRestores(box.places);
    CHECK(found.undone.empty() && found.pending.empty() && found.leftovers.empty());
    CHECK(!fs::exists(box.places.local / L"Vault.vitool-restoring") && fs::is_empty(box.places.journals));

    // And if the copy is gone when its turn comes, the current folder comes back.
    box.apps.resize(1);
    const auto lost = RestoreSettings(box.zip, box.apps, box.places, [&](const BackupApp&) {
        fs::remove_all(box.places.local / L"Vault.vitool-restoring");
        return std::wstring();
    }, nullptr);
    CHECK(lost.failed.size() == 1 && lost.failed[0].error == L"restoreFailed" && lost.kept.empty());
    CHECK(box.VaultIs("new"));
}

TEST(AppsThatStayOpenAreSkipped) {
    BackupSandbox box;
    CHECK(box.Backup().error.empty());
    box.Write("new");
    int after = 0;
    const auto result = RestoreSettings(box.zip, box.apps, box.places, [](const BackupApp& app) { return std::wstring(app.name == L"Vault-App" ? L"appOpen" : L""); },
                                        [&](const BackupApp&) { ++after; });
    CHECK(result.failed.size() == 1 && result.failed[0].app == L"Vault-App" && result.failed[0].error == L"appOpen");
    CHECK(box.VaultIs("new") && box.NotesAre("old") && after == 2 && result.restored.size() == 2);
}

TEST(RestoringAPartialBackupKeepsTheCurrentData) {
    // As older versions left them: a file was locked and the rest went in.
    BackupSandbox box;
    fs::remove(box.vault / L"sub" / L"extra.dat");
    CHECK(box.Backup().error.empty());
    box.Write("new");
    const auto result = box.Restore();
    CHECK(result.restored.size() == 3 && !fs::exists(box.vault / L"sub" / L"extra.dat"));
    CHECK(ReadFile(result.kept[0] / L"sub" / L"extra.dat") == "new" && ReadFile(result.kept[0] / L"vault.dat") == "new");
}

TEST(RegistryFilesOfOtherKeysAreRefused) {
    BackupSandbox box;
    const auto archive = box.root / L"made up";
    WriteFile(archive / L"vitool-backup.txt", "x");
    WriteFile(archive / L"Vault-App" / L"LOCALAPPDATA" / L"Vault" / L"vault.dat", "evil");
    WriteFile(archive / L"Vault-App" / L"registry" / L"Vault.reg", "Windows Registry Editor Version 5.00\r\n[HKEY_CURRENT_USER\\Software\\Other]\r\n");
    CHECK(Zip(box.zip, archive));
    const auto result = box.Restore();
    CHECK(result.failed.size() == 1 && result.failed[0].error == L"restoreInvalid" && box.VaultIs("old"));
}

TEST(AppsThatCannotBeCopiedAreLeftOutOfTheBackup) {
    BackupSandbox box;
    LockedFile lock(box.vault / L"vault.dat");
    const auto partial = box.Backup();
    CHECK(partial.error.empty() && partial.failed.size() == 1 && partial.failed[0].app == L"Vault-App" && partial.failed[0].error == L"backupCopy" && (partial.saved == Names{L"Notes-App", L"Meter-App"}));
    CHECK((InspectBackup(box.zip, box.apps, box.places).apps == partial.saved));

    // A backup that is already there may have that app: it stays.
    const auto size = fs::file_size(box.zip);
    const auto time = fs::last_write_time(box.zip);
    const auto again = box.Backup();
    CHECK(again.error == L"backupIncomplete" && again.saved.empty() && again.failed.size() == 1);
    CHECK(fs::file_size(box.zip) == size && fs::last_write_time(box.zip) == time);

    // Complete, it takes its place.
    lock.Close();
    CHECK(box.Backup().saved.size() == 3);
    CHECK(InspectBackup(box.zip, box.apps, box.places).apps.size() == 3);
}

TEST(RegistryTextsThatAreNotSafeAreToldWhenSaving) {
    BackupSandbox box;
    CHECK(box.Backup().error.empty());
    // An ordinary export, but with a text reg.exe could take for another key.
    box.registry.keys[L"Vault"] = "one\r\n[section]\r\ntwo";
    const auto zip = box.zip;
    box.zip = box.root / L"new.zip";
    const auto saved = box.Backup();
    CHECK(saved.error.empty() && saved.failed.size() == 1 && saved.failed[0].app == L"Vault-App" && saved.failed[0].error == L"registryText");
    CHECK((saved.saved == Names{L"Notes-App", L"Meter-App"}));
    // Nor is it replaced by a restore, which could not put it back.
    box.zip = zip;
    const auto result = box.Restore();
    CHECK(result.failed.size() == 1 && result.failed[0].error == L"registryText" && box.registry.keys[L"Vault"] == "one\r\n[section]\r\ntwo");
    CHECK(result.restored.size() == 2 && result.aside.empty() && box.Asides() == 0 && box.Folders() == 3);
    // Lines that can't be taken for one are fine.
    box.registry.keys[L"Vault"] = "one\r\ntwo [section]\r\n";
    box.zip = box.root / L"lines.zip";
    CHECK(box.Backup().failed.empty());
}

TEST(AnOldBackupStaysWhenTheNewOneCannotReplaceIt) {
    BackupSandbox box;
    CHECK(box.Backup().error.empty());
    const auto old = ReadFile(box.zip);
    box.Write("new");
    {
        LockedFile lock(box.zip);
        const auto result = box.Backup();
        CHECK(result.error == L"backupFailed" && result.saved.empty());
    }
    CHECK(ReadFile(box.zip) == old);
    // Local, Roaming, staging and the backup: no unfinished file is left.
    CHECK(std::distance(fs::directory_iterator(box.root), {}) == 4);
}

TEST(TheExecutableIsNeverMissing) {
    AppFolder app{};
    const auto exe = app.path / L"App.exe", moved = app.path / L"App.exe.old";
    WriteFile(exe, "old version");
    WriteFile(moved, "left over");
    CHECK(MoveExecutableAside(exe, moved));
    CHECK(ReadFile(exe) == "old version" && ReadFile(moved) == "old version" && !fs::exists(ExecutableCopy(exe)));
    // The installer got to write its own before it failed.
    WriteFile(exe, "new version");
    CHECK(RestoreExecutable(exe, moved));
    CHECK(ReadFile(exe) == "old version" && !fs::exists(moved));

    // It can't be moved: nothing changes.
    fs::create_directories(moved);
    CHECK(!MoveExecutableAside(exe, moved));
    CHECK(ReadFile(exe) == "old version" && !fs::exists(ExecutableCopy(exe)));
}

TEST(AnInterruptedUiSwapIsFinishedAtTheStart) {
    {
        AppFolder app{"ui.old", "ui.new"};
        CHECK(RecoverUi(app.path) && app.Ui() == "ui.new");
        CHECK(!fs::exists(app.path / L"ui.old") && !fs::exists(app.path / L"ui.new"));
    }
    {
        AppFolder app{"ui.old"};
        CHECK(RecoverUi(app.path) && app.Ui() == "ui.old");
    }
    {
        AppFolder app{"ui", "ui.old"};
        CHECK(RecoverUi(app.path) && app.Ui() == "ui" && !fs::exists(app.path / L"ui.old"));
    }
    AppFolder app{"ui.new"};   // may be half copied
    CHECK(!RecoverUi(app.path) && !fs::exists(app.path / L"ui"));
}

TEST(AFailedUpdateGoesBackToTheOldUi) {
    {
        AppFolder app{"ui.old", "ui.new"};
        CHECK(RestoreOldUi(app.path) && app.Ui() == "ui.old");
    }
    {
        AppFolder app{"ui", "ui.old"};   // it failed after the swap
        CHECK(RestoreOldUi(app.path) && app.Ui() == "ui.old" && !fs::exists(app.path / L"ui.old"));
    }
    AppFolder app{"ui", "ui.new"};
    CHECK(RestoreOldUi(app.path) && app.Ui() == "ui");
}

TEST(TextHelpers) {
    CHECK(Utf8ToWide("caf\xC3\xA9") == L"caf\u00e9");
    CHECK(WideToUtf8(L"caf\u00e9") == "caf\xC3\xA9");
    CHECK(ToLower(L"ABC.Exe") == L"abc.exe");
    CHECK(StartsWith(L"https://hub.vitool/x", L"https://hub.vitool/"));
    CHECK(!StartsWith(L"https://hub", L"https://hub.vitool/"));
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    // The tests run this same program as the other processes they need.
    if (argc == 5 && wcscmp(argv[1], L"--kill") == 0) return KilledChild(argv[2], argv[3], _wtoi(argv[4]));
    if (argc == 3 && wcscmp(argv[1], L"--fake-app") == 0) return FakeApp(argv[2]);
    int failed = 0;
    for (const auto& test : Tests()) {
        try {
            test.run();
            std::cout << "PASS " << test.name << "\n";
        } catch (const Failure& failure) {
            ++failed;
            std::cout << "FAIL " << test.name << ": " << failure.message << "\n";
        }
    }
    std::cout << Tests().size() - failed << "/" << Tests().size() << " passed\n";
    return failed == 0 ? 0 : 1;
}
