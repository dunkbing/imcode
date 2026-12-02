// imcode --core on Windows: the core with an icon in the notification area while no window is attached.
// the menu opens the window or stops the core. plain Win32, so the standalone core needs no shell library
#include "core_dock.hpp"
#include "core_server.hpp"
#include <windows.h>
#include <shellapi.h>
#include <cstdlib>
#include <thread>

namespace {
    constexpr UINT kTrayMessage = WM_APP + 1;
    constexpr UINT kOpenWindow = 1, kStopCore = 2;
    std::filesystem::path gDir;
    NOTIFYICONDATAW gIcon{};
    bool gShown = false;

    void showItem(bool show) { // the item only while no window is attached: the window has a tray of its own then
        if (show == gShown) {
            return;
        }
        gShown = show;
        Shell_NotifyIconW(show ? NIM_ADD : NIM_DELETE, &gIcon);
    }

    LRESULT CALLBACK proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
        switch (message) {
        case kTrayMessage:
            if (LOWORD(lparam) == WM_LBUTTONDBLCLK) {
                CoreServer::launchWindow(gDir);
            } else if (LOWORD(lparam) == WM_RBUTTONUP || LOWORD(lparam) == WM_CONTEXTMENU) {
                const int working = CoreServer::working();
                HMENU menu = CreatePopupMenu();
                AppendMenuW(menu, MF_STRING | MF_DISABLED, 0, working ? L"Running in Background (working)" : L"Running in Background");
                AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                AppendMenuW(menu, MF_STRING, kOpenWindow, L"Open ImCode");
                AppendMenuW(menu, MF_STRING, kStopCore, L"Stop Running in Background");
                POINT at;
                GetCursorPos(&at);
                SetForegroundWindow(hwnd); // a menu closes on a click elsewhere only when its owner is in front
                const UINT pick = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, at.x, at.y, 0, hwnd, nullptr);
                DestroyMenu(menu);
                if (pick == kOpenWindow) {
                    CoreServer::launchWindow(gDir);
                } else if (pick == kStopCore) {
                    const std::wstring text = working ? L"Work is still running. Stop it and the agents?" : L"Stop the background core?";
                    if (MessageBoxW(hwnd, text.c_str(), L"ImCode", MB_OKCANCEL | MB_ICONQUESTION | MB_SETFOREGROUND) == IDOK) {
                        CoreServer::requestStop();
                    }
                }
            }
            return 0;
        case WM_TIMER:
            showItem(CoreServer::clients() == 0);
            return 0;
        case WM_QUERYENDSESSION:
        case WM_ENDSESSION:
            CoreServer::requestStop(); // the server saves and the process exits; logoff is not held up
            return TRUE;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(hwnd, message, wparam, lparam);
        }
    }
} // namespace

namespace CoreDock {
    int run(const std::filesystem::path& dir, const uint8_t*, size_t) {
        gDir = dir;
        // the server on its own thread; when it returns the process is done
        std::thread([dir] {
            const int rc = CoreServer::run(dir);
            std::exit(rc);
        }).detach();
        const HINSTANCE instance = GetModuleHandleW(nullptr);
        WNDCLASSW cls{};
        cls.lpfnWndProc = proc;
        cls.hInstance = instance;
        cls.lpszClassName = L"ImCodeCoreDock";
        RegisterClassW(&cls);
        const HWND hwnd = CreateWindowExW(0, cls.lpszClassName, L"ImCode core", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, instance, nullptr);
        if (!hwnd) {
            return 1;
        }
        gIcon.cbSize = sizeof gIcon;
        gIcon.hWnd = hwnd;
        gIcon.uID = 1;
        gIcon.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
        gIcon.uCallbackMessage = kTrayMessage;
        // shortcut: the icon embedded in the exe when there is one, else the stock application icon
        gIcon.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(1));
        if (!gIcon.hIcon) {
            gIcon.hIcon = LoadIconW(nullptr, MAKEINTRESOURCEW(32512)) /* IDI_APPLICATION */;
        }
        wcscpy_s(gIcon.szTip, L"ImCode (running in the background)");
        showItem(true);
        SetTimer(hwnd, 1, 500, nullptr);
        MSG message;
        while (GetMessageW(&message, nullptr, 0, 0) > 0) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        showItem(false);
        return 0;
    }

    bool launchBundled(const std::filesystem::path&, bool) { return false; }
} // namespace CoreDock
