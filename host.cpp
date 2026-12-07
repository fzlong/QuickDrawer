#include "common.h"
#include <cwchar>

namespace {
constexpr int HotkeyId = 1;
constexpr wchar_t StartupGate[] = L"Local\\QuickDrawer.Startup.9DCA7831";

struct Host {
    HINSTANCE instance = nullptr;
    HWND window = nullptr;
    HANDLE worker = nullptr;
    DWORD workerId = 0;
    HWND drawer = nullptr;
    HHOOK keyHook = nullptr;
    bool registered = false;
    bool wantsDrawer = false;
    bool closing = false;
    bool quitting = false;
    bool oneHeld = false;
} host;

// Windows grants each registered hotkey to one program. Only use this fallback
// when another program has registered Alt+1. Never capture text or keep key history.
LRESULT CALLBACK ChordHook(int code, WPARAM message, LPARAM data) {
    if (code == HC_ACTION) {
        const auto& key = *reinterpret_cast<const KBDLLHOOKSTRUCT*>(data);
        if (key.vkCode == '1') {
            if (host.oneHeld) {
                if (key.flags & LLKHF_UP) host.oneHeld = false;
                return 1;
            }
            if (!(key.flags & LLKHF_UP) && (key.flags & LLKHF_ALTDOWN) &&
                !(GetAsyncKeyState(VK_CONTROL) & 0x8000) &&
                !(GetAsyncKeyState(VK_SHIFT) & 0x8000) &&
                !(GetAsyncKeyState(VK_LWIN) & 0x8000) &&
                !(GetAsyncKeyState(VK_RWIN) & 0x8000)) {
                host.oneHeld = true;
                PostMessageW(host.window, ToggleDrawer, 0, 0);
                return 1;
            }
        }
    }
    return CallNextHookEx(nullptr, code, message, data);
}

void StartWorker() {
    const auto exe = ExecutablePath();
    auto command = L"\"" + exe + L"\" --drawer";
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED,
                        nullptr, nullptr, &startup, &process)) {
        host.wantsDrawer = false;
        ReportError(host.window, L"无法打开快捷抽屉。", GetLastError());
        return;
    }
    host.worker = process.hProcess;
    host.workerId = process.dwProcessId;
    host.closing = false;
    AllowSetForegroundWindow(process.dwProcessId);
    ResumeThread(process.hThread);
    CloseHandle(process.hThread);
}

void RequestDrawer(bool open) {
    host.wantsDrawer = open;
    if (open) {
        if (!host.worker) {
            StartWorker();
        } else if (host.drawer && !host.closing) {
            SetForegroundWindow(host.drawer);
        }
    } else if (host.drawer && !host.closing) {
        host.closing = true;
        PostMessageW(host.drawer, WM_CLOSE, 0, 0);
    }
}

void WorkerExited() {
    CloseHandle(host.worker);
    host.worker = nullptr;
    host.workerId = 0;
    host.drawer = nullptr;
    const bool reopen = host.closing && host.wantsDrawer;
    host.closing = false;
    host.wantsDrawer = false;
    if (host.quitting) DestroyWindow(host.window);
    else if (reopen) RequestDrawer(true);
}

LRESULT CALLBACK HostProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_HOTKEY:
        if (wParam != HotkeyId) break;
        [[fallthrough]];
    case ToggleDrawer:
        if (!host.quitting) RequestDrawer(!host.wantsDrawer);
        return 0;
    case ShowDrawer:
        if (!host.quitting) RequestDrawer(true);
        return 0;
    case DrawerReady: {
        auto drawer = reinterpret_cast<HWND>(wParam);
        DWORD pid = 0;
        GetWindowThreadProcessId(drawer, &pid);
        if (!host.workerId || pid != host.workerId) return FALSE;
        host.drawer = drawer;
        if (!host.wantsDrawer || host.quitting) {
            host.closing = true;
            return FALSE;
        }
        AllowSetForegroundWindow(pid);
        return TRUE;
    }
    case DrawerClosing:
        if (host.drawer == reinterpret_cast<HWND>(wParam)) {
            if (!host.closing) host.wantsDrawer = false;
            host.closing = true;
            host.drawer = nullptr;
        }
        return 0;
    case WM_CLOSE:
    case QuitDrawer:
        host.quitting = true;
        RequestDrawer(false);
        if (!host.worker) DestroyWindow(window);
        return 0;
    case WM_QUERYENDSESSION:
        return TRUE;
    case WM_DESTROY:
        if (host.registered) UnregisterHotKey(window, HotkeyId);
        if (host.keyHook) UnhookWindowsHookEx(host.keyHook);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

