#include "common.h"
#include "icon_cache.h"
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <windowsx.h>
#include <gdiplus.h>
#include <algorithm>
#include <atomic>
#include <memory>
#include <system_error>
#include <thread>

namespace {
constexpr UINT IconArrived = WM_APP + 21;
constexpr UINT IconsFinished = WM_APP + 22;
constexpr UINT_PTR ReloadTimer = 1, DragPageTimer = 2, DisplayTimer = 3;
constexpr int CellWidth = 104, CellHeight = 84, SideSpace = 16, VerticalSpace = 14;
constexpr int FooterHeight = 34, CaptionSize = 12;
// The compact layout (65%) enlarged by 15%.
constexpr int ScaleNumerator = 299, ScaleDenominator = 400;
enum Command { OpenFolder = 101, ToggleStartup, ExitProgram, PreviousPage, NextPage, DeleteShortcut, OpenTargetFolder };

struct Tile {
    RECT rect{};
    std::wstring firstLine, secondLine;
};

enum class Gesture { Idle, Pressed, MovingWindow, Reordering };

struct Insertion {
    int before = -1;
    RECT mark{}, ghost{};
};

struct Panel {
    HWND window{}, host{}, list{}, prompt{}, openButton{};
    HWND previousButton{}, pageNumber{}, nextButton{};
    HFONT font{};
    ULONG_PTR gdiplus{};
    std::unique_ptr<Gdiplus::Font> captionFont;
    DrawerPosition position;
    POINT moveStart{}, pressStart{}, dragPointer{};
    HMONITOR moveMonitor{};
    Gesture gesture = Gesture::Idle;
    int pressedItem = -1, dragPage = 0;
    Insertion insertion;
    std::wstring directory;
    std::vector<Shortcut> items;
    UINT dpi = 96;
    IconCache icons;
    std::vector<Tile> tiles;
    int columns = 1, hover = -1;
    int regionWidth = 0, regionHeight = 0;
    int page = 0, pages = 1, firstItem = 0, visibleCount = 0;
    bool busy = false;
    bool closePending = false;
    ~Panel() {
        captionFont.reset();
        if (gdiplus) Gdiplus::GdiplusShutdown(gdiplus);
    }
};

void EndPress(Panel& panel, bool released, POINT screen = {});

struct IconRequest {
    Shortcut item;
    std::vector<int> rows;
};
struct IconResult {
    unsigned generation{};
    IconRequest request;
    HICON icon{};
    ~IconResult() { if (icon) DestroyIcon(icon); }
};
std::atomic<unsigned> iconGeneration{0};

int Px(const Panel& panel, int units) {
    return MulDiv(units, panel.dpi * ScaleNumerator, 96 * ScaleDenominator);
}

int LayoutUnits(const Panel& panel, int pixels) {
    return static_cast<int>(static_cast<int64_t>(pixels) * 96 * ScaleDenominator / (panel.dpi * ScaleNumerator));
}

int IconPixels(const Panel& panel) {
    return MulDiv(GetSystemMetricsForDpi(SM_CXICON, panel.dpi), ScaleNumerator, ScaleDenominator);
}

HMONITOR OpeningMonitor(const DrawerPosition& saved) {
    struct Search { const wchar_t* device; HMONITOR found; } search{saved.device, nullptr};
    if (*saved.device) {
        EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR monitor, HDC, LPRECT, LPARAM data) -> BOOL {
            auto& result = *reinterpret_cast<Search*>(data);
            MONITORINFOEXW info{};
            info.cbSize = sizeof(info);
            if (GetMonitorInfoW(monitor, &info) && _wcsicmp(info.szDevice, result.device) == 0) {
                result.found = monitor;
                return FALSE;
            }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&search));
    }
    if (search.found) return search.found;
    POINT cursor{};
    GetCursorPos(&cursor);
    return MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST);
}

void ActivatePanel(HWND window) {
    if (GetForegroundWindow() == window || SetForegroundWindow(window)) return;
    // A hotkey handled by the conflict fallback may be delivered while another
    // thread still owns focus. Transfer it only for this explicit invocation.
    HWND foreground = GetForegroundWindow();
    if (!foreground || IsHungAppWindow(foreground)) return;
    DWORD other = GetWindowThreadProcessId(foreground, nullptr);
    DWORD own = GetCurrentThreadId();
    if (other && other != own && AttachThreadInput(own, other, TRUE)) {
        SetForegroundWindow(window);
        AttachThreadInput(own, other, FALSE);
    }
}

void LoadIcons(Panel& panel) {
    const unsigned generation = ++iconGeneration;
    const auto now = IconTime();
    std::vector<IconRequest> pending;
    std::map<std::wstring, size_t> unique;
    for (int row = 0; row < panel.visibleCount; ++row) {
        const auto& item = panel.items[panel.firstItem + row];
        if (!panel.icons.NeedsIcon(item, now)) continue;
        const auto inserted = unique.emplace(item.path, pending.size());
        if (inserted.second) pending.push_back({item, {}});
        pending[inserted.first->second].rows.push_back(row);
    }
    if (pending.empty()) {
        panel.icons.Save();
        return;
    }
    try {
        std::thread([window = panel.window, generation, pending = std::move(pending)]() mutable {
            const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
            for (auto& request : pending) {
                if (generation != iconGeneration) break;
                SHFILEINFOW info{};
                auto system = reinterpret_cast<HIMAGELIST>(SHGetFileInfoW(request.item.path.c_str(), 0, &info,
                    sizeof(info), SHGFI_SYSICONINDEX | SHGFI_LARGEICON));
                if (!system) continue;
                auto update = std::make_unique<IconResult>();
                update->generation = generation;
                update->request = std::move(request);
                update->icon = ImageList_GetIcon(system, info.iIcon, ILD_TRANSPARENT);
                if (update->icon && PostMessageW(window, IconArrived, 0, reinterpret_cast<LPARAM>(update.get()))) update.release();
            }
            if (generation == iconGeneration) PostMessageW(window, IconsFinished, generation, 0);
            if (SUCCEEDED(com)) CoUninitialize();
        }).detach();
    } catch (const std::system_error&) {
        // The list remains usable with system placeholder icons if a thread cannot be created.
    }
}

