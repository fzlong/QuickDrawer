#pragma once
#include <windows.h>
#include <cstdint>
#include <string>
#include <vector>

inline constexpr wchar_t AppTitle[] = L"快捷抽屉";
inline constexpr wchar_t HostClass[] = L"QuickDrawer.Host.9DCA7831";
inline constexpr wchar_t DrawerClass[] = L"QuickDrawer.Drawer.9DCA7831";
inline constexpr UINT ShowDrawer = WM_APP + 1;
inline constexpr UINT ToggleDrawer = WM_APP + 2;
inline constexpr UINT DrawerReady = WM_APP + 3;
inline constexpr UINT DrawerClosing = WM_APP + 4;
inline constexpr UINT QuitDrawer = WM_APP + 5;

std::wstring ExecutablePath();
void ReportError(HWND owner, const std::wstring& message, DWORD error);
LONG SetStartup(bool enabled);
bool StartupEnabled();
LONG InitializeStartup();
int RunDrawer(HINSTANCE instance);

struct DrawerPosition {
    wchar_t device[CCHDEVICENAME]{};
    POINT offset{}; // 96-DPI units relative to the monitor's work area.
};
DrawerPosition ReadDrawerPosition();
void SaveDrawerPosition(const DrawerPosition& position);

struct Shortcut {
    std::wstring label;
    std::wstring path;
    uint64_t modified = 0;
    uint64_t size = 0;
    size_t orderOffset = std::wstring::npos;
};

DWORD ShortcutDirectory(std::wstring& directory);
DWORD ReadShortcuts(const std::wstring& directory, std::vector<Shortcut>& items);
bool SameShortcuts(const std::vector<Shortcut>& a, const std::vector<Shortcut>& b);
DWORD MoveShortcut(const std::wstring& directory, const std::vector<Shortcut>& displayed, size_t from, size_t before);
DWORD AddToDrawer(const std::wstring& directory, const std::wstring& source);
DWORD RemoveShortcut(HWND owner, const std::wstring& directory, const Shortcut& item, bool repeated);
bool OpenWithShell(HWND owner, const std::wstring& path);
std::wstring ShortcutFileTarget(const std::wstring& shortcut);
bool RevealInExplorer(HWND owner, const std::wstring& path);
