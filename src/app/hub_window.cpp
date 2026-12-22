#include "app/hub_window.h"

#include <dwmapi.h>
#include <shobjidl.h>

#include <cmath>
#include <cwctype>
#include <thread>
#include <vector>

#include "app/resource.h"
#include "core/backup.h"
#include "core/executable_swap.h"
#include "core/packages.h"
#include "core/paths.h"
#include "core/processes.h"
#include "core/startup.h"
#include "core/text.h"
#include "core/ui_folder.h"
#include "version.h"

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

namespace vitool {
namespace {

constexpr UINT WM_APP_TASKS = WM_APP + 1;   // something is waiting in tasks_
constexpr UINT WM_APP_TRAY = WM_APP + 4;
constexpr UINT_PTR kTrayTimer = 1;
constexpr UINT_PTR kWebViewTimer = 2;
constexpr UINT kTrayRetryMs = 3000;
constexpr UINT kWebViewRetryMs = 1000;
constexpr int kMaxWebViewFailures = 3;
constexpr int kMaxCreationAttempts = 5;
constexpr UINT kTrayId = 1;
constexpr UINT kMenuOpen = 1;
constexpr UINT kMenuCheck = 2;
constexpr UINT kMenuQuit = 3;
constexpr wchar_t kSelfUpdatePrefix[] = L"https://github.com/VitomDev/Vitool-Box/releases/download/";
constexpr wchar_t kHost[] = L"hub.vitool";
constexpr wchar_t kStartPage[] = L"https://hub.vitool/index.html";

bool SystemUsesDarkMode() {
    DWORD value = 1;
    DWORD size = sizeof(value);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme",
                 RRF_RT_REG_DWORD, nullptr, &value, &size);
    return value == 0;
}

bool IsWebUrl(std::wstring_view url) {
    const auto lower = ToLower(url);
    return StartsWith(lower, L"https://") || StartsWith(lower, L"http://");
}

void OpenInBrowser(const std::wstring& url) {
    if (IsWebUrl(url)) ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

std::string Field(const JsonObject& object, const char* key) {
    const auto it = object.find(key);
    return it == object.end() ? std::string() : it->second;
}

// Runs task on the thread of the window that owns the queue.
void RunOnWindow(HWND window, const std::shared_ptr<TaskQueue>& tasks, std::function<void()> task) {
    tasks->Push(std::move(task));
    PostMessageW(window, WM_APP_TASKS, 0, 0);
}

std::string JoinUtf8(const std::vector<std::wstring>& items) {
    std::string result;
    for (const auto& item : items) result += (result.empty() ? "" : ",") + WideToUtf8(item);
    return result;
}

std::string Lines(const std::vector<std::filesystem::path>& paths) {
    std::string result;
    for (const auto& path : paths) result += WideToUtf8(path.wstring()) + "\n";
    return result;
}

// One per line: "app\terror".
std::string Lines(const std::vector<AppProblem>& problems) {
    std::string result;
    for (const auto& problem : problems) result += WideToUtf8(problem.app + L"\t" + problem.error + L"\n");
    return result;
}

// The fields of a message about restores that were cut off.
std::string InterruptedJson(const InterruptedRestores& found) {
    return R"("cutUndone":)" + JsonQuote(JoinUtf8(found.undone)) + R"(,"cutFinished":)" + JsonQuote(Lines(found.finished)) + R"(,"cutPending":)" +
           JsonQuote(Lines(found.pending)) + R"(,"cutAside":)" + JsonQuote(Lines(found.aside)) + R"(,"cutLeftovers":)" + JsonQuote(Lines(found.leftovers));
}

// The app icon with a dot in the corner: updates are waiting.
HICON MakeBadgeIcon(HICON base) {
    const int size = GetSystemMetrics(SM_CXSMICON);
    BITMAPINFO info{};
    info.bmiHeader = {sizeof(BITMAPINFOHEADER), size, -size, 1, 32, BI_RGB};
    void* bits = nullptr;
    HBITMAP color = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!color) return nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HGDIOBJ old = SelectObject(dc, color);
    DrawIconEx(dc, 0, 0, base, size, size, 0, nullptr, DI_NORMAL);
    SelectObject(dc, old);
    DeleteDC(dc);

    auto* pixels = static_cast<uint32_t*>(bits);
    const double radius = size * 0.24;
    const double center = size - radius - 0.5;
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            const double distance = std::hypot(x - center, y - center);
            if (distance <= radius + 1.2) pixels[y * size + x] = distance <= radius ? 0xFFE8485Au : 0xFFFFFFFFu;
        }
    }
    HBITMAP mask = CreateBitmap(size, size, 1, 1, nullptr);
    ICONINFO iconInfo{TRUE, 0, 0, mask, color};
    HICON icon = CreateIconIndirect(&iconInfo);
    DeleteObject(mask);
    DeleteObject(color);
    return icon;
}

