#include "core/packages.h"

#include <windows.h>
#include <bcrypt.h>
#include <shellapi.h>

#include "core/paths.h"
#include "core/text.h"

namespace vitool {
namespace {

constexpr wchar_t kUninstallRoot[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\";
constexpr wchar_t kSilentArgs[] = L"/VERYSILENT /SUPPRESSMSGBOXES /NORESTART /SP-";

std::wstring ReadString(HKEY key, const wchar_t* name) {
    wchar_t buffer[2048]{};
    DWORD size = sizeof(buffer) - sizeof(wchar_t);
    if (RegGetValueW(key, nullptr, name, RRF_RT_REG_SZ, nullptr, buffer, &size) != ERROR_SUCCESS) return {};
    return buffer;
}

// Runs a program (asking for administrator rights if its manifest needs them)
// and waits for it to finish.
std::wstring RunAndWait(const std::filesystem::path& program, const wchar_t* arguments, DWORD& exitCode) {
    SHELLEXECUTEINFOW info{sizeof(info)};
    info.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    info.lpVerb = L"open";
    info.lpFile = program.c_str();
    info.lpParameters = arguments;
    info.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&info) || !info.hProcess) {
        const DWORD error = GetLastError();
        return LaunchErrorKey(error, SmartAppControlState());
    }
    WaitForSingleObject(info.hProcess, INFINITE);
    GetExitCodeProcess(info.hProcess, &exitCode);
    CloseHandle(info.hProcess);
    return {};
}

bool IsHexDigit(wchar_t c) {
    return (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f') || (c >= L'A' && c <= L'F');
}

std::filesystem::path DownloadsDir() {
    return DataDir() / L"downloads";
}

// A new folder with a name nobody can guess, for one download.
std::filesystem::path NewDownloadDir() {
    std::error_code ignored;
    std::filesystem::create_directories(DownloadsDir(), ignored);
    unsigned char random[16];
    if (!BCRYPT_SUCCESS(BCryptGenRandom(nullptr, random, sizeof(random), BCRYPT_USE_SYSTEM_PREFERRED_RNG))) return {};
    std::wstring name;
    for (const unsigned char byte : random) {
        name += L"0123456789abcdef"[byte >> 4];
        name += L"0123456789abcdef"[byte & 0xF];
    }
    const auto folder = DownloadsDir() / name;
    return CreateDirectoryW(folder.c_str(), nullptr) ? folder : std::filesystem::path();
}

// Validates the release data, downloads the installer and checks its SHA-256.
std::wstring DownloadInstaller(const std::wstring& url, const std::string& sha256, std::wstring_view fileName,
                               const DownloadProgress& progress, VerifiedSetup& setup) {
    if (!IsAllowedDownloadUrl(url) || !IsValidSha256(sha256) || !IsSafeFileName(fileName) ||
        ToLower(std::filesystem::path(fileName).extension().wstring()) != L".exe") {
        return L"badRelease";
    }
    const auto folder = NewDownloadDir();
    if (folder.empty()) return L"saveFailed";
    const auto file = folder / fileName;
    auto error = DownloadFile(url, file, progress);
    if (error.empty()) error = LockAndVerify(file, sha256, setup);
    if (!error.empty()) {
        std::error_code ignored;
        std::filesystem::remove_all(folder, ignored);
    }
    return error;
}

}  // namespace

bool IsValidAppId(std::wstring_view appId) {
    // {XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX}
    if (appId.size() != 38 || appId.front() != L'{' || appId.back() != L'}') return false;
    for (size_t i = 1; i < 37; ++i) {
        const bool dash = i == 9 || i == 14 || i == 19 || i == 24;
        if (dash ? appId[i] != L'-' : !IsHexDigit(appId[i])) return false;
    }
    return true;
}

bool IsAllowedDownloadUrl(std::wstring_view url) {
    constexpr std::wstring_view prefix = L"https://github.com/VitomDev/";
    if (!StartsWith(url, prefix)) return false;
    const auto rest = url.substr(prefix.size());
    const auto slash = rest.find(L'/');
    if (slash == 0 || slash == std::wstring_view::npos) return false;
    return StartsWith(rest.substr(slash), L"/releases/download/") && rest.find(L"..") == std::wstring_view::npos;
}

bool IsValidSha256(std::string_view hex) {
    if (hex.size() != 64) return false;
    for (const char c : hex) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

bool IsSafeFileName(std::wstring_view name) {
    if (name.empty() || name.size() > 200 || name == L"." || name == L"..") return false;
    for (const wchar_t c : name) {
        if (c < 0x20 || std::wstring_view(L"<>:\"/\\|?*").find(c) != std::wstring_view::npos) return false;
    }
    return name.back() != L'.' && name.back() != L' ';
}

std::filesystem::path UninstallerFromCommand(std::wstring_view command) {
    while (!command.empty() && command.front() == L' ') command.remove_prefix(1);
    if (command.empty()) return {};
    if (command.front() == L'"') {
        const auto end = command.find(L'"', 1);
        if (end == std::wstring_view::npos) return {};
        return std::filesystem::path(command.substr(1, end - 1));
    }
    const auto exe = ToLower(command).find(L".exe");
    if (exe == std::wstring::npos) return {};
    return std::filesystem::path(command.substr(0, exe + 4));
}

std::optional<InstalledApp> FindInstalled(std::wstring_view appId) {
    if (!IsValidAppId(appId)) return std::nullopt;
    const std::wstring keyName = kUninstallRoot + std::wstring(appId) + L"_is1";
    const struct { HKEY root; REGSAM view; } places[] = {
        {HKEY_CURRENT_USER, KEY_WOW64_64KEY},
        {HKEY_CURRENT_USER, KEY_WOW64_32KEY},
        {HKEY_LOCAL_MACHINE, KEY_WOW64_64KEY},
        {HKEY_LOCAL_MACHINE, KEY_WOW64_32KEY},
    };
    for (const auto& place : places) {
        HKEY key = nullptr;
        if (RegOpenKeyExW(place.root, keyName.c_str(), 0, KEY_READ | place.view, &key) != ERROR_SUCCESS) continue;
        InstalledApp app;
        app.version = ReadString(key, L"DisplayVersion");
        app.location = ReadString(key, L"InstallLocation");
        app.uninstallString = ReadString(key, L"UninstallString");
        RegCloseKey(key);
        return app;
    }
    return std::nullopt;
}

SmartAppControl SmartAppControlState() {
    DWORD value = 0;
    DWORD size = sizeof(value);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\CI\\Policy", L"VerifiedAndReputablePolicyState",
                     RRF_RT_REG_DWORD, nullptr, &value, &size) != ERROR_SUCCESS) {
        return SmartAppControl::Unknown;  // Windows 10, or Windows 11 before 22H2.
    }
    switch (value) {
        case 0: return SmartAppControl::Off;
        case 1: return SmartAppControl::On;
        case 2: return SmartAppControl::Evaluation;
        default: return SmartAppControl::Unknown;
    }
}

