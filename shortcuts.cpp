#include "common.h"
#include <shlobj.h>
#include <shellapi.h>
#include <propkey.h>
#include <shlwapi.h>
#include <algorithm>
#include <map>

namespace {
bool IsShortcut(const std::wstring& extension) {
    return _wcsicmp(extension.c_str(), L".lnk") == 0 ||
           _wcsicmp(extension.c_str(), L".url") == 0 ||
           _wcsicmp(extension.c_str(), L".appref-ms") == 0;
}

DWORD EnsureDirectory(const std::wstring& path) {
    if (CreateDirectoryW(path.c_str(), nullptr)) return ERROR_SUCCESS;
    DWORD error = GetLastError();
    if (error != ERROR_ALREADY_EXISTS) return error;
    DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) return GetLastError();
    return attributes & FILE_ATTRIBUTE_DIRECTORY ? ERROR_SUCCESS : ERROR_DIRECTORY;
}

DWORD AsError(HRESULT status) {
    return HRESULT_FACILITY(status) == FACILITY_WIN32 ? HRESULT_CODE(status)
                                                     : static_cast<DWORD>(status);
}

struct FileNameLess {
    bool operator()(const std::wstring& a, const std::wstring& b) const {
        return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_LESS_THAN;
    }
};

uint64_t FileNumber(DWORD high, DWORD low) {
    return (static_cast<uint64_t>(high) << 32) | low;
}

DWORD ReadOrderText(HANDLE file, std::wstring& order) {
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size)) return GetLastError();
    if (size.QuadPart > 8 * 1024 * 1024) return ERROR_FILE_TOO_LARGE;
    if (!size.QuadPart) return ERROR_SUCCESS;
    std::string bytes(static_cast<size_t>(size.QuadPart), '\0');
    DWORD read = 0;
    if (!ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr)) return GetLastError();
    if (read != bytes.size()) return ERROR_HANDLE_EOF;
    int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), read, nullptr, 0);
    if (length <= 0) return GetLastError();
    order.resize(length);
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), read, order.data(), length)) return GetLastError();
    return ERROR_SUCCESS;
}

// Keep exact line boundaries so removing one repeated slot preserves the other
// labels, blank lines, BOM and newlines of an imported or hand-edited order file.
template<class Visitor>
void VisitOrder(const std::wstring& order, Visitor visit) {
    size_t start = !order.empty() && order.front() == 0xFEFF ? 1 : 0;
    while (start < order.size()) {
        size_t newline = order.find(L'\n', start);
        size_t end = newline == std::wstring::npos ? order.size() : newline;
        const size_t next = newline == std::wstring::npos ? end : end + 1;
        if (end > start && order[end - 1] == L'\r') --end;
        const auto line = order.substr(start, end - start);
        const auto tab = line.find(L'\t');
        visit(line.substr(0, tab), tab == std::wstring::npos ? L"" : line.substr(tab + 1), start, next);
        start = next;
    }
}

void ApplySavedOrder(const std::wstring& directory, const std::wstring& order, std::vector<Shortcut>& items) {
    if (items.empty() || order.empty()) return;
    std::map<std::wstring, size_t, FileNameLess> names;
    for (size_t i = 0; i < items.size(); ++i) names.emplace(items[i].path.substr(directory.size() + 1), i);
    std::vector<bool> used(items.size());
    std::vector<Shortcut> arranged;
    VisitOrder(order, [&](const std::wstring& name, const std::wstring& label, size_t start, size_t) {
        auto entry = names.find(name);
        if (entry != names.end()) {
            size_t index = entry->second;
            arranged.push_back(items[index]);
            arranged.back().orderOffset = start;
            if (!label.empty()) arranged.back().label = label;
            used[index] = true;
        }
    });
    for (size_t i = 0; i < items.size(); ++i) if (!used[i]) arranged.push_back(std::move(items[i]));
    items = std::move(arranged);
}