std::filesystem::path PickZip(HWND owner, bool save, const std::wstring& suggestedName) {
    ComPtr<IFileDialog> dialog;
    if (FAILED(CoCreateInstance(save ? CLSID_FileSaveDialog : CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) {
        return {};
    }
    const COMDLG_FILTERSPEC filter[] = {{L"Zip", L"*.zip"}};
    dialog->SetFileTypes(1, filter);
    dialog->SetDefaultExtension(L"zip");
    if (save) dialog->SetFileName(suggestedName.c_str());
    if (FAILED(dialog->Show(owner))) return {};
    ComPtr<IShellItem> item;
    PWSTR path = nullptr;
    std::filesystem::path result;
    if (SUCCEEDED(dialog->GetResult(&item)) && SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) result = path;
    CoTaskMemFree(path);
    return result;
}

std::filesystem::path OwnExecutable() {
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    return path;
}

std::filesystem::path MovedExecutable() {
    auto path = OwnExecutable();
    return path += L".old";
}

// Closes an app the user agreed to close. Returns an error key if it is still
// there: it may be asking about something that is not saved.
std::wstring CloseApp(const InstalledApp& app) {
    switch (CloseProgramsIn(app.location)) {
        case CloseResult::Closed: return {};
        case CloseResult::StillOpen: return L"appOpen";
        case CloseResult::Busy: return L"appBusy";
        default: return L"closeFailed";
    }
}

// Another Vitool Box process has its main window up.
bool NewHubIsRunning() {
    struct Search { DWORD self; bool found; } search{GetCurrentProcessId(), false};
    EnumWindows([](HWND window, LPARAM data) -> BOOL {
        auto* search = reinterpret_cast<Search*>(data);
        wchar_t name[64]{};
        DWORD processId = 0;
        GetWindowThreadProcessId(window, &processId);
        if (processId != search->self && GetClassNameW(window, name, 64) && wcscmp(name, HubWindow::kClassName) == 0) {
            search->found = true;
            return FALSE;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&search));
    return search.found;
}

}  // namespace

bool HubWindow::Create(HINSTANCE instance, bool hidden, HANDLE instanceMutex, std::wstring_view commandLine) {
    instanceMutex_ = instanceMutex;
    if (const auto at = commandLine.find(kUpdateErrorArgument); at != std::wstring_view::npos) {
        // Only an error key such as "smartAppControl" or "installerCode|5".
        for (const wchar_t c : commandLine.substr(at + wcslen(kUpdateErrorArgument))) {
            if (!iswalnum(c) && c != L'|') break;
            updateError_ += static_cast<char>(c);
        }
    }
    // Left behind by the last self-update. Right after one, the old version is
    // still closing and holds its file for a moment: keep trying for a while.
    CleanDownloads();
    std::thread([] {
        std::error_code ignored;
        std::filesystem::remove(ExecutableCopy(OwnExecutable()), ignored);
        for (int attempt = 0; attempt < 30; ++attempt) {
            std::filesystem::remove(MovedExecutable(), ignored);
            if (!std::filesystem::exists(MovedExecutable(), ignored)) break;
            Sleep(1000);
        }
    }).detach();
    instance_ = instance;
    startedHidden_ = hidden;
    ApplyFirstRunDefaults();
    keepInTray_ = StartsWithWindows();
    groupIcons_ = GroupsTrayIcons();
    trayGroup_.onBalloon = [this](const std::wstring& title, const std::wstring& text, DWORD flags, HICON icon) {
        Notify(title, text, flags, icon);
    };
    trayGroup_.onOpenHub = [this] { ShowHub(); };
    taskbarCreated_ = RegisterWindowMessageW(L"TaskbarCreated");
    icon_ = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                          GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
    badgeIcon_ = MakeBadgeIcon(icon_);

    WNDCLASSEXW windowClass{sizeof(windowClass)};
    windowClass.lpfnWndProc = WindowProc;
    windowClass.hInstance = instance;
    windowClass.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(IDI_APP));
    windowClass.hIconSm = icon_;
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.lpszClassName = kClassName;
    darkMode_ = SystemUsesDarkMode();
    windowClass.hbrBackground = CreateSolidBrush(darkMode_ ? RGB(32, 32, 32) : RGB(243, 243, 243));
    if (!RegisterClassExW(&windowClass)) return false;

    // Centered on the primary monitor's work area, scaled to its DPI.
    RECT workArea{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0);
    const UINT dpi = GetDpiForSystem();
    const int width = std::min<int>(MulDiv(1120, static_cast<int>(dpi), 96), workArea.right - workArea.left);
    const int height = std::min<int>(MulDiv(760, static_cast<int>(dpi), 96), workArea.bottom - workArea.top);
    const int x = workArea.left + (workArea.right - workArea.left - width) / 2;
    const int y = workArea.top + (workArea.bottom - workArea.top - height) / 2;

    window_ = CreateWindowExW(0, kClassName, L"Vitool Box", WS_OVERLAPPEDWINDOW, x, y, width, height, nullptr, nullptr, instance, this);
    if (!window_) return false;

    const BOOL dark = darkMode_;
    DwmSetWindowAttribute(window_, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
    if (!hidden) ShowWindow(window_, SW_SHOWNORMAL);
    SetTrayVisible(keepInTray_ || groupIcons_);
    if (groupIcons_) trayGroup_.Start(instance, darkMode_);
    CreateWebView();
    RecoverInterruptedRestores();
    return true;
}

LRESULT CALLBACK HubWindow::WindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_NCCREATE) {
        auto* self = static_cast<HubWindow*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
        self->window_ = window;
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    auto* self = reinterpret_cast<HubWindow*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    return self ? self->HandleMessage(message, wParam, lParam) : DefWindowProcW(window, message, wParam, lParam);
}

LRESULT HubWindow::HandleMessage(UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == taskbarCreated_ && trayWanted_) {
        // Explorer restarted: the icon has to be added again.
        trayVisible_ = false;
        SetTrayVisible(true);
        return 0;
    }
    switch (message) {
        case kShowMessage:
            ShowHub();
            return 0;
        case kQuitMessage:
            if (runningOperations_ == 0 && !backupRunning_ && !selfUpdating_) DestroyWindow(window_);
            return 0;
        case WM_APP_TRAY:
            switch (LOWORD(lParam)) {
                case NIN_SELECT:
                case NIN_KEYSELECT:
                    OnTrayClick();
                    break;
                case NIN_BALLOONTIMEOUT:
                case NIN_BALLOONHIDE:
                    trayGroup_.ForwardBalloon(LOWORD(lParam));
                    break;
                case NIN_BALLOONUSERCLICK:
                    if (trayGroup_.ForwardBalloon(NIN_BALLOONUSERCLICK)) break;
                    ShowHub();
                    Post(R"({"type":"showUpdates"})");
                    break;
                case WM_CONTEXTMENU:
                    ShowTrayMenu();
                    break;
            }
            return 0;
        case WM_COMMAND:
            if (LOWORD(wParam) == kMenuOpen) ShowHub();
            if (LOWORD(wParam) == kMenuCheck) Post(R"({"type":"checkUpdates"})");
            if (LOWORD(wParam) == kMenuQuit) Quit();
            return 0;
        case WM_SIZE:
            ResizeWebView();
            return 0;
        case WM_MOVE:
            // An open dropdown is a separate popup: it stays behind on screen
            // unless WebView2 hears about the move and the page closes it.
            if (controller_) controller_->NotifyParentWindowPositionChanged();
            Post(R"({"type":"closePopups"})");
            return 0;
        case WM_NCLBUTTONDOWN:
            // A click on the title bar or its buttons never reaches the page.
            Post(R"({"type":"closePopups"})");
            break;
        case WM_DPICHANGED: {
            const auto* suggested = reinterpret_cast<const RECT*>(lParam);
            SetWindowPos(window_, nullptr, suggested->left, suggested->top, suggested->right - suggested->left,
                         suggested->bottom - suggested->top, SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        case WM_GETMINMAXINFO: {
            const UINT dpi = GetDpiForWindow(window_);
            auto* info = reinterpret_cast<MINMAXINFO*>(lParam);
            info->ptMinTrackSize = {MulDiv(560, static_cast<int>(dpi), 96), MulDiv(480, static_cast<int>(dpi), 96)};
            return 0;
        }
        case WM_SETTINGCHANGE:
            if (lParam && wcscmp(reinterpret_cast<const wchar_t*>(lParam), L"ImmersiveColorSet") == 0) {
                darkMode_ = SystemUsesDarkMode();
                const BOOL dark = darkMode_;
                DwmSetWindowAttribute(window_, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
                trayGroup_.SetDarkMode(darkMode_);
            }
            return 0;
        case WM_APP_TASKS:
            tasks_->Run();
            return 0;
        case WM_TIMER:
            if (wParam == kTrayTimer) {
                KillTimer(window_, kTrayTimer);
                if (trayWanted_) SetTrayVisible(true);
            } else if (wParam == kWebViewTimer) {
                KillTimer(window_, kWebViewTimer);
                CreateWebView();
            }
            return 0;
        case WM_CLOSE:
            if (keepInTray_ || groupIcons_) {
                ShowWindow(window_, SW_HIDE);
                if (controller_) controller_->put_IsVisible(FALSE);
                return 0;
            }
            Quit();
            return 0;
        case WM_QUERYENDSESSION:
            return !restoring_;
        case WM_ENDSESSION:
            // Windows is shutting down, or an installer asked Vitool Box to
            // close (Restart Manager): quit even when kept in the tray.
            if (!wParam) return 0;
            // Asked not to, but the user went on: use the seconds there are.
            for (int attempt = 0; restoring_ && attempt < 80; ++attempt) {
                Sleep(50);
                tasks_->Run();
            }
            DestroyWindow(window_);
            return 0;
        case WM_DESTROY:
            trayGroup_.Stop();
            SetTrayVisible(false);
            if (controller_) controller_->Close();
            if (instanceMutex_) CloseHandle(instanceMutex_);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(window_, message, wParam, lParam);
}

void HubWindow::CreateWebView() {
    if (creatingWebView_ || controller_ || installingUpdate_) return;
    creatingWebView_ = true;
    const auto userData = DataDir() / L"WebView2";
    const HRESULT started = CreateCoreWebView2EnvironmentWithOptions(nullptr, userData.c_str(), nullptr,
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [this](HRESULT result, ICoreWebView2Environment* environment) -> HRESULT {
                if (FAILED(result) || !environment) {
                    WebViewCreationFailed();
                    return S_OK;
                }
                const HRESULT requested = environment->CreateCoreWebView2Controller(window_,
                    Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                        [this](HRESULT result, ICoreWebView2Controller* controller) -> HRESULT {
                            if (FAILED(result) || !controller) {
                                WebViewCreationFailed();
                                return S_OK;
                            }
                            creatingWebView_ = false;
                            creationFailures_ = 0;
                            if (installingUpdate_) {   // it would hold the files the installer replaces
                                controller->Close();
                                return S_OK;
                            }
                            controller_ = controller;
                            controller_->get_CoreWebView2(&webView_);

                            ComPtr<ICoreWebView2Controller2> controller2;
                            if (SUCCEEDED(controller_.As(&controller2))) {
                                const COREWEBVIEW2_COLOR background = darkMode_ ? COREWEBVIEW2_COLOR{255, 32, 32, 32}
                                                                                : COREWEBVIEW2_COLOR{255, 243, 243, 243};
                                controller2->put_DefaultBackgroundColor(background);
                            }

                            ComPtr<ICoreWebView2Settings> settings;
                            webView_->get_Settings(&settings);
                            settings->put_IsStatusBarEnabled(FALSE);
                            settings->put_IsZoomControlEnabled(FALSE);
#ifdef NDEBUG
                            settings->put_AreDevToolsEnabled(FALSE);
                            settings->put_AreDefaultContextMenusEnabled(FALSE);
#endif

                            ComPtr<ICoreWebView2_3> webView3;
                            if (SUCCEEDED(webView_.As(&webView3))) {
                                webView3->SetVirtualHostNameToFolderMapping(kHost, (ExecutableDir() / L"ui").c_str(),
                                                                            COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_DENY_CORS);
                            }

                            // Anything outside the hub page opens in the user's browser.
                            webView_->add_NavigationStarting(
                                Callback<ICoreWebView2NavigationStartingEventHandler>(
                                    [](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) -> HRESULT {
                                        LPWSTR uri = nullptr;
                                        args->get_Uri(&uri);
                                        const std::wstring target = uri ? uri : L"";
                                        CoTaskMemFree(uri);
                                        if (!StartsWith(target, L"https://hub.vitool/")) {
                                            args->put_Cancel(TRUE);
                                            OpenInBrowser(target);
                                        }
                                        return S_OK;
                                    }).Get(),
                                nullptr);
                            webView_->add_NewWindowRequested(
                                Callback<ICoreWebView2NewWindowRequestedEventHandler>(
                                    [](ICoreWebView2*, ICoreWebView2NewWindowRequestedEventArgs* args) -> HRESULT {
                                        LPWSTR uri = nullptr;
                                        args->get_Uri(&uri);
                                        args->put_Handled(TRUE);
                                        if (uri) OpenInBrowser(uri);
                                        CoTaskMemFree(uri);
                                        return S_OK;
                                    }).Get(),
                                nullptr);
                            webView_->add_WebMessageReceived(
                                Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                                    [this](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                                        LPWSTR source = nullptr;
                                        args->get_Source(&source);
                                        const bool fromHub = source && StartsWith(source, L"https://hub.vitool/");
                                        CoTaskMemFree(source);
                                        LPWSTR message = nullptr;
                                        if (fromHub && SUCCEEDED(args->get_WebMessageAsJson(&message)) && message) {
                                            OnWebMessage(WideToUtf8(message));
                                        }
                                        CoTaskMemFree(message);
                                        return S_OK;
                                    }).Get(),
                                nullptr);

                            webView_->add_ProcessFailed(
                                Callback<ICoreWebView2ProcessFailedEventHandler>(
                                    [this](ICoreWebView2*, ICoreWebView2ProcessFailedEventArgs* args) -> HRESULT {
                                        COREWEBVIEW2_PROCESS_FAILED_KIND kind{};
                                        // The view cannot be closed from inside its own event.
                                        if (SUCCEEDED(args->get_ProcessFailedKind(&kind))) {
                                            RunOnWindow(window_, tasks_, [this, kind] { OnWebViewFailed(kind); });
                                        }
                                        return S_OK;
                                    }).Get(),
                                nullptr);

                            // A hidden page lets the UI know it runs in the background.
                            controller_->put_IsVisible(IsWindowVisible(window_));
                            ResizeWebView();
                            webView_->Navigate(kStartPage);
                            return S_OK;
                        }).Get());
                if (FAILED(requested)) WebViewCreationFailed();
                return S_OK;
            }).Get());
    if (FAILED(started)) WebViewCreationFailed();
}

void HubWindow::WebViewCreationFailed() {
    creatingWebView_ = false;
    if (installingUpdate_) return;
    // A browser process that is still closing can hold the profile: try again.
    if (++creationFailures_ < kMaxCreationAttempts) {
        SetTimer(window_, kWebViewTimer, kWebViewRetryMs, nullptr);
        return;
    }
    creationFailures_ = 0;   // showing the window starts over
    MessageBoxW(window_, L"Vitool Box could not start its window (WebView2).", L"Vitool Box", MB_ICONERROR);
}

void HubWindow::CloseWebView() {
    if (controller_) controller_->Close();
    controller_.Reset();
    webView_.Reset();
    pageReady_ = false;
}

// WebView2 restarts its GPU and helper processes by itself. Without the
// renderer the page has to be loaded again; without the browser process, the
// whole view has to be created again.
void HubWindow::OnWebViewFailed(COREWEBVIEW2_PROCESS_FAILED_KIND kind) {
    const bool browser = kind == COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED;
    if (!webView_ || (!browser && kind != COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_EXITED)) return;
    const ULONGLONG now = GetTickCount64();
    webViewFailures_ = now - lastWebViewFailure_ < 60 * 1000 ? webViewFailures_ + 1 : 1;
    lastWebViewFailure_ = now;
    pageReady_ = false;
    if (webViewFailures_ > kMaxWebViewFailures) {
        // It keeps failing: leave it until the window is shown again.
        CloseWebView();
    } else if (browser) {
        CloseWebView();
        SetTimer(window_, kWebViewTimer, kWebViewRetryMs, nullptr);
    } else if (FAILED(webView_->Reload())) {
        CloseWebView();
        SetTimer(window_, kWebViewTimer, kWebViewRetryMs, nullptr);
    }
}

void HubWindow::ResizeWebView() {
    if (!controller_) return;
    RECT bounds{};
    GetClientRect(window_, &bounds);
    controller_->put_Bounds(bounds);
}

void HubWindow::Post(const std::string& json) {
    if (webView_) webView_->PostWebMessageAsJson(Utf8ToWide(json).c_str());
}

void HubWindow::OnWebMessage(const std::string& json) {
    const auto message = ParseFlatObject(json);
    if (!message) return;
    const auto type = Field(*message, "type");
    const auto appId = Field(*message, "appId");

    if (type == "hello") {
        Post(R"({"type":"hello","version":)" + JsonQuote(VITOOL_VERSION_STRING) + R"(,"startup":)" + JsonQuote(keepInTray_ ? "1" : "0") +
             R"(,"hidden":)" + JsonQuote(startedHidden_ ? "1" : "0") + R"(,"group":)" + JsonQuote(groupIcons_ ? "1" : "0") +
             R"(,"restoring":)" + JsonQuote(restoring_ ? "1" : "0") + R"(,"updateError":)" + JsonQuote(updateError_) + "}");
        pageReady_ = true;
        for (const auto& waiting : waitingForPage_) Post(waiting);
        waitingForPage_.clear();
        // Only for this page: one loaded again after a failure doesn't get them.
        updateError_.clear();
        startedHidden_ = false;
    } else if (type == "openSmartAppControl") {
        // Windows Security, on the Smart App Control page.
        ShellExecuteW(window_, L"open", L"windowsdefender://smartapp", nullptr, nullptr, SW_SHOWNORMAL);
    } else if (type == "strings") {
        for (const char* key : {"closeBusy", "restoring", "trayOpen", "trayCheck", "trayQuit", "trayTip", "groupHint"}) {
            strings_[key] = Utf8ToWide(Field(*message, key));
        }
        trayGroup_.SetTexts(strings_["trayOpen"], strings_["groupHint"]);
        UpdateTrayIcon();
    } else if (type == "startup") {
        const bool enabled = Field(*message, "enabled") == "1";
        if (SetStartWithWindows(enabled)) keepInTray_ = enabled;
        SetTrayVisible(keepInTray_ || groupIcons_);
        Post(R"({"type":"startup","enabled":)" + JsonQuote(keepInTray_ ? "1" : "0") + "}");
    } else if (type == "group") {
        SetGroupIcons(Field(*message, "enabled") == "1");
    } else if (type == "updates") {
        updateCount_ = std::atoi(Field(*message, "count").c_str());
        strings_["trayTip"] = Utf8ToWide(Field(*message, "tip"));
        UpdateTrayIcon();
    } else if (type == "notify") {
        trayGroup_.ClearBalloon();
        Notify(Utf8ToWide(Field(*message, "title")), Utf8ToWide(Field(*message, "text")));
    } else if (type == "state") {
        // "ids" is a comma-separated list of AppIds.
        std::string apps;
        const auto ids = Field(*message, "ids");
        size_t start = 0;
        while (start <= ids.size()) {
            auto end = ids.find(',', start);
            if (end == std::string::npos) end = ids.size();
            const auto id = ids.substr(start, end - start);
            if (const auto installed = FindInstalled(Utf8ToWide(id))) {
                if (!apps.empty()) apps += ',';
                apps += JsonQuote(id) + R"(:{"version":)" + JsonQuote(WideToUtf8(installed->version)) + "}";
            }
            start = end + 1;
        }
        Post(R"({"type":"state","apps":{)" + apps + "}}");
    } else if (type == "install" || type == "uninstall") {
        StartOperation(*message, type == "install");
    } else if (type == "cancel") {
        if (const auto it = cancels_.find(appId); it != cancels_.end()) *it->second = true;
    } else if (type == "selfUpdate") {
        for (const char* key : {"updTitle", "updSubtitle", "updDownload", "updInstall", "updOpen"}) strings_[key] = Utf8ToWide(Field(*message, key));
        StartSelfUpdateOperation(Utf8ToWide(Field(*message, "url")), Field(*message, "sha256"), Utf8ToWide(Field(*message, "fileName")));
    } else if (type == "launch") {
        const auto installed = FindInstalled(Utf8ToWide(appId));
        const auto exe = Utf8ToWide(Field(*message, "exe"));
        if (installed && !installed->location.empty() && IsSafeFileName(exe)) {
            const auto program = installed->location / exe;
            ShellExecuteW(window_, L"open", program.c_str(), nullptr, installed->location.c_str(), SW_SHOWNORMAL);
        }
    } else if (type == "openFolder") {
        const auto installed = FindInstalled(Utf8ToWide(appId));
        std::error_code ignored;
        if (installed && std::filesystem::is_directory(installed->location, ignored)) {
            ShellExecuteW(window_, L"open", installed->location.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
    } else if (type == "size") {
        // Walking the folder can take a moment: off the UI thread.
        std::thread([this, window = window_, tasks = tasks_, appId] {
            const auto installed = FindInstalled(Utf8ToWide(appId));
            if (!installed || installed->location.empty()) return;
            const auto json = R"({"type":"size","appId":)" + JsonQuote(appId) + R"(,"bytes":")" +
                              std::to_string(FolderSize(installed->location)) + "\"}";
            RunOnWindow(window, tasks, [this, json] { Post(json); });
        }).detach();
    } else if (type == "backup") {
        StartBackup(Field(*message, "spec"), Field(*message, "installed"));
    } else if (type == "restore") {
        OpenBackup(Field(*message, "spec"));
    } else if (type == "restoreApps") {
        StartRestore(Field(*message, "spec"));
    } else if (type == "openUrl") {
        OpenInBrowser(Utf8ToWide(Field(*message, "url")));
    }
}

void HubWindow::StartOperation(const JsonObject& message, bool install) {
    const auto appId = Field(message, "appId");
    const auto url = Utf8ToWide(Field(message, "url"));
    const auto sha256 = Field(message, "sha256");
    const auto fileName = Utf8ToWide(Field(message, "fileName"));
    const auto exe = Utf8ToWide(Field(message, "exe"));
    const bool closeApp = Field(message, "closeApp") == "1";
    if (backupRunning_ || selfUpdating_) {
        // Installing writes to the same places a backup reads and a restore replaces.
        Post(R"({"type":"done","appId":)" + JsonQuote(appId) + R"(,"action":)" + JsonQuote(install ? "install" : "uninstall") + R"(,"error":"busy"})");
        return;
    }
    // The page that started the other one may be gone: it was loaded again.
    if (cancels_.contains(appId)) {
        Post(R"({"type":"done","appId":)" + JsonQuote(appId) + R"(,"action":)" + JsonQuote(install ? "install" : "uninstall") + R"(,"error":"busyApps"})");
        return;
    }
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    cancels_[appId] = cancel;
    ++runningOperations_;
    std::thread([=, this, window = window_, tasks = tasks_] {
        const auto post = [&](const std::string& json) { RunOnWindow(window, tasks, [this, json] { Post(json); }); };
        const auto finish = [&](const std::string& json) {
            RunOnWindow(window, tasks, [this, json, appId] {
                --runningOperations_;
                cancels_.erase(appId);
                Post(json);
            });
        };
        const auto id = Utf8ToWide(appId);
        const std::string action = install ? "install" : "uninstall";
        std::wstring error;

        // An installer can't replace the files of a program that is open.
        bool reopen = false;
        if (const auto installed = FindInstalled(id); installed && IsRunningFrom(installed->location)) {
            if (!closeApp) {
                finish(R"({"type":"running","appId":)" + JsonQuote(appId) + R"(,"action":)" + JsonQuote(action) + "}");
                return;
            }
            error = CloseApp(*installed);
            reopen = install;
        }

        if (error.empty() && install) {
            int lastPercent = -1;
            error = InstallApp(id, url, sha256, fileName, [&](uint64_t received, uint64_t total) {
                const int percent = total ? static_cast<int>(received * 100 / total) : -1;
                if (percent != lastPercent) {
                    lastPercent = percent;
                    post(R"({"type":"progress","appId":)" + JsonQuote(appId) + R"(,"percent":")" + std::to_string(percent) + "\"}");
                }
                return !*cancel;
            });
        } else if (error.empty()) {
            error = UninstallApp(id);
        }

        if (error.empty() && reopen && IsSafeFileName(exe)) {
            // Some installers start their app again by themselves.
            Sleep(1500);
            if (const auto installed = FindInstalled(id); installed && !IsRunningFrom(installed->location)) {
                const auto program = installed->location / exe;
                ShellExecuteW(nullptr, L"open", program.c_str(), nullptr, installed->location.c_str(), SW_SHOWNORMAL);
            }
        }
        finish(R"({"type":"done","appId":)" + JsonQuote(appId) + R"(,"action":)" + JsonQuote(action) + R"(,"error":)" +
               JsonQuote(WideToUtf8(error)) + "}");
    }).detach();
}

void HubWindow::StartSelfUpdateOperation(std::wstring url, std::string sha256, std::wstring fileName) {
    if (!StartsWith(url, kSelfUpdatePrefix)) {
        Post(R"({"type":"done","appId":"hub","action":"selfUpdate","error":"notHubRelease"})");
        return;
    }
    if (selfUpdating_) return;
    if (backupRunning_ || runningOperations_ > 0) {
        // Updating ends this process, and it would leave the settings, or an app, halfway.
        Post(R"({"type":"done","appId":"hub","action":"selfUpdate","error":)" + JsonQuote(backupRunning_ ? "busy" : "busyApps") + "}");
        return;
    }
    selfUpdating_ = true;
    // The floating card takes over from the main window until the new version is up.
    if (updateWindow_.Create(instance_, darkMode_, strings_["updTitle"], strings_["updSubtitle"])) {
        updateWindow_.SetProgress(0, strings_["updDownload"]);
        ShowWindow(window_, SW_HIDE);
    }
    std::thread([=, this, window = window_, tasks = tasks_] {
        VerifiedSetup setup;
        int lastPercent = -1;
        const auto error = DownloadSelfUpdate(url, sha256, fileName, [&](uint64_t received, uint64_t total) {
            const int percent = total ? static_cast<int>(received * 100 / total) : 0;
            if (percent != lastPercent) {
                lastPercent = percent;
                RunOnWindow(window, tasks, [this, percent] { updateWindow_.SetProgress(percent * 0.75, strings_["updDownload"]); });
            }
            return true;
        }, setup);
        RunOnWindow(window, tasks, [this, setup, error] {
            if (error.empty()) {
                InstallSelfUpdate(setup);
            } else {
                FinishSelfUpdate(false, error);
            }
        });
    }).detach();
}

void HubWindow::InstallSelfUpdate(const VerifiedSetup& setup) {
    updateWindow_.Creep(75, 96, strings_["updInstall"]);
    // Let go of everything the installer replaces or waits for: the running
    // executable, the UI files and the single-instance mutex.
    if (!MoveExecutableAside(OwnExecutable(), MovedExecutable())) {
        FinishSelfUpdate(false, L"saveFailed");
        return;
    }
    installingUpdate_ = true;
    KillTimer(window_, kWebViewTimer);
    CloseWebView();
    if (instanceMutex_) {
        ReleaseMutex(instanceMutex_);
        CloseHandle(instanceMutex_);
        instanceMutex_ = nullptr;
    }
    trayGroup_.Stop();
    SetTrayVisible(false);
    std::thread([this, window = window_, tasks = tasks_, setup] {
        const auto error = RunSelfUpdate(setup);
        RunOnWindow(window, tasks, [this, error] { FinishSelfUpdate(error.empty(), error); });
    }).detach();
}

void HubWindow::FinishSelfUpdate(bool installed, const std::wstring& error) {
    if (!installingUpdate_) {
        // It didn't get to the installer: nothing was touched, carry on and say why.
        selfUpdating_ = false;
        updateWindow_.Close();
        if (!webView_) updateError_ = WideToUtf8(error);   // the page is being created again: its "hello" gets it
        Post(R"({"type":"done","appId":"hub","action":"selfUpdate","error":)" + JsonQuote(WideToUtf8(error)) + "}");
        ShowHub();
        return;
    }
    if (installed) {
        updateWindow_.SetProgress(100, strings_["updOpen"]);
    } else {
        // Put the old version back and start it again, telling it why so its
        // banner can explain (Smart App Control, for one, blocks the installer).
        // Setup may have written its executable, or even its UI, before failing.
        RestoreExecutable(OwnExecutable(), MovedExecutable());
        RestoreOldUi(ExecutableDir());
        const std::wstring arguments = std::wstring(kUpdateErrorArgument) + (error.empty() ? L"installerStart" : error);
        ShellExecuteW(nullptr, L"open", OwnExecutable().c_str(), arguments.c_str(), nullptr, SW_SHOWNORMAL);
    }
    std::thread([this, window = window_, tasks = tasks_, installed] {
        // The installer starts the new version; stay until its window is up.
        for (int attempt = 0; installed && attempt < 75 && !NewHubIsRunning(); ++attempt) Sleep(200);
        Sleep(installed ? 600 : 0);
        RunOnWindow(window, tasks, [this] { DestroyWindow(window_); });
    }).detach();
}

// Why a backup or a restore can't start now, as an error key.
std::string HubWindow::WhyNoBackup() const {
    if (backupRunning_ || selfUpdating_) return "busy";
    return runningOperations_ > 0 ? "busyApps" : "";
}

// While apps are being restored Windows is asked not to shut down, and shows
// the user why. If they do it anyway, the next start puts things back.
void HubWindow::SetRestoring(bool restoring) {
    restoring_ = restoring;
    if (restoring) ShutdownBlockReasonCreate(window_, RestoringText().c_str());
    else ShutdownBlockReasonDestroy(window_);
}

std::wstring HubWindow::RestoringText() {
    const auto& text = strings_["restoring"];
    return text.empty() ? std::wstring(L"Vitool Box is restoring the data of your apps. Wait until it finishes.") : text;
}

// Puts back what a restore that was cut off left halfway.
void HubWindow::RecoverInterruptedRestores() {
    backupRunning_ = true;
    ++runningOperations_;
    SetRestoring(true);
    std::thread([this, window = window_, tasks = tasks_] {
        const auto found = RecoverRestores(UserPlaces());
        const auto json = R"({"type":"restoreInterrupted",)" + InterruptedJson(found) + "}";
        RunOnWindow(window, tasks, [this, json] { FinishBackup(json); });
    }).detach();
}

void HubWindow::StartBackup(const std::string& spec, const std::string& installedIds) {
    if (const auto error = WhyNoBackup(); !error.empty()) {
        Post(R"({"type":"backupDone","error":)" + JsonQuote(error) + "}");
        return;
    }
    backupRunning_ = true;
    SYSTEMTIME now{};
    GetLocalTime(&now);
    wchar_t name[64];
    swprintf_s(name, L"Vitool Box settings %04u-%02u-%02u.zip", now.wYear, now.wMonth, now.wDay);
    const auto zip = PickZip(window_, true, name);
    if (zip.empty()) {
        backupRunning_ = false;
        Post(R"({"type":"backupDone","cancelled":"1"})");
        return;
    }
    ++runningOperations_;
    std::thread([=, this, window = window_, tasks = tasks_] {
        // "installed" is a comma-separated list of AppIds.
        std::vector<std::wstring> installed;
        const auto ids = Utf8ToWide(installedIds);
        for (size_t start = 0; start < ids.size();) {
            auto end = ids.find(L',', start);
            if (end == std::wstring::npos) end = ids.size();
            installed.push_back(ids.substr(start, end - start));
            start = end + 1;
        }
        const auto result = BackupSettings(ParseBackupSpec(Utf8ToWide(spec)), installed, zip, UserPlaces());
        const auto json = R"({"type":"backupDone","error":)" + JsonQuote(WideToUtf8(result.error)) + R"(,"apps":)" +
                          JsonQuote(JoinUtf8(result.saved)) + R"(,"failed":)" + JsonQuote(Lines(result.failed)) + "}";
        RunOnWindow(window, tasks, [this, json] { FinishBackup(json); });
    }).detach();
}

void HubWindow::OpenBackup(const std::string& spec) {
    if (const auto error = WhyNoBackup(); !error.empty()) {
        Post(R"({"type":"restoreFound","error":)" + JsonQuote(error) + "}");
        return;
    }
    backupRunning_ = true;
    restoreZip_ = PickZip(window_, false, L"");
    if (restoreZip_.empty()) {
        backupRunning_ = false;
        Post(R"({"type":"restoreFound","cancelled":"1"})");
        return;
    }
    ++runningOperations_;
    std::thread([this, window = window_, tasks = tasks_, spec, zip = restoreZip_] {
        const auto contents = InspectBackup(zip, ParseBackupSpec(Utf8ToWide(spec)), UserPlaces());
        const auto json = R"({"type":"restoreFound","error":)" + JsonQuote(WideToUtf8(contents.error)) + R"(,"apps":)" +
                          JsonQuote(JoinUtf8(contents.apps)) + R"(,"data":)" + JsonQuote(JoinUtf8(contents.withData)) + R"(,"installed":)" +
                          JsonQuote(JoinUtf8(contents.installed)) + R"(,"date":")" + std::to_string(contents.madeAt) + "\"}";
        RunOnWindow(window, tasks, [this, json] { FinishBackup(json); });
    }).detach();
}