void ApplyDpi(Panel& panel) {
    panel.dpi = GetDpiForWindow(panel.window);
    const int fontPixels = MulDiv(CaptionSize, panel.dpi, 96);
    if (!panel.gdiplus) {
        Gdiplus::GdiplusStartupInput options;
        ULONG_PTR token{};
        if (Gdiplus::GdiplusStartup(&token, &options, nullptr) == Gdiplus::Ok) panel.gdiplus = token;
    }
    if (panel.gdiplus) {
        panel.captionFont = std::make_unique<Gdiplus::Font>(L"Microsoft YaHei UI", static_cast<float>(fontPixels),
            Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        if (panel.captionFont->GetLastStatus() != Gdiplus::Ok) panel.captionFont.reset();
    }
    LOGFONTW spec{};
    if (SystemParametersInfoForDpi(SPI_GETICONTITLELOGFONT, sizeof(spec), &spec, 0, panel.dpi)) {
        spec.lfHeight = -fontPixels;
        spec.lfQuality = ANTIALIASED_QUALITY;
        wcscpy_s(spec.lfFaceName, L"Microsoft YaHei UI");
        HFONT font = CreateFontIndirectW(&spec);
        if (font) {
            for (HWND child : {panel.list, panel.prompt, panel.openButton, panel.previousButton,
                               panel.pageNumber, panel.nextButton})
                SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
            if (panel.font) DeleteObject(panel.font);
            panel.font = font;
        }
    }
    ListView_SetImageList(panel.list, nullptr, LVSIL_NORMAL);
    auto images = panel.icons.Open(panel.directory, IconPixels(panel));
    ListView_SetImageList(panel.list, images, LVSIL_NORMAL);
}

void PlaceChildren(Panel& panel) {
    RECT client{};
    GetClientRect(panel.window, &client);
    int pad = Px(panel, SideSpace);
    const int footer = panel.pages > 1 ? Px(panel, FooterHeight) : 0;
    const int top = Px(panel, VerticalSpace);
    MoveWindow(panel.list, pad, top, std::max(1, static_cast<int>(client.right) - 2 * pad),
               std::max(1, static_cast<int>(client.bottom) - 2 * top - footer), TRUE);
    int middle = client.bottom / 2;
    MoveWindow(panel.prompt, pad, middle - Px(panel, 29), client.right - 2 * pad, Px(panel, 23), TRUE);
    int buttonWidth = Px(panel, 112);
    MoveWindow(panel.openButton, (client.right - buttonWidth) / 2, middle + Px(panel, 3), buttonWidth, Px(panel, 30), TRUE);
    if (footer) {
        int center = client.right / 2, y = client.bottom - footer - Px(panel, 4);
        int pageLabel = Px(panel, 90), button = Px(panel, 66), h = Px(panel, 26);
        MoveWindow(panel.previousButton, center - pageLabel / 2 - button, y, button, h, TRUE);
        MoveWindow(panel.pageNumber, center - pageLabel / 2, y, pageLabel, h, TRUE);
        MoveWindow(panel.nextButton, center + pageLabel / 2, y, button, h, TRUE);
    }
}

void Layout(Panel& panel, HMONITOR monitor, int reveal = -1) {
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    GetMonitorInfoW(monitor, &info);
    const RECT area = info.rcWork;
    const int availableW = area.right - area.left, availableH = area.bottom - area.top;
    const int count = static_cast<int>(panel.items.size());
    const bool empty = count == 0;
    RECT frame{};
    AdjustWindowRectExForDpi(&frame, static_cast<DWORD>(GetWindowLongPtrW(panel.window, GWL_STYLE)),
                             FALSE, static_cast<DWORD>(GetWindowLongPtrW(panel.window, GWL_EXSTYLE)), panel.dpi);
    const int borderW = frame.right - frame.left, borderH = frame.bottom - frame.top;
    int width = Px(panel, 310), height = Px(panel, 136);
    int capacity = std::max(1, count);
    if (!empty) {
        const int roomW = LayoutUnits(panel, availableW - borderW) - 2 * SideSpace;
        const int roomH = LayoutUnits(panel, availableH - borderH) - 2 * VerticalSpace;
        const int maxColumns = std::max(1, roomW / CellWidth);
        const int maxRows = std::max(1, roomH / CellHeight);
        int columns = std::min({7, count, maxColumns});
        int rows = std::min({6, maxRows, (count - 1) / columns + 1});
        // Grow monotonically towards a landscape panel without stranding a single
        // shortcut on a nearly empty row when the original 7-by-6 grid fills up.
        while (columns * rows < count && (columns < maxColumns || rows < maxRows)) {
            if (columns < maxColumns && (rows == maxRows || columns * CellWidth * 2 <= rows * CellHeight * 3)) ++columns;
            else ++rows;
        }
        int footer = 0;
        if (columns * rows < count) {
            footer = FooterHeight;
            rows = std::max(1, (roomH - footer) / CellHeight);
            capacity = rows * columns;
        }
        panel.columns = columns;
        width = Px(panel, columns * CellWidth + 2 * SideSpace);
        height = Px(panel, rows * CellHeight + 2 * VerticalSpace + footer);
    }
    panel.pages = empty ? 1 : (count - 1) / capacity + 1;
    panel.page = std::clamp(reveal >= 0 ? reveal / capacity : panel.page, 0, panel.pages - 1);
    panel.firstItem = panel.page * capacity;
    panel.visibleCount = std::min(capacity, count - panel.firstItem);
    width = std::min(availableW, width + borderW);
    height = std::min(availableH, height + borderH);
    POINT origin{area.left + (availableW - width) / 2, area.top + (availableH - height) / 2};
    if (panel.gesture == Gesture::MovingWindow) {
        RECT current{};
        GetWindowRect(panel.window, &current);
        origin = {current.left, current.top};
    } else if (*panel.position.device && _wcsicmp(panel.position.device, info.szDevice) == 0) {
        origin.x = area.left + std::clamp(MulDiv(panel.position.offset.x, panel.dpi, 96), 0, availableW - width);
        origin.y = area.top + std::clamp(MulDiv(panel.position.offset.y, panel.dpi, 96), 0, availableH - height);
    }
    SetWindowPos(panel.window, nullptr, origin.x, origin.y, width, height, SWP_NOZORDER | SWP_NOACTIVATE);
    PlaceChildren(panel);
    ShowWindow(panel.list, empty ? SW_HIDE : SW_SHOWNA);
    ShowWindow(panel.prompt, empty ? SW_SHOWNA : SW_HIDE);
    ShowWindow(panel.openButton, empty ? SW_SHOWNA : SW_HIDE);
    for (HWND child : {panel.previousButton, panel.pageNumber, panel.nextButton})
        ShowWindow(child, panel.pages > 1 ? SW_SHOWNA : SW_HIDE);
    if (panel.pages > 1) {
        const std::wstring position = std::to_wstring(panel.page + 1) + L" / " + std::to_wstring(panel.pages);
        SetWindowTextW(panel.pageNumber, position.c_str());
        EnableWindow(panel.previousButton, panel.page > 0);
        EnableWindow(panel.nextButton, panel.page + 1 < panel.pages);
    }
}

std::wstring CaptionInCell(HDC canvas, const std::wstring& text, int width) {
    if (!canvas || text.empty()) return text;
    SIZE full{}, dots{};
    int length = static_cast<int>(text.size());
    if (!GetTextExtentPoint32W(canvas, text.data(), length, &full) || full.cx <= width) return text;
    GetTextExtentPoint32W(canvas, L"…", 1, &dots);
    int fit = 0;
    GetTextExtentExPointW(canvas, text.data(), length, std::max(0, width - static_cast<int>(dots.cx)),
                          &fit, nullptr, &full);
    if (fit > 0 && IS_HIGH_SURROGATE(text[fit - 1])) --fit;
    return text.substr(0, fit) + L"…";
}

void PlaceTiles(Panel& panel, HDC canvas) {
    panel.tiles.clear();
    panel.hover = -1;
    if (!panel.visibleCount) return;
    RECT client{};
    GetClientRect(panel.list, &client);
    const int rows = (panel.visibleCount - 1) / panel.columns + 1;
    const int base = panel.visibleCount / rows, extra = panel.visibleCount % rows;
    const int iconSize = IconPixels(panel);
    int offsetX = 0, offsetY = 0;
    for (int r = 0; r < rows; ++r) {
        const int across = base + (r < extra ? 1 : 0);
        const int rowWidth = std::min(static_cast<int>(client.right), Px(panel, across * (CellWidth + 18)));
        const int start = (client.right - rowWidth) / 2;
        const int y = Px(panel, r * CellHeight);
        const int bottom = std::min(static_cast<int>(client.bottom), Px(panel, (r + 1) * CellHeight));
        for (int c = 0; c < across; ++c) {
            const int i = static_cast<int>(panel.tiles.size());
            int x = start + c * rowWidth / across;
            int right = start + (c + 1) * rowWidth / across;
            Tile tile;
            tile.rect = {x, y, right, bottom};
            const auto& name = panel.items[panel.firstItem + i].label;
            const int textWidth = right - x - Px(panel, 13);
            int fit = static_cast<int>(name.size());
            SIZE size{};
            if (canvas) GetTextExtentExPointW(canvas, name.c_str(), static_cast<int>(name.size()), textWidth,
                                              &fit, nullptr, &size);
            if (fit <= 0 || fit >= static_cast<int>(name.size())) tile.firstLine = name;
            else {
                int split = fit, best = INT_MAX;
                for (int k = 1; k <= fit; ++k) {
                    const wchar_t prev = name[k - 1], next = name[k];
                    if (IS_HIGH_SURROGATE(prev) || next == L' ') continue;
                    const bool boundary = prev == L' ' || prev == L'-' || prev == L'_' ||
                        (prev >= L'a' && prev <= L'z' && next >= L'A' && next <= L'Z') ||
                        ((prev >= 0x2E80) != (next >= 0x2E80));
                    SIZE prefix{}, suffix{};
                    GetTextExtentPoint32W(canvas, name.data(), k, &prefix);
                    GetTextExtentPoint32W(canvas, name.data() + k, static_cast<int>(name.size()) - k, &suffix);
                    if (suffix.cx > textWidth) continue;
                    int cost = std::abs(static_cast<int>(prefix.cx - suffix.cx)) + (boundary ? 0 : textWidth);
                    if (cost < best) { split = k; best = cost; }
                }
                if (split > 1 && IS_HIGH_SURROGATE(name[split - 1])) --split;
                tile.firstLine = name.substr(0, split);
                size_t tail = name.find_first_not_of(L' ', split);
                if (tail != std::wstring::npos) tile.secondLine = CaptionInCell(canvas, name.substr(tail), textWidth);
            }
            panel.tiles.push_back(std::move(tile));
            // Align the real list-view items with our painted cells for keyboard
            // navigation, native accessibility bounds, tooltips and hit testing.
            int iconX = (x + right - iconSize) / 2, iconY = y + Px(panel, 10);
            ListView_SetItemPosition32(panel.list, i, iconX - offsetX, iconY - offsetY);
            if (i == 0) {
                RECT native{};
                if (ListView_GetItemRect(panel.list, 0, &native, LVIR_ICON)) {
                    offsetX = (native.left + native.right - iconSize) / 2 - iconX;
                    offsetY = native.top - iconY;
                    ListView_SetItemPosition32(panel.list, 0, iconX - offsetX, iconY - offsetY);
                }
            }
        }
    }
}

int TileAt(const Panel& panel, POINT p) {
    const int inset = Px(panel, 3);
    for (size_t i = 0; i < panel.tiles.size(); ++i) {
        RECT card = panel.tiles[i].rect;
        InflateRect(&card, -inset, -inset);
        if (PtInRect(&card, p)) return static_cast<int>(i);
    }
    return -1;
}

Insertion InsertionAt(const Panel& panel, POINT point) {
    RECT grid{};
    GetClientRect(panel.list, &grid);
    if (!PtInRect(&grid, point)) return {};
    for (size_t i = 0; i < panel.tiles.size(); ++i) {
        const RECT& tile = panel.tiles[i].rect;
        if (point.y < tile.top || point.y >= tile.bottom) continue;
        const bool before = point.x < (tile.left + tile.right) / 2;
        const bool lastInRow = i + 1 == panel.tiles.size() || panel.tiles[i + 1].rect.top != tile.top;
        if (!before && !lastInRow) continue;
        const int width = std::max(2, Px(panel, 4)), pad = Px(panel, 6);
        const LONG x = std::clamp((before ? tile.left : tile.right) - width / 2, 0L, std::max(0L, grid.right - width));
        const int icon = IconPixels(panel);
        const LONG gx = std::clamp(point.x + pad, 0L, std::max(0L, grid.right - icon));
        const LONG gy = std::clamp(point.y + pad, 0L, std::max(0L, grid.bottom - icon));
        return {panel.firstItem + static_cast<int>(i) + (before ? 0 : 1),
                {x, tile.top + pad, x + width, tile.bottom - pad}, {gx, gy, gx + icon, gy + icon}};
    }
    return {};
}

void SetInsertion(Panel& panel, Insertion next) {
    auto invalidate = [&](const RECT& oldRect, const RECT& newRect) {
        if (EqualRect(&oldRect, &newRect)) return;
        if (!IsRectEmpty(&oldRect)) InvalidateRect(panel.list, &oldRect, FALSE);
        if (!IsRectEmpty(&newRect)) InvalidateRect(panel.list, &newRect, FALSE);
    };
    invalidate(panel.insertion.mark, next.mark);
    invalidate(panel.insertion.ghost, next.ghost);
    panel.insertion = next;
}

void SetHover(Panel& panel, int row) {
    if (row == panel.hover) return;
    for (int i : {panel.hover, row}) {
        if (i >= 0 && i < static_cast<int>(panel.tiles.size())) InvalidateRect(panel.list, &panel.tiles[i].rect, FALSE);
    }
    panel.hover = row;
}

void RoundBox(HDC dc, RECT rect, int radius, COLORREF fill, COLORREF edge) {
    SelectObject(dc, GetStockObject(DC_BRUSH));
    SelectObject(dc, GetStockObject(DC_PEN));
    SetDCBrushColor(dc, fill);
    SetDCPenColor(dc, edge);
    RoundRect(dc, rect.left, rect.top, rect.right, rect.bottom, radius * 2, radius * 2);
}

template<class DrawLine>
void DrawCaptionLines(const Panel& panel, const RECT& clip, int selected, DrawLine draw) {
    const int height = MulDiv(14, panel.dpi, 96);
    const int inset = Px(panel, 5), belowIcon = Px(panel, 10) + IconPixels(panel) + Px(panel, 2);
    for (int i = 0; i < static_cast<int>(panel.tiles.size()); ++i) {
        const auto& tile = panel.tiles[i];
        const RECT& cell = tile.rect;
        RECT visible{};
        if (!IntersectRect(&visible, &clip, &cell)) continue;
        const int count = tile.secondLine.empty() ? 1 : 2;
        const int top = (cell.top + belowIcon + cell.bottom - inset - count * height) / 2;
        RECT line{cell.left + inset, top, cell.right - inset, top + height};
        bool hot = i == panel.hover || i == selected;
        draw(tile.firstLine, line, hot);
        if (count == 2) {
            OffsetRect(&line, 0, height);
            draw(tile.secondLine, line, hot);
        }
    }
}

bool PaintSmoothCaptions(const Panel& panel, HDC dc, const RECT& clip, int selected) {
    if (!panel.captionFont) return false;
    Gdiplus::Graphics g(dc);
    if (g.SetPageUnit(Gdiplus::UnitPixel) != Gdiplus::Ok ||
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit) != Gdiplus::Ok) return false;
    Gdiplus::StringFormat format(Gdiplus::StringFormat::GenericTypographic());
    format.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap | Gdiplus::StringFormatFlagsNoFitBlackBox);
    format.SetAlignment(Gdiplus::StringAlignmentCenter);
    format.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    format.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
    Gdiplus::SolidBrush normal(Gdiplus::Color(255, 42, 54, 60)), active(Gdiplus::Color(255, 16, 64, 69));
    const float fontHeight = panel.captionFont->GetHeight(&g);
    DrawCaptionLines(panel, clip, selected, [&](const std::wstring& label, const RECT& line, bool hot) {
        const float height = std::max(fontHeight, static_cast<float>(line.bottom - line.top));
        Gdiplus::RectF rect(static_cast<float>(line.left), (line.top + line.bottom - height) * .5f,
                            static_cast<float>(line.right - line.left), height);
        g.DrawString(label.data(), static_cast<int>(label.size()), panel.captionFont.get(), rect,
                     &format, hot ? &active : &normal);
    });
    return true;
}