DWORD ReplaceOrder(const std::wstring& path, const std::wstring& order, HANDLE& original) {
    int length = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, order.data(), static_cast<int>(order.size()),
                                     nullptr, 0, nullptr, nullptr);
    if (length <= 0) return GetLastError();
    if (length > 8 * 1024 * 1024) return ERROR_FILE_TOO_LARGE;
    std::string bytes(length, '\0');
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, order.data(), static_cast<int>(order.size()),
                             bytes.data(), length, nullptr, nullptr)) return GetLastError();
    GUID id{};
    HRESULT hr = CoCreateGuid(&id);
    if (FAILED(hr)) return AsError(hr);
    wchar_t suffix[40]{};
    StringFromGUID2(id, suffix, ARRAYSIZE(suffix));
    const auto temp = path + L"." + suffix + L".tmp";
    HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE | DELETE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return GetLastError();
    DWORD written = 0, error = ERROR_SUCCESS;
    if (!WriteFile(file, bytes.data(), length, &written, nullptr)) error = GetLastError();
    else if (written != static_cast<DWORD>(length)) error = ERROR_WRITE_FAULT;
    else if (!FlushFileBuffers(file)) error = GetLastError();
    bool legacyRename = false;
    const bool creating = original == INVALID_HANDLE_VALUE;
    if (!error && !creating) {
        HANDLE current = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_DELETE,
                                     nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        BY_HANDLE_FILE_INFORMATION before{}, after{};
        if (current == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(original, &before) ||
            !GetFileInformationByHandle(current, &after) || before.dwVolumeSerialNumber != after.dwVolumeSerialNumber ||
            before.nFileIndexHigh != after.nFileIndexHigh || before.nFileIndexLow != after.nFileIndexLow) error = ERROR_RETRY;
        else {
            // Replace the directory entry atomically while the verified old file
            // is still protected from in-place edits.
            std::vector<BYTE> storage(sizeof(FILE_RENAME_INFO) + path.size() * sizeof(wchar_t));
            auto rename = reinterpret_cast<FILE_RENAME_INFO*>(storage.data());
            rename->Flags = FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS;
            rename->FileNameLength = static_cast<DWORD>(path.size() * sizeof(wchar_t));
            CopyMemory(rename->FileName, path.data(), rename->FileNameLength);
            if (!SetFileInformationByHandle(file, FileRenameInfoEx, rename, static_cast<DWORD>(storage.size()))) {
                error = GetLastError();
                legacyRename = error == ERROR_INVALID_PARAMETER || error == ERROR_INVALID_FUNCTION || error == ERROR_NOT_SUPPORTED;
            }
        }
        if (current != INVALID_HANDLE_VALUE) CloseHandle(current);
    }
    CloseHandle(file);
    if (!error && creating && !MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_WRITE_THROUGH)) {
        error = GetLastError();
        if (error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS) error = ERROR_RETRY;
    }
    if (legacyRename) {
        CloseHandle(original);
        original = INVALID_HANDLE_VALUE;
        error = MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)
                    ? ERROR_SUCCESS : GetLastError();
    }
    if (error) DeleteFileW(temp.c_str());
    return error;
}

DWORD CheckOrderForRemoval(const std::wstring& directory, const std::wstring& name, const Shortcut& item, bool repeated) {
    const auto path = directory + L"\\顺序.txt";
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        DWORD error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND) return repeated ? ERROR_RETRY : ERROR_SUCCESS;
        return error;
    }
    std::wstring order;
    DWORD error = ReadOrderText(file, order);
    if (!error) {
        size_t matches = 0, pos = std::wstring::npos, size = 0;
        VisitOrder(order, [&](const std::wstring& candidate, const std::wstring& label, size_t start, size_t next) {
            if (CompareStringOrdinal(candidate.c_str(), -1, name.c_str(), -1, TRUE) != CSTR_EQUAL) return;
            ++matches;
            const auto display = label.empty() ? name.substr(0, name.find_last_of(L'.')) : label;
            if (start == item.orderOffset && display == item.label) { pos = start; size = next - start; }
        });
        if (repeated != (matches > 1)) error = ERROR_RETRY;
        else if (repeated) {
            if (pos == std::wstring::npos) error = ERROR_RETRY;
            else { order.erase(pos, size); error = ReplaceOrder(path, order, file); }
        }
    }
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    return error;
}

HRESULT WriteLink(const std::wstring& target, const std::wstring& destination) {
    IShellLinkW* link = nullptr;
    HRESULT result = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(&link));
    if (FAILED(result)) return result;
    result = link->SetPath(target.c_str());
    if (SUCCEEDED(result)) {
        const auto slash = target.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            auto parent = target.substr(0, slash + 1);
            result = link->SetWorkingDirectory(parent.c_str());
        }
    }
    IPersistFile* persist = nullptr;
    if (SUCCEEDED(result)) result = link->QueryInterface(IID_PPV_ARGS(&persist));
    if (SUCCEEDED(result)) result = persist->Save(destination.c_str(), TRUE);
    if (persist) persist->Release();
    link->Release();
    return result;
}
}