void HubWindow::StartRestore(const std::string& spec) {
    const auto error = restoreZip_.empty() ? std::string("unknown") : WhyNoBackup();
    if (!error.empty()) {
        Post(R"({"type":"restoreDone","error":)" + JsonQuote(error) + "}");
        return;
    }
    backupRunning_ = true;
    ++runningOperations_;
    SetRestoring(true);
    std::thread([this, window = window_, tasks = tasks_, spec, zip = std::move(restoreZip_)] {
        // An open app would write its old settings back when it quits: close it
        // first and start it again afterwards. One that stays open is left alone.
        bool reopen = false;
        const auto result = RestoreSettings(zip, ParseBackupSpec(Utf8ToWide(spec)), UserPlaces(),
            [&](const BackupApp& app) -> std::wstring {
                const auto installed = FindInstalled(app.appId);
                reopen = installed && IsRunningFrom(installed->location);
                return reopen ? CloseApp(*installed) : std::wstring();
            },
            [&](const BackupApp& app) {
                const auto installed = FindInstalled(app.appId);
                if (!reopen || !installed || app.exe.empty()) return;
                const auto program = installed->location / app.exe;
                ShellExecuteW(nullptr, L"open", program.c_str(), nullptr, installed->location.c_str(), SW_SHOWNORMAL);
            });
        const auto json = R"({"type":"restoreDone","error":)" + JsonQuote(WideToUtf8(result.error)) + R"(,"apps":)" +
                          JsonQuote(JoinUtf8(result.restored)) + R"(,"failed":)" + JsonQuote(Lines(result.failed)) + R"(,"kept":)" +
                          JsonQuote(Lines(result.kept)) + R"(,"aside":)" + JsonQuote(Lines(result.aside)) + "," +
                          InterruptedJson(result.interrupted) + R"(,"installed":)" + JsonQuote(JoinUtf8(result.installed)) + "}";
        RunOnWindow(window, tasks, [this, json] { FinishBackup(json); });
    }).detach();
    restoreZip_.clear();
}

