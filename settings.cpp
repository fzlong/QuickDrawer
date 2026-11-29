#include "common.h"

namespace {
constexpr wchar_t RunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t SettingsKey[] = L"Software\\QuickDrawer";
constexpr wchar_t ValueName[] = L"QuickDrawer";

std::wstring StartupCommand() {
    return L"\"" + ExecutablePath() + L"\" --background";
}
}

std::wstring ExecutablePath() {
    std::wstring path(260, L'\0');
    for (;;) {
        DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (length < path.size()) {
            path.resize(length);
            return path;
        }
        path.resize(path.size() * 2);
    }
}

DrawerPosition ReadDrawerPosition() {
    DrawerPosition position{};
    DWORD bytes = sizeof(position);
    if (RegGetValueW(HKEY_CURRENT_USER, SettingsKey, L"WindowPosition", RRF_RT_REG_BINARY,
                     nullptr, &position, &bytes) != ERROR_SUCCESS || bytes != sizeof(position) ||
        position.device[CCHDEVICENAME - 1] != L'\0' || position.offset.x < 0 || position.offset.y < 0) return {};
    return position;
}

void SaveDrawerPosition(const DrawerPosition& position) {
    RegSetKeyValueW(HKEY_CURRENT_USER, SettingsKey, L"WindowPosition", REG_BINARY, &position, sizeof(position));
}

void ReportError(HWND owner, const std::wstring& message, DWORD error) {
    wchar_t* detail = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                   FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, error, 0,
                   reinterpret_cast<LPWSTR>(&detail), 0, nullptr);
    std::wstring body = message;
    if (detail) {
        body.append(L"\n\n").append(detail);
        LocalFree(detail);
    } else if (error) {
        body.append(L"\n\nWindows 错误 ").append(std::to_wstring(error));
    }
    MessageBoxW(owner, body.c_str(), AppTitle, MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
}

bool StartupEnabled() {
    return RegGetValueW(HKEY_CURRENT_USER, RunKey, ValueName, RRF_RT_REG_SZ,
                        nullptr, nullptr, nullptr) == ERROR_SUCCESS;
}

LONG SetStartup(bool enabled) {
    LONG result;
    if (enabled) {
        const std::wstring command = StartupCommand();
        result = RegSetKeyValueW(HKEY_CURRENT_USER, RunKey, ValueName, REG_SZ, command.c_str(),
                                 static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t)));
    } else {
        result = RegDeleteKeyValueW(HKEY_CURRENT_USER, RunKey, ValueName);
        if (result == ERROR_FILE_NOT_FOUND) result = ERROR_SUCCESS;
    }
    if (result != ERROR_SUCCESS) return result;
    const DWORD configured = 1;
    return RegSetKeyValueW(HKEY_CURRENT_USER, SettingsKey, L"StartupConfigured", REG_DWORD,
                           &configured, sizeof(configured));
}

LONG InitializeStartup() {
    DWORD bytes = 0;
    LONG result = RegGetValueW(HKEY_CURRENT_USER, RunKey, ValueName, RRF_RT_REG_SZ,
                               nullptr, nullptr, &bytes);
    if (result == ERROR_SUCCESS) {
        std::wstring previous(bytes / sizeof(wchar_t) + 1, L'\0');
        result = RegGetValueW(HKEY_CURRENT_USER, RunKey, ValueName, RRF_RT_REG_SZ, nullptr,
                              previous.data(), &bytes);
        if (result != ERROR_SUCCESS) return result;
        if (_wcsicmp(previous.c_str(), StartupCommand().c_str()) != 0) return SetStartup(true);
        return ERROR_SUCCESS;
    }
    if (result != ERROR_FILE_NOT_FOUND && result != ERROR_PATH_NOT_FOUND) return result;
    DWORD configured = 0;
    bytes = sizeof(configured);
    result = RegGetValueW(HKEY_CURRENT_USER, SettingsKey, L"StartupConfigured", RRF_RT_REG_DWORD,
                          nullptr, &configured, &bytes);
    if (result == ERROR_FILE_NOT_FOUND || result == ERROR_PATH_NOT_FOUND) return SetStartup(true);
    return result;
}