void PaintGrid(Panel& panel, HDC dc) {
    int saved = SaveDC(dc);
    RECT clip{};
    GetClipBox(dc, &clip);
    FillRect(dc, &clip, static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));
    SelectObject(dc, panel.font);
    SetBkMode(dc, TRANSPARENT);
    auto images = ListView_GetImageList(panel.list, LVSIL_NORMAL);
    const int iconSize = IconPixels(panel);
    const int selected = ListView_GetNextItem(panel.list, -1, LVNI_SELECTED);
    for (int i = 0; i < static_cast<int>(panel.tiles.size()); ++i) {
        const auto& tile = panel.tiles[i];
        RECT cell = tile.rect, intersection{};
        if (!IntersectRect(&intersection, &clip, &cell)) continue;
        RECT surface = cell;
        InflateRect(&surface, -Px(panel, 3), -Px(panel, 3));
        const bool hot = i == panel.hover || i == selected;
        const auto fill = hot ? RGB(231, 242, 243) : RGB(247, 249, 249);
        const bool dragging = panel.gesture == Gesture::Reordering && panel.firstItem + i == panel.pressedItem;
        RoundBox(dc, surface, Px(panel, 9), fill, dragging ? RGB(62, 140, 145) : hot ? RGB(180, 208, 210) : fill);
        const auto& item = panel.items[panel.firstItem + i];
        int x = (cell.left + cell.right - iconSize) / 2, y = cell.top + Px(panel, 10);
        if (images) ImageList_Draw(images, panel.icons.Index(item), dc, x, y, ILD_TRANSPARENT);
    }
    if (!PaintSmoothCaptions(panel, dc, clip, selected)) {
        DrawCaptionLines(panel, clip, selected, [&](const std::wstring& label, RECT line, bool hot) {
            SetTextColor(dc, hot ? RGB(16, 64, 69) : RGB(42, 54, 60));
            DrawTextW(dc, label.c_str(), -1, &line, DT_CENTER | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
        });
    }
    if (panel.insertion.before >= 0) {
        if (images && panel.pressedItem >= 0) {
            IMAGELISTDRAWPARAMS drag{sizeof(drag)};
            drag.himl = images;
            drag.i = panel.icons.Index(panel.items[panel.pressedItem]);
            drag.hdcDst = dc;
            drag.x = panel.insertion.ghost.left;
            drag.y = panel.insertion.ghost.top;
            drag.rgbBk = CLR_NONE;
            drag.fStyle = ILD_TRANSPARENT;
            drag.fState = ILS_ALPHA;
            drag.Frame = 188;
            ImageList_DrawIndirect(&drag);
        }
        SetDCBrushColor(dc, RGB(0, 116, 124));
        FillRect(dc, &panel.insertion.mark, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    }
    RestoreDC(dc, saved);
}

void PaintFrame(Panel& panel, HDC dc) {
    int saved = SaveDC(dc);
    RECT client{};
    GetClientRect(panel.window, &client);
    RoundBox(dc, client, Px(panel, 13), RGB(255, 255, 255), RGB(204, 214, 218));
    RestoreDC(dc, saved);
}

void PaintFolderButton(const Panel& panel, const DRAWITEMSTRUCT& button) {
    HDC dc = button.hDC;
    int saved = SaveDC(dc);
    RECT r = button.rcItem;
    const bool pressed = (button.itemState & ODS_SELECTED) != 0;
    RoundBox(dc, r, Px(panel, 7), pressed ? RGB(224, 238, 238) : RGB(246, 249, 249), RGB(213, 224, 224));
    SetDCPenColor(dc, RGB(65, 105, 109));
    SelectObject(dc, GetStockObject(HOLLOW_BRUSH));
    POINT folder[] = {{12,10},{17,10},{19,12},{26,12},{26,21},{12,21},{12,10}};
    for (auto& pt : folder) { pt.x = Px(panel, pt.x); pt.y = Px(panel, pt.y); }
    Polyline(dc, folder, ARRAYSIZE(folder));
    SetBkMode(dc, TRANSPARENT);
    SelectObject(dc, panel.font);
    SetTextColor(dc, RGB(48, 77, 82));
    r.left = Px(panel, 33);
    DrawTextW(dc, L"打开文件夹", -1, &r, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    if (button.itemState & ODS_FOCUS) {
        RECT focus = button.rcItem; InflateRect(&focus, -Px(panel, 4), -Px(panel, 4)); DrawFocusRect(dc, &focus);
    }
    RestoreDC(dc, saved);
}

void RenderPage(Panel& panel, int reveal, bool selected) {
    const bool hadFocus = GetForegroundWindow() == panel.window;
    panel.insertion = {};
    panel.tiles.clear();
    Layout(panel, MonitorFromWindow(panel.window, MONITOR_DEFAULTTONEAREST), reveal);
    SendMessageW(panel.list, WM_SETREDRAW, FALSE, 0);
    ListView_DeleteAllItems(panel.list);
    RECT grid{};
    GetClientRect(panel.list, &grid);
    // Native list-view bounds must also fit columns that round down by one pixel.
    int slotWidth = std::clamp(static_cast<int>(grid.right) / panel.columns, 1, Px(panel, CellWidth));
    ListView_SetIconSpacing(panel.list, slotWidth, Px(panel, CellHeight));
    HDC canvas = GetDC(panel.list);
    HGDIOBJ oldFont = canvas && panel.font ? SelectObject(canvas, panel.font) : nullptr;
    for (int i = 0; i < panel.visibleCount; ++i) {
        auto& item = panel.items[panel.firstItem + i];
        std::wstring caption = CaptionInCell(canvas, item.label, Px(panel, CellWidth - 12));
        LVITEMW row{};
        row.mask = LVIF_TEXT | LVIF_IMAGE;
        row.iItem = i;
        row.pszText = caption.data();
        row.iImage = panel.icons.Index(item);
        ListView_InsertItem(panel.list, &row);
    }
    PlaceTiles(panel, canvas);
    if (oldFont) SelectObject(canvas, oldFont);
    if (canvas) ReleaseDC(panel.list, canvas);
    if (panel.visibleCount) {
        int focus = std::clamp(reveal - panel.firstItem, 0, panel.visibleCount - 1);
        if (panel.gesture == Gesture::Reordering) {
            const int sourceRow = panel.pressedItem - panel.firstItem;
            selected = sourceRow >= 0 && sourceRow < panel.visibleCount;
            if (selected) focus = sourceRow;
        }
        ListView_SetItemState(panel.list, focus, LVIS_FOCUSED | (selected ? LVIS_SELECTED : 0),
                              LVIS_FOCUSED | LVIS_SELECTED);
    }
    SendMessageW(panel.list, WM_SETREDRAW, TRUE, 0);
    ShowWindow(panel.list, panel.visibleCount ? SW_SHOWNA : SW_HIDE);
    if (hadFocus) SetFocus(panel.items.empty() ? panel.openButton : panel.list);
    InvalidateRect(panel.list, nullptr, TRUE);
    InvalidateRect(panel.window, nullptr, FALSE);
    LoadIcons(panel);
}

bool Reload(Panel& panel, int reveal = -1, bool onlyIfChanged = false) {
    std::vector<Shortcut> items;
    DWORD error = ReadShortcuts(panel.directory, items);
    if (error != ERROR_SUCCESS) {
        ReportError(panel.window, L"无法读取快捷方式文件夹。", error);
        return false;
    }
    if (onlyIfChanged && SameShortcuts(panel.items, items)) return true;
    if (panel.gesture == Gesture::Reordering || (panel.gesture == Gesture::Pressed && panel.pressedItem >= 0))
        EndPress(panel, false);
    const int row = ListView_GetNextItem(panel.list, -1, LVNI_FOCUSED);
    int focus = -1;
    const bool selected = row >= 0 && (ListView_GetItemState(panel.list, row, LVIS_SELECTED) != 0);
    if (row >= 0 && row < panel.visibleCount) {
        int previous = panel.firstItem + row;
        const auto& path = panel.items[previous].path;
        if (previous < static_cast<int>(items.size()) && items[previous].path == path) focus = previous;
        else {
            auto found = std::find_if(items.begin(), items.end(), [&](const Shortcut& item) { return item.path == path; });
            if (found != items.end()) focus = static_cast<int>(found - items.begin());
        }
    }
    panel.icons.Prune(items);
    panel.items = std::move(items);
    RenderPage(panel, reveal >= 0 ? reveal : focus, reveal >= 0 || selected);
    return true;
}

void ChangePage(Panel& panel, int delta) {
    int next = std::clamp(panel.page + delta, 0, panel.pages - 1);
    if (next == panel.page) return;
    if (panel.gesture == Gesture::Pressed) EndPress(panel, false);
    panel.page = next;
    RenderPage(panel, -1, true);
}

void OpenItem(Panel& panel, const std::wstring& path,
              bool (*action)(HWND, const std::wstring&) = OpenWithShell) {
    if (panel.busy || panel.closePending) return;
    panel.busy = true;
    // Shell handlers may pump messages. Keep our input alive during the call.
    const std::wstring target = path;
    const bool opened = action(panel.window, target);
    panel.busy = false;
    if (opened || panel.closePending) {
        panel.closePending = true;
        PostMessageW(panel.window, WM_CLOSE, 0, 0);
    }
}

void Drop(Panel& panel, HDROP drop) {
    const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
    std::wstring firstFailed;
    DWORD firstError = ERROR_SUCCESS;
    for (UINT i = 0; i < count; ++i) {
        UINT size = DragQueryFileW(drop, i, nullptr, 0);
        std::wstring path(size + 1, L'\0');
        path.resize(DragQueryFileW(drop, i, path.data(), size + 1));
        DWORD error = AddToDrawer(panel.directory, path);
        if (error != ERROR_SUCCESS && firstError == ERROR_SUCCESS) {
            firstError = error;
            firstFailed = path;
        }
    }
    DragFinish(drop);
    SetTimer(panel.window, ReloadTimer, 90, nullptr);
    if (firstError) ReportError(panel.window, L"部分项目未能添加。\n" + firstFailed, firstError);
}

void ShowMenu(Panel& panel, HWND source, POINT point) {
    const bool keyboard = point.x == -1 && point.y == -1;
    int row = -1;
    if (keyboard && (source == panel.list || GetFocus() == panel.list)) {
        row = ListView_GetNextItem(panel.list, -1, LVNI_FOCUSED);
    } else if (!keyboard && IsWindowVisible(panel.list)) {
        POINT local = point;
        ScreenToClient(panel.list, &local);
        RECT client{};
        GetClientRect(panel.list, &client);
        if (PtInRect(&client, local)) row = TileAt(panel, local);
    }
    const bool onItem = row >= 0 && row < panel.visibleCount;
    Shortcut target;
    bool repeated = false;
    if (onItem) {
        target = panel.items[panel.firstItem + row];
        repeated = std::count_if(panel.items.begin(), panel.items.end(), [&](const Shortcut& s) {
            return s.path == target.path;
        }) > 1;
        ListView_SetItemState(panel.list, row, LVIS_FOCUSED | LVIS_SELECTED, LVIS_FOCUSED | LVIS_SELECTED);
    }
    if (keyboard && onItem) {
        RECT bounds{};
        ListView_GetItemRect(panel.list, row, &bounds, LVIR_ICON);
        point = {(bounds.left + bounds.right) / 2, bounds.bottom};
        ClientToScreen(panel.list, &point);
    } else if (keyboard) {
        RECT bounds{};
        GetWindowRect(panel.window, &bounds);
        point = {(bounds.left + bounds.right) / 2, (bounds.top + bounds.bottom) / 2};
    }
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    std::wstring destination;
    if (onItem) {
        destination = ShortcutFileTarget(target.path);
        AppendMenuW(menu, MF_STRING | (destination.empty() ? MF_GRAYED : 0),
                    OpenTargetFolder, L"打开来源文件夹(&O)");
        AppendMenuW(menu, MF_STRING, DeleteShortcut, L"删除快捷方式(&D)");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    } else {
        AppendMenuW(menu, MF_STRING, OpenFolder, L"打开快捷方式文件夹(&O)");
    }
    AppendMenuW(menu, MF_STRING | (StartupEnabled() ? MF_CHECKED : MF_UNCHECKED),
                ToggleStartup, L"登录时自动启动(&A)");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, ExitProgram, L"退出快捷抽屉(&X)");
    SetForegroundWindow(panel.window);
    UINT command = TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY,
                                  point.x, point.y, 0, panel.window, nullptr);
    DestroyMenu(menu);
    switch (command) {
    case DeleteShortcut:
        if (onItem && IsWindow(panel.window) && !panel.busy && !panel.closePending) {
            panel.busy = true;
            DWORD error = RemoveShortcut(panel.window, panel.directory, target, repeated);
            if (error != ERROR_SUCCESS && error != ERROR_CANCELLED) {
                ReportError(panel.window, L"无法删除“" + target.label + L"”。", error);
            }
            panel.busy = false;
            if (panel.closePending) PostMessageW(panel.window, WM_CLOSE, 0, 0);
            else Reload(panel);
        }
        break;
    case OpenFolder:
        OpenItem(panel, panel.directory);
        break;
    case OpenTargetFolder:
        if (!destination.empty()) OpenItem(panel, destination, RevealInExplorer);
        break;
    case ToggleStartup: {
        LONG result = SetStartup(!StartupEnabled());
        if (result != ERROR_SUCCESS) ReportError(panel.window, L"无法更改登录自启设置。", result);
        break;
    }
    case ExitProgram:
        PostMessageW(panel.host, QuitDrawer, 0, 0);
        PostMessageW(panel.window, WM_CLOSE, 0, 0);
        break;
    }
}