void HubWindow::FinishBackup(const std::string& json) {
    --runningOperations_;
    backupRunning_ = false;
    SetRestoring(false);
    // The page can be loading, for the first time or after a failure: what
    // happened to the user's data must not be lost.
    if (pageReady_) Post(json);
    else waitingForPage_.push_back(json);
}

void HubWindow::ShowHub() {
    ShowWindow(window_, IsIconic(window_) ? SW_RESTORE : SW_SHOW);
    if (controller_) controller_->put_IsVisible(TRUE);
    CreateWebView();   // only if it was lost
    SetForegroundWindow(window_);
}

void HubWindow::Quit() {
    if (restoring_) {
        MessageBoxW(window_, RestoringText().c_str(), L"Vitool Box", MB_OK | MB_ICONINFORMATION);
        return;
    }
    // Quitting would cut an installer off halfway.
    if (runningOperations_ > 0) {
        const auto text = strings_["closeBusy"].empty() ? std::wstring(L"An app is still being installed or removed. Close Vitool Box anyway?")
                                                        : strings_["closeBusy"];
        if (MessageBoxW(window_, text.c_str(), L"Vitool Box", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) return;
    }
    DestroyWindow(window_);
}

void HubWindow::SetTrayVisible(bool visible) {
    trayWanted_ = visible;
    NOTIFYICONDATAW data{sizeof(data)};
    data.hWnd = window_;
    data.uID = kTrayId;
    if (!visible) {
        if (trayVisible_) Shell_NotifyIconW(NIM_DELETE, &data);
        trayVisible_ = false;
        return;
    }
    if (trayVisible_) return;
    data.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    data.uCallbackMessage = WM_APP_TRAY;
    data.hIcon = icon_;
    wcscpy_s(data.szTip, L"Vitool Box");
    // When Windows starts the taskbar can be missing or too busy to answer in
    // time. It may have added the icon anyway: then only NIM_MODIFY works.
    if (Shell_NotifyIconW(NIM_ADD, &data) || Shell_NotifyIconW(NIM_MODIFY, &data)) {
        data.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &data);
        trayVisible_ = true;
        UpdateTrayIcon();
    } else {
        SetTimer(window_, kTrayTimer, kTrayRetryMs, nullptr);
    }
}

