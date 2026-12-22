#include <windows.h>
#include <objbase.h>
#include <shellapi.h>

#include <WebView2.h>

#include "app/hub_window.h"
#include "core/startup.h"

namespace {

constexpr wchar_t kMutexName[] = L"VitomDev.VitoolBox.SingleInstance";
constexpr wchar_t kWebView2Download[] = L"https://developer.microsoft.com/microsoft-edge/webview2/";

bool HasWebView2Runtime() {
    LPWSTR version = nullptr;
    const bool found = SUCCEEDED(GetAvailableCoreWebView2BrowserVersionString(nullptr, &version)) && version;
    CoTaskMemFree(version);
    return found;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR commandLine, int) {
    const bool background = commandLine && wcsstr(commandLine, vitool::kBackgroundArgument);
    HANDLE mutex = CreateMutexW(nullptr, TRUE, kMutexName);
    const DWORD mutexError = GetLastError();
    // Access denied: it exists too, but it belongs to one running as administrator.
    if (mutexError == ERROR_ALREADY_EXISTS || (!mutex && mutexError == ERROR_ACCESS_DENIED)) {
        // The running one may be hidden in the notification area: ask it to show itself.
        if (HWND existing = FindWindowW(vitool::HubWindow::kClassName, nullptr); existing && !background) {
            DWORD processId = 0;
            GetWindowThreadProcessId(existing, &processId);
            AllowSetForegroundWindow(processId);
            PostMessageW(existing, vitool::HubWindow::kShowMessage, 0, 0);
        }
        return 0;
    }

    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 1;

    if (!HasWebView2Runtime()) {
        if (MessageBoxW(nullptr,
                        L"Vitool Box needs the Microsoft Edge WebView2 Runtime, which is not installed on this PC.\n\n"
                        L"Open the download page?",
                        L"Vitool Box", MB_YESNO | MB_ICONINFORMATION) == IDYES) {
            ShellExecuteW(nullptr, L"open", kWebView2Download, nullptr, nullptr, SW_SHOWNORMAL);
        }
        return 1;
    }

    vitool::HubWindow window;
    if (!window.Create(instance, background, mutex, commandLine ? commandLine : L"")) return 1;

    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }

    CoUninitialize();
    return 0;
}
