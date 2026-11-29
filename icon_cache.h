#pragma once
#include "common.h"
#include <commctrl.h>
#include <map>

class IconCache {
    struct Entry {
        uint64_t modified, size, checked;
        int index;
    };
    std::wstring file_;
    std::map<std::wstring, Entry> entries_;
    HIMAGELIST images_ = nullptr;
    int pixels_ = 0;
    bool dirty_ = false;
    bool Read();
public:
    IconCache() = default;
    IconCache(const IconCache&) = delete;
    IconCache& operator=(const IconCache&) = delete;
    ~IconCache();
    HIMAGELIST Open(const std::wstring& directory, int pixels);
    int Index(const Shortcut& item) const;
    bool NeedsIcon(const Shortcut& item, uint64_t now) const;
    int Store(const Shortcut& item, HICON icon);
    void Prune(const std::vector<Shortcut>& items);
    void Save();
};

uint64_t IconTime();