void HubWindow::SetGroupIcons(bool enabled) {
    if (SetGroupTrayIcons(enabled)) groupIcons_ = enabled;
    SetTrayVisible(keepInTray_ || groupIcons_);
    if (groupIcons_) trayGroup_.Start(instance_, darkMode_);
    else trayGroup_.Stop();
    Post(R"({"type":"group","enabled":)" + JsonQuote(groupIcons_ ? "1" : "0") + "}");
}

// Con los iconos agrupados, pinchar el de Vitool Box abre el panel con las apps.
void HubWindow::OnTrayClick() {
    if (!groupIcons_ || trayGroup_.Empty()) {
        ShowHub();
        return;
    }
    NOTIFYICONIDENTIFIER icon{sizeof(icon)};
    icon.hWnd = window_;
    icon.uID = kTrayId;
    RECT anchor{};
    if (FAILED(Shell_NotifyIconGetRect(&icon, &anchor))) {
        POINT cursor{};
        GetCursorPos(&cursor);
        anchor = {cursor.x, cursor.y, cursor.x, cursor.y};
    }
    trayGroup_.ShowPanel(anchor);
}

void HubWindow::UpdateTrayIcon() {
    if (!trayVisible_) return;
    NOTIFYICONDATAW data{sizeof(data)};
    data.hWnd = window_;
    data.uID = kTrayId;
    data.uFlags = NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    data.hIcon = updateCount_ > 0 && badgeIcon_ ? badgeIcon_ : icon_;
    const auto& tip = strings_["trayTip"];
    wcsncpy_s(data.szTip, tip.empty() ? L"Vitool Box" : tip.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &data);
}

