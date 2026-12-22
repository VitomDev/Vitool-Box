// The main window: a WebView2 showing the web UI from the "ui" folder. The
// page finds the apps on GitHub; this side installs, removes and starts them,
// and keeps Vitool Box in the notification area when it starts with Windows.
#pragma once

#include <windows.h>
#include <shellapi.h>
#include <wrl.h>

#include <WebView2.h>

#include <atomic>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "app/tray_group.h"
#include "app/update_window.h"
#include "core/json.h"
#include "core/packages.h"
#include "core/task_queue.h"

namespace vitool {

class HubWindow {
public:
    static constexpr wchar_t kClassName[] = L"VitomDev.VitoolBox";
    // Sent by a second instance to bring this one to the front.
    static constexpr UINT kShowMessage = WM_APP + 10;
    // Sent by the uninstaller: quit, unless something is under way. WM_CLOSE
    // only hides the window. Its number is also in installer/VitoolBox.iss.
    static constexpr UINT kQuitMessage = WM_APP + 11;

    // Given by a self-update that failed to the old version it starts again.
    static constexpr wchar_t kUpdateErrorArgument[] = L"--update-error=";

    // hidden: started with Windows, only the notification area icon shows.
    // Takes the single-instance mutex: a self-update lets go of it early.
    bool Create(HINSTANCE instance, bool hidden, HANDLE instanceMutex, std::wstring_view commandLine);

private:
    static LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(UINT message, WPARAM wParam, LPARAM lParam);

    void CreateWebView();
    void WebViewCreationFailed();
    void OnWebViewFailed(COREWEBVIEW2_PROCESS_FAILED_KIND kind);
    void CloseWebView();
    void ResizeWebView();
    void OnWebMessage(const std::string& json);
    void Post(const std::string& json);
    void ShowHub();
    void Quit();
    // Runs an install or uninstall on a worker thread.
    void StartOperation(const JsonObject& message, bool install);
    void StartSelfUpdateOperation(std::wstring url, std::string sha256, std::wstring fileName);
    void InstallSelfUpdate(const VerifiedSetup& setup);
    void FinishSelfUpdate(bool installed, const std::wstring& error);
    void StartBackup(const std::string& spec, const std::string& installedIds);
    // A restore has two steps: pick the file and tell the UI what it has, then
    // put back the apps the user chose.
    void OpenBackup(const std::string& spec);
    void StartRestore(const std::string& spec);
    std::string WhyNoBackup() const;
    void RecoverInterruptedRestores();
    void SetRestoring(bool restoring);
    std::wstring RestoringText();
    // The end of any of these: json is what the page gets.
    void FinishBackup(const std::string& json);

    void SetTrayVisible(bool visible);
    void UpdateTrayIcon();
    void ShowTrayMenu();
    void Notify(const std::wstring& title, const std::wstring& text, DWORD flags = NIIF_USER | NIIF_LARGE_ICON, HICON icon = nullptr);
    void SetGroupIcons(bool enabled);
    void OnTrayClick();

    HWND window_ = nullptr;
    HANDLE instanceMutex_ = nullptr;
    UpdateWindow updateWindow_;
    TrayGroup trayGroup_;
    HINSTANCE instance_ = nullptr;
    bool darkMode_ = false;
    bool startedHidden_ = false;
    bool keepInTray_ = false;   // "Start with Windows": closing hides the window
    bool groupIcons_ = false;   // también se queda en segundo plano
    bool trayWanted_ = false;
    bool trayVisible_ = false;
    int updateCount_ = 0;
    std::string updateError_;   // why the last self-update failed, for the UI
    std::shared_ptr<TaskQueue> tasks_ = std::make_shared<TaskQueue>();   // from the worker threads
    int runningOperations_ = 0;
    bool backupRunning_ = false;    // from picking the file until it is done
    bool restoring_ = false;        // the data of an app is being replaced
    bool selfUpdating_ = false;
    bool installingUpdate_ = false;   // from here on the update can't go back to the page
    std::filesystem::path restoreZip_;   // picked by the user, waiting for their choice of apps
    UINT taskbarCreated_ = 0;
    HICON icon_ = nullptr;
    HICON badgeIcon_ = nullptr;
    std::map<std::string, std::wstring> strings_;   // tray and dialog texts in the UI language
    std::map<std::string, std::shared_ptr<std::atomic<bool>>> cancels_;
    bool pageReady_ = false;        // it said hello
    std::vector<std::string> waitingForPage_;
    bool creatingWebView_ = false;
    int creationFailures_ = 0;
    int webViewFailures_ = 0;        // in a row, within a minute of each other
    ULONGLONG lastWebViewFailure_ = 0;
    Microsoft::WRL::ComPtr<ICoreWebView2Controller> controller_;
    Microsoft::WRL::ComPtr<ICoreWebView2> webView_;
};

}  // namespace vitool