// The host exits after its drawer worker has released the executable and user data.
DWORD StopForMaintenance(bool installedCopyOnly) {
    HWND window = FindWindowW(HostClass, nullptr);
    if (!window) return ERROR_SUCCESS;
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    HANDLE process = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) {
        DWORD error = GetLastError();
        return error == ERROR_INVALID_PARAMETER ? ERROR_SUCCESS : error;
    }
    DWORD result = ERROR_SUCCESS;
    bool stop = true;
    if (installedCopyOnly) {
        std::wstring path(32768, L'\0');
        DWORD size = static_cast<DWORD>(path.size());
        if (!QueryFullProcessImageNameW(process, 0, path.data(), &size)) {
            result = GetLastError();
            stop = false;
        } else {
            stop = _wcsicmp(path.c_str(), ExecutablePath().c_str()) == 0;
        }
    }
    if (stop && WaitForSingleObject(process, 0) == WAIT_TIMEOUT) {
        if (!PostMessageW(window, WM_CLOSE, 0, 0)) result = GetLastError();
        else if (WaitForSingleObject(process, 10000) != WAIT_OBJECT_0) result = ERROR_TIMEOUT;
    }
    CloseHandle(process);
    return result;
}

int RunHost(HINSTANCE instance, bool background) {
    HANDLE gate = CreateMutexW(nullptr, FALSE, StartupGate);
    if (!gate) return 1;
    const DWORD acquired = WaitForSingleObject(gate, 5000);
    if (acquired != WAIT_OBJECT_0 && acquired != WAIT_ABANDONED) {
        CloseHandle(gate);
        return 1;
    }
    HWND existing = FindWindowW(HostClass, nullptr);
    if (existing) {
        if (!background) {
            DWORD pid = 0;
            GetWindowThreadProcessId(existing, &pid);
            AllowSetForegroundWindow(pid);
            PostMessageW(existing, ShowDrawer, 0, 0);
        }
        ReleaseMutex(gate);
        CloseHandle(gate);
        return 0;
    }
    WNDCLASSW wc{};
    wc.hInstance = instance;
    wc.lpfnWndProc = HostProc;
    wc.lpszClassName = HostClass;
    RegisterClassW(&wc);
    host.instance = instance;
    host.window = CreateWindowExW(WS_EX_TOOLWINDOW, HostClass, AppTitle, WS_POPUP,
                                  0, 0, 0, 0, nullptr, nullptr, instance, nullptr);
    ReleaseMutex(gate);
    CloseHandle(gate);
    if (!host.window) return 1;
    host.registered = RegisterHotKey(host.window, HotkeyId, MOD_ALT | MOD_NOREPEAT, '1') != FALSE;
    if (!host.registered) {
        DWORD error = GetLastError();
        if (error == ERROR_HOTKEY_ALREADY_REGISTERED) {
            host.keyHook = SetWindowsHookExW(WH_KEYBOARD_LL, ChordHook, instance, 0);
            if (!host.keyHook) error = GetLastError();
        }
        if (!host.keyHook) {
            ReportError(nullptr, L"无法启用 Alt+1，请重新运行快捷抽屉。", error);
            DestroyWindow(host.window);
            return 1;
        }
    }
    const LONG startup = InitializeStartup();
    if (startup != ERROR_SUCCESS) ReportError(nullptr, L"无法配置登录自启。", startup);
    if (!background) RequestDrawer(true);

    for (;;) {
        HANDLE watched = host.worker;
        const DWORD wait = MsgWaitForMultipleObjectsEx(watched ? 1 : 0, &watched, INFINITE,
                                                       QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (wait == WAIT_FAILED) return 1;
        if (watched && wait == WAIT_OBJECT_0) WorkerExited();
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) return 0;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
}
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR args, int) {
    if (_wcsicmp(args, L"--prepare-upgrade") == 0) return StopForMaintenance(false);
    if (_wcsicmp(args, L"--prepare-uninstall") == 0) return StopForMaintenance(true);
    if (_wcsicmp(args, L"--configure-startup") == 0) return InitializeStartup();
    if (_wcsicmp(args, L"--drawer") == 0) return RunDrawer(instance);
    return RunHost(instance, _wcsicmp(args, L"--background") == 0);
}