void HubWindow::ShowTrayMenu() {
    auto text = [this](const char* key, const wchar_t* fallback) {
        const auto& value = strings_[key];
        return value.empty() ? std::wstring(fallback) : value;
    };
    const auto open = text("trayOpen", L"Open Vitool Box");
    const auto check = text("trayCheck", L"Check for updates");
    const auto quit = text("trayQuit", L"Quit");
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, kMenuOpen, open.c_str());
    AppendMenuW(menu, MF_STRING, kMenuCheck, check.c_str());
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kMenuQuit, quit.c_str());
    SetMenuDefaultItem(menu, kMenuOpen, FALSE);
    POINT cursor{};
    GetCursorPos(&cursor);
    SetForegroundWindow(window_);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, cursor.x, cursor.y, 0, window_, nullptr);
    DestroyMenu(menu);
}

void HubWindow::Notify(const std::wstring& title, const std::wstring& text, DWORD flags, HICON icon) {
    if (!trayVisible_) return;
    NOTIFYICONDATAW data{sizeof(data)};
    data.hWnd = window_;
    data.uID = kTrayId;
    data.uFlags = NIF_INFO;
    data.dwInfoFlags = flags;
    data.hBalloonIcon = icon ? icon : LoadIconW(instance_, MAKEINTRESOURCEW(IDI_APP));
    wcsncpy_s(data.szInfoTitle, title.c_str(), _TRUNCATE);
    wcsncpy_s(data.szInfo, text.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &data);
}

}  // namespace vitool