std::wstring LaunchErrorKey(unsigned long error, SmartAppControl state) {
    if (error == ERROR_CANCELLED) return L"noAdmin";
    // Code Integrity refuses the file: Smart App Control or another
    // application control policy (both blocks are logged as events 3033/3077).
    const bool codeIntegrity = error == ERROR_INVALID_IMAGE_HASH ||
                               (error >= ERROR_SYSTEM_INTEGRITY_ROLLBACK_DETECTED &&
                                error <= ERROR_SYSTEM_INTEGRITY_REPUTATION_EXPLICIT_DENY_FILE);
    // With Smart App Control on, any other failure to start is almost always it too.
    if (state == SmartAppControl::On) return L"smartAppControl";
    if (codeIntegrity) return L"appControl|" + std::to_wstring(error);
    return L"installerStart|" + std::to_wstring(error);
}

std::wstring LockAndVerify(const std::filesystem::path& file, const std::string& sha256, VerifiedSetup& setup) {
    // Others may only read it (Windows does, to run it): no writing, renaming
    // or deleting, nor moving the folder it is in. Locked before it is read.
    HANDLE handle = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return L"saveFailed";
    std::shared_ptr<void> lock(handle, [file](void* open) {
        CloseHandle(open);
        std::error_code ignored;
        std::filesystem::remove(file, ignored);
        std::filesystem::remove(file.parent_path(), ignored);   // its own folder, now empty
    });
    if (Sha256File(file) != sha256) return L"checksum";
    setup = {file, std::move(lock)};
    return {};
}

std::wstring InstallApp(std::wstring_view appId, const std::wstring& url, const std::string& sha256, std::wstring_view fileName,
                        const DownloadProgress& progress) {
    if (!IsValidAppId(appId)) return L"badRelease";
    VerifiedSetup setup;
    auto error = DownloadInstaller(url, sha256, fileName, progress, setup);

    DWORD exitCode = 0;
    if (error.empty()) error = RunAndWait(setup.file, kSilentArgs, exitCode);
    setup = {};
    if (!error.empty()) return error;
    if (exitCode != 0) return L"installerCode|" + std::to_wstring(exitCode);
    if (!FindInstalled(appId)) return L"notFoundAfter";
    return {};
}

std::wstring UninstallApp(std::wstring_view appId) {
    const auto app = FindInstalled(appId);
    if (!app) return {};
    const auto uninstaller = UninstallerFromCommand(app->uninstallString);
    std::error_code ignored;
    if (uninstaller.empty() || !std::filesystem::exists(uninstaller, ignored)) return L"uninstallerMissing";

    DWORD exitCode = 0;
    if (auto error = RunAndWait(uninstaller, kSilentArgs, exitCode); !error.empty()) return error;
    if (exitCode != 0) return L"uninstallerCode|" + std::to_wstring(exitCode);

    // Inno's uninstaller finishes its work from a copy of itself, so give it
    // a moment to remove its entry.
    for (int attempt = 0; attempt < 100 && FindInstalled(appId); ++attempt) Sleep(200);
    if (FindInstalled(appId)) return L"uninstallIncomplete";
    return {};
}

std::wstring DownloadSelfUpdate(const std::wstring& url, const std::string& sha256, std::wstring_view fileName,
                                const DownloadProgress& progress, VerifiedSetup& setup) {
    return DownloadInstaller(url, sha256, fileName, progress, setup);
}

std::wstring RunSelfUpdate(const VerifiedSetup& setup) {
    const std::wstring arguments = std::wstring(kSilentArgs) + L" /NOCLOSEAPPLICATIONS";
    DWORD exitCode = 0;
    if (auto error = RunAndWait(setup.file, arguments.c_str(), exitCode); !error.empty()) return error;
    if (exitCode != 0) return L"installerCode|" + std::to_wstring(exitCode);
    return {};
}

void CleanDownloads() {
    std::error_code ignored;
    std::filesystem::remove_all(DownloadsDir(), ignored);
}

}  // namespace vitool