void BeginPress(Panel& panel, HWND source, POINT point) {
    if (panel.busy || panel.closePending || panel.gesture != Gesture::Idle) return;
    const int row = source == panel.list ? TileAt(panel, point) : -1;
    if (row >= 0) {
        SetFocus(panel.list);
        ListView_SetItemState(panel.list, row, LVIS_FOCUSED | LVIS_SELECTED, LVIS_FOCUSED | LVIS_SELECTED);
    }
    RECT bounds{};
    GetWindowRect(panel.window, &bounds);
    panel.moveStart = {bounds.left, bounds.top};
    panel.moveMonitor = MonitorFromWindow(panel.window, MONITOR_DEFAULTTONEAREST);
    ClientToScreen(source, &point);
    panel.pressStart = point;
    panel.pressedItem = row >= 0 ? panel.firstItem + row : -1;
    panel.gesture = Gesture::Pressed;
    SetCapture(panel.window);
}

int DragPageAt(const Panel& panel, POINT screen) {
    if (panel.pages <= 1) return 0;
    RECT bounds{};
    if (panel.page > 0 && GetWindowRect(panel.previousButton, &bounds) && PtInRect(&bounds, screen)) return -1;
    if (panel.page + 1 < panel.pages && GetWindowRect(panel.nextButton, &bounds) && PtInRect(&bounds, screen)) return 1;
    return 0;
}

