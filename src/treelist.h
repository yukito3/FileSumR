#pragma once

#include "model.h"

#include <commctrl.h>
#include <uxtheme.h>

#include <string>
#include <unordered_map>
#include <vector>

// Notifications sent to the parent window. wParam is a node id (or NONE).
constexpr UINT WM_TL_SELCHANGED = WM_APP + 10;
constexpr UINT WM_TL_CONTEXT    = WM_APP + 11;  // lParam: screen position
constexpr UINT WM_TL_COPY       = WM_APP + 12;  // Ctrl+C

// Tree view with columns and a usage bar per row. Only the expanded rows are held, and
// only the visible ones are drawn, so it stays instant with millions of entries.
class TreeList {
public:
    enum Column {
        COL_NAME,
        COL_PCT,
        COL_ALLOC,
        COL_SIZE,
        COL_FILES,
        COL_DIRS,
        COL_MTIME,
        COL_COUNT
    };

    static bool registerClass(HINSTANCE inst);
    HWND        create(HWND parent, HINSTANCE inst);
    HWND        hwnd() const { return hwnd_; }

    void setFont(HFONT font, int dpi);
    void setTree(const Tree* tree);
    void setShowFiles(bool show);
    // Text (and an optional 0..1 progress bar; negative hides it) shown while there are
    // no rows.
    void     setOverlay(const std::wstring& text, double progress);
    void     selectNode(uint32_t node);
    uint32_t selected() const;

private:
    struct Row {
        uint32_t node;
        uint16_t depth;
        uint8_t  expanded;
        uint8_t  hasKids;
    };

    static LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM w, LPARAM l);
    LRESULT                 handle(UINT m, WPARAM w, LPARAM l);

    void    onCreate();
    void    onDestroy();
    void    onPaint();
    void    onVScroll(int code);
    void    onHScroll(int code);
    void    onWheel(int delta);
    void    onClick(int x, int y, bool dbl);
    void    onMouseMove(int y);
    void    onContextMenu(LPARAM l);
    bool    onKey(WPARAM vk);
    LRESULT onNotify(NMHDR* hdr);

    void layout();
    int  totalWidth() const;
    int  visibleRows(int clientHeight) const;
    int  rowAt(int y) const;
    void scrollTo(int row);
    void ensureVisible(int row);
    void setSel(int row);
    void selectParent(int row);
    void notifySel();

    Row  makeRow(uint32_t node, uint16_t depth) const;
    void listChildren(uint32_t dir, std::vector<uint32_t>& out) const;
    void expandRow(int row);
    void collapseRow(int row);
    void toggleRow(int row);
    void rebuild();
    void buildRows(uint32_t node, uint16_t depth, const std::vector<uint32_t>& expanded);
    void setSort(int column);
    void updateSortArrow();

    void drawRow(HDC dc, int index, int y, int clientWidth);
    void drawNameCell(HDC dc, const RECT& cell, const Row& r, const Node& n);
    void drawPercentCell(HDC dc, const RECT& cell, const Node& n);
    void drawCellText(HDC dc, const RECT& cell, const wchar_t* text, int len, bool right);
    void drawGlyph(HDC dc, int x, int y, bool open);
    void drawOverlay(HDC dc, const RECT& body);
    int  iconFor(const Node& n, std::wstring_view name);
    int  queryIcon(const wchar_t* name, DWORD attrs);

    HWND        hwnd_   = nullptr;
    HWND        header_ = nullptr;
    const Tree* tree_   = nullptr;

    std::vector<Row>      rows_;
    std::vector<uint32_t> tmp_;
    int                   sel_ = -1;
    int                   hot_ = -1;
    int                   scrollY_ = 0;  // first visible row
    int                   scrollX_ = 0;  // pixels
    int                   wheelAcc_ = 0;
    bool                  tracking_ = false;
    bool                  inLayout_ = false;

    bool showFiles_ = true;
    int  sortCol_   = COL_PCT;
    bool sortDesc_  = true;

    HFONT  font_  = nullptr;
    HTHEME theme_ = nullptr;
    int    dpi_   = 96;
    int    rowH_ = 20, headerH_ = 24, pad_ = 6, indent_ = 18, glyphW_ = 18, pctTextW_ = 44;
    int    colW_[COL_COUNT] = {};

    HDC     memDC_  = nullptr;
    HBITMAP bmp_    = nullptr;
    HGDIOBJ oldBmp_ = nullptr;
    int     bmpW_ = 0, bmpH_ = 0;

    HIMAGELIST                        sysImages_  = nullptr;  // owned by the shell
    int                               iconW_ = 16, iconH_ = 16;
    int                               folderIcon_ = -2;       // -2: not queried yet
    std::unordered_map<uint64_t, int> extIcons_;

    std::wstring overlay_;
    double       progress_ = -1;
};
