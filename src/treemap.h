#pragma once

#include "model.h"

#include <unordered_map>
#include <vector>

// Notifications sent to the parent window. wParam is a node id (or NONE).
constexpr UINT WM_TM_SELECT  = WM_APP + 20;
constexpr UINT WM_TM_HOVER   = WM_APP + 21;
constexpr UINT WM_TM_CONTEXT = WM_APP + 22;  // lParam: screen position

// Squarified treemap of the whole scan: every rectangle's area is proportional to the
// space it uses. Layout stops at sub-pixel sizes, so its cost depends on the window
// size, not on the number of files.
class TreeMap {
public:
    static bool registerClass(HINSTANCE inst);
    HWND        create(HWND parent, HINSTANCE inst);
    HWND        hwnd() const { return hwnd_; }

    void setFont(HFONT font, int dpi);
    void setTree(const Tree* tree);
    void setSelection(uint32_t node);

private:
    enum Kind : uint8_t { LEAF, FRAME, FRAME_TITLED };

    struct Item {
        uint32_t node;
        RECT     rc;
        uint16_t depth;
        Kind     kind;
    };

    static LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM w, LPARAM l);
    LRESULT                 handle(UINT m, WPARAM w, LPARAM l);

    void onPaint();
    void onMouseMove(int x, int y);
    void setHover(int item);

    void     rebuild(int w, int h);
    void     place(uint32_t id, const RECT& rc, int depth);
    void     squarify(const Node& dir, const RECT& rc, int depth);
    void     render(int w, int h);
    COLORREF leafColor(uint32_t id, const Node& n);
    int      itemAt(int x, int y) const;
    int      findItem(uint32_t node) const;
    void     invalidateItem(int item);

    HWND        hwnd_ = nullptr;
    const Tree* tree_ = nullptr;
    uint32_t    sel_  = NONE;

    std::vector<Item>                      items_;  // parents before their children
    std::unordered_map<uint64_t, COLORREF> colors_;
    int                                    selItem_ = -1;
    int                                    hover_   = -1;
    bool                                   dirty_    = true;
    bool                                   tracking_ = false;

    HFONT font_ = nullptr;
    int   dpi_  = 96;
    int   titleH_ = 18, titleMinW_ = 48, minSplit_ = 8, labelMinW_ = 56;

    HDC     memDC_  = nullptr;
    HBITMAP bmp_    = nullptr;
    HGDIOBJ oldBmp_ = nullptr;
    int     bmpW_ = 0, bmpH_ = 0;
};