void UpdateReorder(Panel& panel, POINT screen) {
    panel.dragPointer = screen;
    const int direction = DragPageAt(panel, screen);
    if (direction != panel.dragPage) {
        KillTimer(panel.window, DragPageTimer);
        panel.dragPage = direction;
        if (direction) SetTimer(panel.window, DragPageTimer, 550, nullptr);
    }
    ScreenToClient(panel.list, &screen);
    SetInsertion(panel, InsertionAt(panel, screen));
    SetCursor(LoadCursorW(nullptr, panel.insertion.before >= 0 || direction ? IDC_HAND : IDC_NO));
}

void MoveWithPointer(Panel& panel, POINT screen) {
    const LONG dx = screen.x - panel.pressStart.x, dy = screen.y - panel.pressStart.y;
    if (panel.gesture == Gesture::Pressed) {
        if (std::abs(dx) < GetSystemMetricsForDpi(SM_CXDRAG, panel.dpi) &&
            std::abs(dy) < GetSystemMetricsForDpi(SM_CYDRAG, panel.dpi)) return;
        panel.gesture = panel.pressedItem >= 0 ? Gesture::Reordering : Gesture::MovingWindow;
        SetHover(panel, -1);
        int row = panel.pressedItem - panel.firstItem;
        if (row >= 0 && row < panel.visibleCount) InvalidateRect(panel.list, &panel.tiles[row].rect, FALSE);
    }
    if (panel.gesture == Gesture::Reordering) UpdateReorder(panel, screen);
    else if (panel.gesture == Gesture::MovingWindow)
        SetWindowPos(panel.window, nullptr, panel.moveStart.x + dx, panel.moveStart.y + dy, 0, 0,
                     SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

void FinishMove(Panel& panel) {
    RECT bounds{};
    if (!GetWindowRect(panel.window, &bounds) ||
        (bounds.left == panel.moveStart.x && bounds.top == panel.moveStart.y)) return;
    HMONITOR monitor = MonitorFromWindow(panel.window, MONITOR_DEFAULTTONEAREST);
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(monitor, &info)) return;
    wcscpy_s(panel.position.device, info.szDevice);
    auto remember = [&] {
        panel.position.offset = {MulDiv(std::max(0L, bounds.left - info.rcWork.left), 96, panel.dpi),
                                 MulDiv(std::max(0L, bounds.top - info.rcWork.top), 96, panel.dpi)};
    };
    remember();
    if (monitor != panel.moveMonitor) {
        const int row = ListView_GetNextItem(panel.list, -1, LVNI_FOCUSED);
        const bool selected = row >= 0 && ListView_GetItemState(panel.list, row, LVIS_SELECTED);
        RenderPage(panel, row < 0 ? -1 : panel.firstItem + row, selected);
    } else {
        Layout(panel, monitor);
    }
    GetWindowRect(panel.window, &bounds);
    remember();
    SaveDrawerPosition(panel.position);
}

void EndPress(Panel& panel, bool released, POINT screen) {
    if (panel.gesture == Gesture::Idle) return;
    if (released) MoveWithPointer(panel, screen);
    const Gesture gesture = panel.gesture;
    const int source = panel.pressedItem, before = panel.insertion.before;
    panel.gesture = Gesture::Idle;
    panel.pressedItem = -1;
    if (GetCapture() == panel.window) ReleaseCapture();
    if (gesture == Gesture::Reordering) {
        KillTimer(panel.window, DragPageTimer);
        panel.dragPage = 0;
        SetInsertion(panel, {});
        SetCursor(LoadCursorW(nullptr, IDC_ARROW));
        const int row = source - panel.firstItem;
        if (row >= 0 && row < panel.visibleCount) InvalidateRect(panel.list, &panel.tiles[row].rect, FALSE);
        if (!released || before < 0 || before == source || before == source + 1) return;
        const DWORD error = MoveShortcut(panel.directory, panel.items, source, before);
        if (error) {
            Reload(panel);
            ReportError(panel.window, error == ERROR_RETRY ? L"列表已更改，请重新拖动快捷方式。" : L"无法保存快捷方式的顺序。", error);
        } else Reload(panel, source < before ? before - 1 : before);
    } else if (gesture == Gesture::MovingWindow) {
        FinishMove(panel);
    } else if (released && source >= 0) {
        const int row = source - panel.firstItem;
        ScreenToClient(panel.list, &screen);
        if (row >= 0 && row < panel.visibleCount && TileAt(panel, screen) == row) OpenItem(panel, panel.items[source].path);
    }
}

LRESULT CALLBACK ChildProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam,
                           UINT_PTR, DWORD_PTR data) {
    auto& panel = *reinterpret_cast<Panel*>(data);
    if (message == WM_CONTEXTMENU || message == WM_DROPFILES)
        return SendMessageW(panel.window, message, wParam, lParam);
    POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
    if ((message == WM_LBUTTONDOWN || message == WM_LBUTTONDBLCLK) &&
        (window == panel.list || window == panel.prompt || window == panel.pageNumber)) {
        BeginPress(panel, window, point);
        return 0;
    }
    if (window != panel.list) return DefSubclassProc(window, message, wParam, lParam);
    switch (message) {
    case WM_MOUSEMOVE: {
        int next = TileAt(panel, point);
        if (next != panel.hover) {
            TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, window, 0};
            TrackMouseEvent(&track);
            SetHover(panel, next);
        }
        break;
    }
    case WM_LBUTTONUP:
        return 0;
    case WM_MOUSELEAVE:
        SetHover(panel, -1);
        break;
    }
    return DefSubclassProc(window, message, wParam, lParam);
}

