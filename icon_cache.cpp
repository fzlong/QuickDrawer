#include "icon_cache.h"
#include <commoncontrols.h>
#include <shlwapi.h>
#include <algorithm>
#include <set>

namespace {
constexpr DWORD Signature = 0x31494451; // QDI1
constexpr DWORD MaxEntries = 32768;
constexpr uint64_t OneDay = 24ULL * 3600 * 10000000;

bool ReadBytes(IStream* stream, void* buffer, ULONG size) {
    ULONG got = 0;
    return SUCCEEDED(stream->Read(buffer, size, &got)) && got == size;
}
bool WriteBytes(IStream* stream, const void* buffer, ULONG size) {
    ULONG written = 0;
    return SUCCEEDED(stream->Write(buffer, size, &written)) && written == size;
}
struct Header { DWORD signature, pixels, count; };
struct DiskEntry { uint64_t modified, size, checked; DWORD index, chars; };
}

uint64_t IconTime() {
    FILETIME time;
    GetSystemTimeAsFileTime(&time);
    return (static_cast<uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
}

IconCache::~IconCache() {
    if (images_) ImageList_Destroy(images_);
}

HIMAGELIST IconCache::Open(const std::wstring& directory, int pixels) {
    if (images_ && pixels == pixels_) return images_;
    Save();
    if (images_) ImageList_Destroy(images_);
    images_ = nullptr;
    entries_.clear();
    dirty_ = false;
    pixels_ = pixels;
    file_ = directory.substr(0, directory.find_last_of(L'\\')) + L"\\icons-" + std::to_wstring(pixels) + L".bin";
    if (!Read()) {
        images_ = ImageList_Create(pixels, pixels, ILC_COLOR32 | ILC_MASK, 1, 8);
        HICON fallback = static_cast<HICON>(LoadImageW(nullptr, IDI_APPLICATION, IMAGE_ICON, pixels, pixels, LR_SHARED));
        if (images_ && fallback) ImageList_AddIcon(images_, fallback);
    }
    return images_;
}

bool IconCache::Read() {
    IStream* stream = nullptr;
    if (FAILED(SHCreateStreamOnFileEx(file_.c_str(), STGM_READ | STGM_SHARE_DENY_WRITE,
                                      FILE_ATTRIBUTE_NORMAL, FALSE, nullptr, &stream))) return false;
    STATSTG info{};
    Header header{};
    bool ok = SUCCEEDED(stream->Stat(&info, STATFLAG_NONAME)) && info.cbSize.QuadPart <= 128ULL * 1024 * 1024 &&
              ReadBytes(stream, &header, sizeof(header)) && header.signature == Signature &&
              header.pixels == static_cast<DWORD>(pixels_) && header.count <= MaxEntries;
    std::map<std::wstring, Entry> entries;
    std::vector<bool> used(ok ? header.count + 1 : 0);
    for (DWORD i = 0; ok && i < header.count; ++i) {
        DiskEntry entry{};
        ok = ReadBytes(stream, &entry, sizeof(entry)) && entry.chars > 0 && entry.chars <= 32767 &&
             entry.index > 0 && entry.index <= header.count && !used[entry.index];
        if (!ok) break;
        used[entry.index] = true;
        std::wstring path(entry.chars, L'\0');
        ok = ReadBytes(stream, path.data(), entry.chars * sizeof(wchar_t)) &&
             entries.emplace(std::move(path), Entry{entry.modified, entry.size, entry.checked,
                                                    static_cast<int>(entry.index)}).second;
    }
    IImageList* native = nullptr;
    if (ok) ok = SUCCEEDED(ImageList_ReadEx(ILP_NORMAL, stream, IID_PPV_ARGS(&native)));
    stream->Release();
    if (!ok || !native) return false;
    auto list = reinterpret_cast<HIMAGELIST>(native);
    int w = 0, h = 0;
    if (!ImageList_GetIconSize(list, &w, &h) || w != pixels_ || h != pixels_ ||
        ImageList_GetImageCount(list) != static_cast<int>(header.count + 1)) {
        native->Release();
        return false;
    }
    images_ = list;
    entries_ = std::move(entries);
    return true;
}

int IconCache::Index(const Shortcut& item) const {
    auto found = entries_.find(item.path);
    if (found == entries_.end() || found->second.modified != item.modified || found->second.size != item.size) return 0;
    return found->second.index;
}

bool IconCache::NeedsIcon(const Shortcut& item, uint64_t now) const {
    auto found = entries_.find(item.path);
    if (found == entries_.end()) return true;
    const auto& e = found->second;
    return e.modified != item.modified || e.size != item.size || now < e.checked || now - e.checked >= OneDay;
}

int IconCache::Store(const Shortcut& item, HICON icon) {
    if (!images_) return -1;
    auto found = entries_.find(item.path);
    int previous = found != entries_.end() ? found->second.index : -1;
    const int index = ImageList_ReplaceIcon(images_, previous, icon);
    if (index > 0) {
        entries_[item.path] = {item.modified, item.size, IconTime(), index};
        dirty_ = true;
    }
    return index;
}

void IconCache::Prune(const std::vector<Shortcut>& items) {
    if (entries_.empty()) return;
    std::set<std::wstring> live;
    for (const auto& item : items) live.insert(item.path);
    std::vector<int> removed;
    for (auto it = entries_.begin(); it != entries_.end(); ) {
        if (live.count(it->first)) { ++it; continue; }
        removed.push_back(it->second.index);
        it = entries_.erase(it);
    }
    if (removed.empty()) return;
    std::sort(removed.begin(), removed.end());
    for (auto it = removed.rbegin(); it != removed.rend(); ++it) ImageList_Remove(images_, *it);
    for (auto& pair : entries_) {
        auto& index = pair.second.index;
        index -= static_cast<int>(std::lower_bound(removed.begin(), removed.end(), index) - removed.begin());
    }
    dirty_ = true;
}

void IconCache::Save() {
    if (!dirty_ || !images_ || entries_.size() > MaxEntries) return;
    auto temp = file_ + L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
    IStream* stream = nullptr;
    if (FAILED(SHCreateStreamOnFileEx(temp.c_str(), STGM_CREATE | STGM_WRITE | STGM_SHARE_EXCLUSIVE,
                                      FILE_ATTRIBUTE_NORMAL, TRUE, nullptr, &stream))) return;
    const Header header{Signature, static_cast<DWORD>(pixels_), static_cast<DWORD>(entries_.size())};
    bool ok = WriteBytes(stream, &header, sizeof(header));
    for (const auto& pair : entries_) {
        const auto& e = pair.second;
        const DiskEntry entry{e.modified, e.size, e.checked, static_cast<DWORD>(e.index), static_cast<DWORD>(pair.first.size())};
        if (!ok) break;
        ok = WriteBytes(stream, &entry, sizeof(entry)) && WriteBytes(stream, pair.first.data(), entry.chars * sizeof(wchar_t));
    }
    if (ok) ok = SUCCEEDED(ImageList_WriteEx(images_, ILP_NORMAL, stream)) && SUCCEEDED(stream->Commit(STGC_DEFAULT));
    stream->Release();
    if (ok && MoveFileExW(temp.c_str(), file_.c_str(), MOVEFILE_REPLACE_EXISTING)) dirty_ = false;
    else DeleteFileW(temp.c_str());
}