DWORD ShortcutDirectory(std::wstring& directory) {
    PWSTR appData = nullptr;
    HRESULT result = SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &appData);
    if (FAILED(result)) return AsError(result);
    directory = std::wstring(appData) + L"\\QuickDrawer";
    CoTaskMemFree(appData);
    DWORD error = EnsureDirectory(directory);
    if (error != ERROR_SUCCESS) return error;
    directory += L"\\快捷方式";
    return EnsureDirectory(directory);
}

static DWORD ReadShortcutFiles(const std::wstring& directory, std::vector<Shortcut>& items) {
    items.clear();
    WIN32_FIND_DATAW entry{};
    HANDLE search = FindFirstFileW((directory + L"\\*").c_str(), &entry);
    if (search == INVALID_HANDLE_VALUE) {
        DWORD error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND ? ERROR_SUCCESS : error;
    }
    do {
        if (entry.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_HIDDEN |
                                      FILE_ATTRIBUTE_SYSTEM)) continue;
        std::wstring name = entry.cFileName;
        const auto dot = name.find_last_of(L'.');
        if (dot != std::wstring::npos && IsShortcut(name.substr(dot))) {
            items.push_back({name.substr(0, dot), directory + L"\\" + name,
                FileNumber(entry.ftLastWriteTime.dwHighDateTime, entry.ftLastWriteTime.dwLowDateTime),
                FileNumber(entry.nFileSizeHigh, entry.nFileSizeLow)});
        }
    } while (FindNextFileW(search, &entry));
    DWORD error = GetLastError();
    FindClose(search);
    if (error != ERROR_NO_MORE_FILES) return error;
    std::sort(items.begin(), items.end(), [](const Shortcut& a, const Shortcut& b) {
        const int order = CompareStringEx(LOCALE_NAME_USER_DEFAULT, NORM_IGNORECASE | SORT_DIGITSASNUMBERS,
                                          a.label.c_str(), -1, b.label.c_str(), -1, nullptr, nullptr, 0);
        return order == CSTR_EQUAL || !order ? a.path < b.path : order == CSTR_LESS_THAN;
    });
    return ERROR_SUCCESS;
}

DWORD ReadShortcuts(const std::wstring& directory, std::vector<Shortcut>& items) {
    DWORD error = ReadShortcutFiles(directory, items);
    if (error || items.empty()) return error;
    HANDLE file = CreateFileW((directory + L"\\顺序.txt").c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
        std::wstring order;
        if (ReadOrderText(file, order) == ERROR_SUCCESS) ApplySavedOrder(directory, order, items);
        CloseHandle(file);
    }
    return ERROR_SUCCESS;
}

static std::wstring ReorderedText(const std::wstring& text, const std::vector<Shortcut>& items,
                                  size_t from, size_t before) {
    std::vector<std::wstring> records;
    std::vector<size_t> ends;
    records.reserve(items.size());
    for (const auto& item : items) {
        const size_t start = item.orderOffset;
        if (start == std::wstring::npos) {
            records.push_back(item.path.substr(item.path.find_last_of(L'\\') + 1));
        } else {
            size_t end = text.find(L'\n', start);
            if (end == std::wstring::npos) end = text.size();
            if (end > start && text[end - 1] == L'\r') --end;
            ends.push_back(end);
            records.push_back(text.substr(start, end - start));
        }
    }
    auto first = records.begin();
    if (from < before) std::rotate(first + from, first + from + 1, first + before);
    else std::rotate(first + before, first + from, first + from + 1);

    // Replace just the visible records. Missing links, blank lines, aliases and
    // original line endings are part of the user's editable order file.
    std::wstring result;
    size_t copied = 0;
    for (size_t i = 0; i < ends.size(); ++i) {
        result.append(text, copied, items[i].orderOffset - copied).append(records[i]);
        copied = ends[i];
    }
    result.append(text, copied, std::wstring::npos);
    const size_t lf = text.find(L'\n');
    const wchar_t* eol = lf != std::wstring::npos && (!lf || text[lf - 1] != L'\r') ? L"\n" : L"\r\n";
    if (records.size() > ends.size() && !result.empty() && result != L"\uFEFF" && result.back() != L'\n')
        result += eol;
    for (size_t i = ends.size(); i < records.size(); ++i) result.append(records[i]).append(eol);
    return result;
}

bool SameShortcuts(const std::vector<Shortcut>& a, const std::vector<Shortcut>& b) {
    return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](const Shortcut& x, const Shortcut& y) {
        return x.path == y.path && x.label == y.label && x.orderOffset == y.orderOffset &&
               x.modified == y.modified && x.size == y.size;
    });
}