LRESULT CALLBACK PanelProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    auto panel = reinterpret_cast<Panel*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        panel = static_cast<Panel*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
        panel->window = window;
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(panel));
    }
    if (!panel) return DefWindowProcW(window, message, wParam, lParam);
    switch (message) {
    case WM_LBUTTONDOWN:
        BeginPress(*panel, window, {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)});
        return 0;
    case WM_MOUSEMOVE: {
        if (panel->gesture != Gesture::Idle && (wParam & MK_LBUTTON)) {
            POINT cursor{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            ClientToScreen(window, &cursor);
            if (panel->gesture == Gesture::MovingWindow) GetCursorPos(&cursor);
            MoveWithPointer(*panel, cursor);
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        ClientToScreen(window, &point);
        EndPress(*panel, true, point);
        return 0;
    }
    case WM_CANCELMODE:
    case WM_CAPTURECHANGED:
        EndPress(*panel, false);
        break;
    case WM_SIZE: {
        const int width = LOWORD(lParam), height = HIWORD(lParam);
        if (width > 1 && height > 1 && (width != panel->regionWidth || height != panel->regionHeight)) {
            panel->regionWidth = width;
            panel->regionHeight = height;
            int diameter = Px(*panel, 26);
            HRGN outline = CreateRoundRectRgn(0, 0, width + 1, height + 1, diameter, diameter);
            if (outline && !SetWindowRgn(window, outline, TRUE)) DeleteObject(outline);
        }
        if (panel->list) PlaceChildren(*panel);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT paint{};
        HDC dc = BeginPaint(window, &paint);
        PaintFrame(*panel, dc);
        EndPaint(window, &paint);
        return 0;
    }
    case WM_PRINTCLIENT:
        PaintFrame(*panel, reinterpret_cast<HDC>(wParam));
        return 0;
    case WM_DRAWITEM: {
        auto button = reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
        if (button && button->hwndItem == panel->openButton) { PaintFolderButton(*panel, *button); return TRUE; }
        break;
    }
    case WM_DPICHANGED:
        if (panel->list) {
            ApplyDpi(*panel);
            const auto& bounds = *reinterpret_cast<RECT*>(lParam);
            SetWindowPos(window, nullptr, bounds.left, bounds.top, bounds.right - bounds.left,
                         bounds.bottom - bounds.top, SWP_NOZORDER | SWP_NOACTIVATE);
            Reload(*panel);
        }
        return 0;
    case WM_DISPLAYCHANGE:
    case WM_SETTINGCHANGE:
        if (panel->list) SetTimer(window, DisplayTimer, 90, nullptr);
        return 0;
    case WM_CTLCOLORSTATIC:
        SetBkColor(reinterpret_cast<HDC>(wParam), RGB(255, 255, 255));
        SetTextColor(reinterpret_cast<HDC>(wParam), RGB(83, 106, 111));
        return reinterpret_cast<LRESULT>(GetStockObject(WHITE_BRUSH));
    case WM_NOTIFY: {
        auto header = reinterpret_cast<NMHDR*>(lParam);
        if (header->hwndFrom != panel->list) break;
        if (header->code == NM_CUSTOMDRAW) {
            auto draw = reinterpret_cast<NMLVCUSTOMDRAW*>(lParam);
            if (draw->nmcd.dwDrawStage == CDDS_PREPAINT) {
                PaintGrid(*panel, draw->nmcd.hdc);
                return CDRF_SKIPDEFAULT;
            }
            return CDRF_DODEFAULT;
        } else if (header->code == LVN_ITEMCHANGED) {
            auto changed = reinterpret_cast<NMLISTVIEW*>(lParam);
            if ((changed->uChanged & LVIF_STATE) && changed->iItem >= 0 &&
                changed->iItem < static_cast<int>(panel->tiles.size()))
                InvalidateRect(panel->list, &panel->tiles[changed->iItem].rect, FALSE);
        } else if (header->code == NM_CLICK) {
            const int row = TileAt(*panel, reinterpret_cast<NMITEMACTIVATE*>(lParam)->ptAction);
            if (row >= 0 && row < panel->visibleCount) OpenItem(*panel, panel->items[panel->firstItem + row].path);
        } else if (header->code == LVN_GETINFOTIPW) {
            auto tip = reinterpret_cast<NMLVGETINFOTIPW*>(lParam);
            if (tip->iItem >= 0 && tip->iItem < panel->visibleCount)
                wcsncpy_s(tip->pszText, tip->cchTextMax, panel->items[panel->firstItem + tip->iItem].label.c_str(), _TRUNCATE);
        }
        return 0;
    }
    case WM_COMMAND:
        if (LOWORD(wParam) == OpenFolder) OpenItem(*panel, panel->directory);
        else if (LOWORD(wParam) == PreviousPage) ChangePage(*panel, -1);
        else if (LOWORD(wParam) == NextPage) ChangePage(*panel, 1);
        return 0;
    case WM_CONTEXTMENU:
        if (panel->gesture != Gesture::Idle) { EndPress(*panel, false); return 0; }
        ShowMenu(*panel, reinterpret_cast<HWND>(wParam), {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)});
        return 0;
    case WM_DROPFILES:
        Drop(*panel, reinterpret_cast<HDROP>(wParam));
        return 0;
    case WM_TIMER:
        if (wParam == ReloadTimer || wParam == DisplayTimer) {
            KillTimer(window, wParam);
            Reload(*panel, -1, wParam == ReloadTimer);
        } else if (wParam == DragPageTimer && panel->gesture == Gesture::Reordering) {
            const int direction = DragPageAt(*panel, panel->dragPointer);
            if (direction && direction == panel->dragPage) ChangePage(*panel, direction);
            UpdateReorder(*panel, panel->dragPointer);
        }
        return 0;
    case IconArrived: {
        std::unique_ptr<IconResult> result(reinterpret_cast<IconResult*>(lParam));
        if (result->generation == iconGeneration) {
            const int image = panel->icons.Store(result->request.item, result->icon);
            if (image > 0) {
                LVITEMW row{};
                row.mask = LVIF_IMAGE;
                row.iImage = image;
                for (int index : result->request.rows) {
                    row.iItem = index;
                    ListView_SetItem(panel->list, &row);
                }
            }
        }
        return 0;
    }
    case IconsFinished:
        if (wParam == iconGeneration) panel->icons.Save();
        return 0;
    case WM_CLOSE:
        if (panel->busy) panel->closePending = true;
        else {
            EndPress(*panel, false);
            EndMenu();
            DestroyWindow(window);
        }
        return 0;
    case WM_DESTROY:
        panel->gesture = Gesture::Idle;
        ++iconGeneration;
        panel->icons.Save();
        SendMessageW(panel->host, DrawerClosing, reinterpret_cast<WPARAM>(window), 0);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

bool MakeChildren(Panel& panel, HINSTANCE instance) {
    panel.list = CreateWindowExW(0, WC_LISTVIEWW, L"快捷方式", WS_CHILD | WS_TABSTOP | LVS_ICON |
        LVS_NOSCROLL | LVS_SINGLESEL | LVS_NOLABELWRAP | LVS_SHAREIMAGELISTS, 0, 0, 1, 1,
        panel.window, nullptr, instance, nullptr);
    panel.prompt = CreateWindowExW(0, L"STATIC", L"把快捷方式拖到这里", WS_CHILD | SS_CENTER,
                                   0, 0, 1, 1, panel.window, nullptr, instance, nullptr);
    panel.openButton = CreateWindowExW(0, L"BUTTON", L"打开文件夹", WS_CHILD | WS_TABSTOP |
        BS_OWNERDRAW, 0, 0, 1, 1, panel.window, reinterpret_cast<HMENU>(OpenFolder), instance, nullptr);
    panel.previousButton = CreateWindowExW(0, L"BUTTON", L"上一页", WS_CHILD | WS_TABSTOP | BS_PUSHBUTTON,
        0, 0, 1, 1, panel.window, reinterpret_cast<HMENU>(PreviousPage), instance, nullptr);
    panel.pageNumber = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | SS_CENTER | SS_CENTERIMAGE,
        0, 0, 1, 1, panel.window, nullptr, instance, nullptr);
    panel.nextButton = CreateWindowExW(0, L"BUTTON", L"下一页", WS_CHILD | WS_TABSTOP | BS_PUSHBUTTON,
        0, 0, 1, 1, panel.window, reinterpret_cast<HMENU>(NextPage), instance, nullptr);
    for (HWND child : {panel.list, panel.prompt, panel.openButton, panel.previousButton,
                       panel.pageNumber, panel.nextButton}) {
        if (!child) return false;
        SetWindowSubclass(child, ChildProc, 1, reinterpret_cast<DWORD_PTR>(&panel));
        DragAcceptFiles(child, TRUE);
    }
    DragAcceptFiles(panel.window, TRUE);
    ListView_SetExtendedListViewStyle(panel.list, LVS_EX_DOUBLEBUFFER | LVS_EX_INFOTIP);
    ListView_SetBkColor(panel.list, RGB(255, 255, 255));
    ListView_SetTextBkColor(panel.list, CLR_NONE);
    ApplyDpi(panel);
    return true;
}