DWORD MoveShortcut(const std::wstring& directory, const std::vector<Shortcut>& displayed, size_t from, size_t before) {
    if (from >= displayed.size() || before > displayed.size()) return ERROR_INVALID_PARAMETER;
    if (before == from || before == from + 1) return ERROR_SUCCESS;
    const auto path = directory + L"\\顺序.txt";
    HANDLE original = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    DWORD error = ERROR_SUCCESS;
    std::wstring order;
    if (original == INVALID_HANDLE_VALUE) {
        error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND) return error;
        order = L"\uFEFF";
        error = ERROR_SUCCESS;
    } else error = ReadOrderText(original, order);

    std::vector<Shortcut> current;
    if (!error) error = ReadShortcutFiles(directory, current);
    if (!error) {
        ApplySavedOrder(directory, order, current);
        if (!SameShortcuts(current, displayed)) error = ERROR_RETRY;
        else {
            const auto updated = ReorderedText(order, current, from, before);
            if (updated != order) error = ReplaceOrder(path, updated, original);
        }
    }
    if (original != INVALID_HANDLE_VALUE) CloseHandle(original);
    return error;
}

DWORD AddToDrawer(const std::wstring& directory, const std::wstring& source) {
    const DWORD attributes = GetFileAttributesW(source.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) return GetLastError();
    const auto slash = source.find_last_of(L"\\/");
    std::wstring name = source.substr(slash == std::wstring::npos ? 0 : slash + 1);
    if (name.empty()) {
        if (source.size() >= 2 && source[1] == L':') name = L"磁盘 " + source.substr(0, 1);
        else return ERROR_INVALID_NAME;
    }
    const auto dot = name.find_last_of(L'.');
    const bool hasExtension = !(attributes & FILE_ATTRIBUTE_DIRECTORY) && dot != std::wstring::npos && dot > 0;
    const std::wstring ext = hasExtension ? name.substr(dot) : L"";
    const bool copy = IsShortcut(ext);
    const std::wstring base = hasExtension ? name.substr(0, dot) : name;
    const std::wstring suffix = copy ? ext : L".lnk";
    const std::wstring pathBase = directory + L"\\" + base;
    if (copy && _wcsicmp(source.c_str(), (pathBase + suffix).c_str()) == 0) return ERROR_SUCCESS;

    // Publish the completed file under an unused name, including for simultaneous Explorer copies.
    GUID id{};
    HRESULT status = CoCreateGuid(&id);
    if (FAILED(status)) return AsError(status);
    wchar_t uniqueName[40]{};
    StringFromGUID2(id, uniqueName, ARRAYSIZE(uniqueName));
    const std::wstring staged = directory + L"\\." + uniqueName + L".tmp";
    DWORD error = ERROR_SUCCESS;
    if (copy) {
        if (!CopyFileW(source.c_str(), staged.c_str(), TRUE)) error = GetLastError();
    } else {
        status = WriteLink(source, staged);
        if (FAILED(status)) error = AsError(status);
    }
    if (error == ERROR_SUCCESS) {
        for (unsigned number = 1; ; ++number) {
            auto candidate = pathBase;
            if (number > 1) candidate += L" (" + std::to_wstring(number) + L")";
            candidate += suffix;
            if (MoveFileW(staged.c_str(), candidate.c_str())) return ERROR_SUCCESS;
            error = GetLastError();
            if (error != ERROR_ALREADY_EXISTS && error != ERROR_FILE_EXISTS) break;
        }
    }
    SetFileAttributesW(staged.c_str(), FILE_ATTRIBUTE_NORMAL);
    DeleteFileW(staged.c_str());
    return error;
}

DWORD RemoveShortcut(HWND owner, const std::wstring& directory, const Shortcut& item, bool repeated) {
    const auto slash = item.path.find_last_of(L"\\/");
    const auto dot = item.path.find_last_of(L'.');
    if (slash == std::wstring::npos || dot == std::wstring::npos || dot <= slash ||
        _wcsicmp(directory.c_str(), item.path.substr(0, slash).c_str()) != 0 || !IsShortcut(item.path.substr(dot))) {
        return ERROR_INVALID_NAME;
    }
    WIN32_FILE_ATTRIBUTE_DATA current{};
    if (!GetFileAttributesExW(item.path.c_str(), GetFileExInfoStandard, &current)) {
        DWORD error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND ? ERROR_SUCCESS : error;
    }
    if ((current.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
        FileNumber(current.ftLastWriteTime.dwHighDateTime, current.ftLastWriteTime.dwLowDateTime) != item.modified ||
        FileNumber(current.nFileSizeHigh, current.nFileSizeLow) != item.size) return ERROR_RETRY;
    DWORD order = CheckOrderForRemoval(directory, item.path.substr(slash + 1), item, repeated);
    if (order || repeated) return order;

    // Pass the drawer's actual shortcut file to the shell; never resolve its target.
    IShellItem* link = nullptr;
    IFileOperation* operation = nullptr;
    HRESULT hr = SHCreateItemFromParsingName(item.path.c_str(), nullptr, IID_PPV_ARGS(&link));
    if (SUCCEEDED(hr)) hr = CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&operation));
    if (SUCCEEDED(hr)) hr = operation->SetOwnerWindow(owner);
    if (SUCCEEDED(hr)) hr = operation->SetOperationFlags(FOFX_RECYCLEONDELETE | FOFX_EARLYFAILURE |
                                                         FOF_ALLOWUNDO | FOF_SILENT | FOF_NOERRORUI | FOF_NOCONFIRMATION);
    if (SUCCEEDED(hr)) hr = operation->DeleteItem(link, nullptr);
    if (SUCCEEDED(hr)) hr = operation->PerformOperations();
    BOOL aborted = FALSE;
    if (SUCCEEDED(hr)) hr = operation->GetAnyOperationsAborted(&aborted);
    if (operation) operation->Release();
    if (link) link->Release();
    if (FAILED(hr)) return AsError(hr);
    return aborted ? ERROR_CANCELLED : ERROR_SUCCESS;
}

bool OpenWithShell(HWND owner, const std::wstring& path) {
    SHELLEXECUTEINFOW execute{sizeof(execute)};
    execute.fMask = SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC;
    execute.hwnd = owner;
    execute.lpFile = path.c_str();
    execute.nShow = SW_SHOWNORMAL;
    if (ShellExecuteExW(&execute)) return true;
    DWORD error = GetLastError();
    if (error != ERROR_CANCELLED) ReportError(owner, L"无法打开以下项目。\n" + path, error);
    return false;
}

std::wstring ShortcutFileTarget(const std::wstring& shortcut) {
    IShellItem2* item = nullptr;
    if (FAILED(SHCreateItemFromParsingName(shortcut.c_str(), nullptr, IID_PPV_ARGS(&item)))) return {};
    PWSTR value = nullptr;
    item->GetString(PKEY_Link_TargetParsingPath, &value);
    if ((!value || !*value) && _wcsicmp(PathFindExtensionW(shortcut.c_str()), L".url") == 0) {
        CoTaskMemFree(value);
        value = nullptr;
        item->GetString(PKEY_Link_TargetUrl, &value);
    }
    item->Release();
    std::wstring path = value ? value : L"";
    CoTaskMemFree(value);
    if (_wcsnicmp(path.c_str(), L"file:", 5) == 0) {
        // Preserve percent escapes while converting the URI to a drive or UNC path.
        // PathCreateFromUrl decodes bytes individually. UrlUnescape handles UTF-8.
        std::wstring encoded;
        encoded.reserve(path.size());
        for (wchar_t ch : path) {
            encoded.push_back(ch);
            if (ch == L'%') encoded += L"25";
        }
        PWSTR local = nullptr;
        if (FAILED(PathCreateFromUrlAlloc(encoded.c_str(), &local, 0))) return {};
        HRESULT decoded = UrlUnescapeW(local, nullptr, nullptr, URL_UNESCAPE_INPLACE | URL_UNESCAPE_AS_UTF8);
        if (SUCCEEDED(decoded)) path.assign(local);
        CoTaskMemFree(local);
        if (FAILED(decoded)) return {};
    }
    if (!path.empty() && path.front() == L'%') {
        DWORD size = ExpandEnvironmentStringsW(path.c_str(), nullptr, 0);
        std::wstring expanded(size, L'\0');
        if (size && ExpandEnvironmentStringsW(path.c_str(), expanded.data(), size) == size) {
            expanded.resize(size - 1);
            path = std::move(expanded);
        }
    }
    if (PathIsUNCW(path.c_str()) || (path.size() >= 3 && PathGetDriveNumberW(path.c_str()) >= 0 &&
                                     (path[2] == L'\\' || path[2] == L'/'))) return path;
    return {};
}

bool RevealInExplorer(HWND owner, const std::wstring& path) {
    PIDLIST_ABSOLUTE item = nullptr;
    HRESULT hr = SHParseDisplayName(path.c_str(), nullptr, &item, 0, nullptr);
    if (SUCCEEDED(hr)) hr = SHOpenFolderAndSelectItems(item, 0, nullptr, 0);
    CoTaskMemFree(item);
    if (SUCCEEDED(hr)) return true;
    ReportError(owner, L"无法在资源管理器中定位以下项目。\n" + path, AsError(hr));
    return false;
}