int PanelLoop(Panel& panel, HANDLE hostProcess, HANDLE changes) {
    for (;;) {
        HANDLE handles[2]{};
        DWORD count = 0;
        if (hostProcess) handles[count++] = hostProcess;
        if (changes != INVALID_HANDLE_VALUE) handles[count++] = changes;
        DWORD result = MsgWaitForMultipleObjectsEx(count, handles, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (result == WAIT_FAILED) return 1;
        if (result < WAIT_OBJECT_0 + count) {
            if (handles[result - WAIT_OBJECT_0] == hostProcess) {
                DestroyWindow(panel.window);
            } else {
                if (!FindNextChangeNotification(changes)) changes = INVALID_HANDLE_VALUE;
                SetTimer(panel.window, ReloadTimer, 90, nullptr);
            }
        }
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) return 0;
            if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE) {
                if (panel.gesture == Gesture::Reordering || (panel.gesture == Gesture::Pressed && panel.pressedItem >= 0))
                    EndPress(panel, false);
                else SendMessageW(panel.window, WM_CLOSE, 0, 0);
                continue;
            }
            if (msg.message == WM_KEYDOWN && panel.pages > 1 && (msg.wParam == VK_PRIOR || msg.wParam == VK_NEXT)) {
                ChangePage(panel, msg.wParam == VK_NEXT ? 1 : -1);
                if (panel.gesture == Gesture::Reordering) UpdateReorder(panel, panel.dragPointer);
                continue;
            }
            if (msg.message == WM_KEYDOWN && msg.wParam == VK_RETURN) {
                if (panel.gesture != Gesture::Idle) continue;
                if (msg.hwnd == panel.previousButton || msg.hwnd == panel.nextButton || msg.hwnd == panel.openButton)
                    SendMessageW(msg.hwnd, BM_CLICK, 0, 0);
                else if (panel.items.empty()) OpenItem(panel, panel.directory);
                else {
                    int row = ListView_GetNextItem(panel.list, -1, LVNI_FOCUSED);
                    if (row >= 0 && row < panel.visibleCount) OpenItem(panel, panel.items[panel.firstItem + row].path);
                }
                continue;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
}
}

int RunDrawer(HINSTANCE instance) {
    Panel panel;
    panel.host = FindWindowW(HostClass, nullptr);
    if (!panel.host) return 1;
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    DWORD error = ShortcutDirectory(panel.directory);
    if (error != ERROR_SUCCESS) {
        ReportError(nullptr, L"无法创建快捷方式文件夹。", error);
        if (SUCCEEDED(com)) CoUninitialize();
        return 1;
    }
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&controls);
    WNDCLASSW wc{};
    wc.hInstance = instance;
    wc.lpfnWndProc = PanelProc;
    wc.lpszClassName = DrawerClass;
    wc.style = CS_DROPSHADOW;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(1));
    wc.hbrBackground = reinterpret_cast<HBRUSH>(GetStockObject(WHITE_BRUSH));
    RegisterClassW(&wc);
    panel.position = ReadDrawerPosition();
    MONITORINFO monitor{sizeof(monitor)};
    GetMonitorInfoW(OpeningMonitor(panel.position), &monitor);
    const RECT area = monitor.rcWork;
    HWND window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, DrawerClass, AppTitle,
        WS_POPUP | WS_CLIPCHILDREN, (area.left + area.right) / 2, (area.top + area.bottom) / 2,
        1, 1, nullptr, nullptr, instance, &panel);
    if (!window) return 1;
    const HANDLE changes = FindFirstChangeNotificationW(panel.directory.c_str(), FALSE,
        FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_ATTRIBUTES);
    DWORD hostId = 0;
    GetWindowThreadProcessId(panel.host, &hostId);
    HANDLE hostProcess = OpenProcess(SYNCHRONIZE, FALSE, hostId);
    int exitCode = 0;
    if (MakeChildren(panel, instance) && Reload(panel) &&
        SendMessageW(panel.host, DrawerReady, reinterpret_cast<WPARAM>(window), 0)) {
        ShowWindow(window, SW_SHOWNORMAL);
        ActivatePanel(window);
        SetFocus(panel.items.empty() ? panel.openButton : panel.list);
        SendMessageW(window, WM_CHANGEUISTATE, MAKEWPARAM(UIS_SET, UISF_HIDEFOCUS), 0);
        exitCode = PanelLoop(panel, hostProcess, changes);
    }
    if (IsWindow(window)) DestroyWindow(window);
    if (hostProcess) CloseHandle(hostProcess);
    if (changes != INVALID_HANDLE_VALUE) FindCloseChangeNotification(changes);
    if (panel.font) DeleteObject(panel.font);
    if (SUCCEEDED(com)) CoUninitialize();
    return exitCode;
}
