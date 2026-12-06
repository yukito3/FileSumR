#include "treelist.h"

#include "util.h"

#include <shellapi.h>
#include <vsstyle.h>

#include <algorithm>
#include <cstdio>

namespace {

const wchar_t kClassName[] = L"FileSumR.TreeList";

struct ColumnDef {
    const wchar_t* title;
    int            width;  // at 96 dpi
    bool           right;
};

const ColumnDef kColumns[TreeList::COL_COUNT] = {
    {L"名前", 380, false},
    {L"割合", 170, false},
    {L"ディスク上のサイズ", 125, true},
    {L"サイズ", 100, true},
    {L"ファイル数", 95, true},
    {L"フォルダー数", 95, true},
    {L"更新日時", 135, false},
};

constexpr UINT kTextFormat = DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS;

int xOf(LPARAM l) { return static_cast<int>(static_cast<short>(LOWORD(l))); }
int yOf(LPARAM l) { return static_cast<int>(static_cast<short>(HIWORD(l))); }

}  // namespace

bool TreeList::registerClass(HINSTANCE inst) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = wndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kClassName;
    return RegisterClassExW(&wc) != 0;
}

HWND TreeList::create(HWND parent, HINSTANCE inst) {
    return CreateWindowExW(0, kClassName, nullptr,
                           WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_HSCROLL | WS_CLIPCHILDREN |
                               WS_TABSTOP,
                           0, 0, 0, 0, parent, nullptr, inst, this);
}

LRESULT CALLBACK TreeList::wndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    TreeList* self;
    if (m == WM_NCCREATE) {
        self = static_cast<TreeList*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
        self->hwnd_ = h;
        SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<TreeList*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    }
    return self ? self->handle(m, w, l) : DefWindowProcW(h, m, w, l);
}

LRESULT TreeList::handle(UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_CREATE:
        onCreate();
        return 0;
    case WM_DESTROY:
        onDestroy();
        return 0;
    case WM_SIZE:
        layout();
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        onPaint();
        return 0;
    case WM_VSCROLL:
        onVScroll(LOWORD(w));
        return 0;
    case WM_HSCROLL:
        onHScroll(LOWORD(w));
        return 0;
    case WM_MOUSEWHEEL:
        onWheel(GET_WHEEL_DELTA_WPARAM(w));
        return 0;
    case WM_LBUTTONDOWN:
        onClick(xOf(l), yOf(l), false);
        return 0;
    case WM_LBUTTONDBLCLK:
        onClick(xOf(l), yOf(l), true);
        return 0;
    case WM_RBUTTONDOWN: {
        SetFocus(hwnd_);
        const int row = rowAt(yOf(l));
        if (row >= 0) setSel(row);
        return 0;
    }
    case WM_CONTEXTMENU:
        onContextMenu(l);
        return 0;
    case WM_MOUSEMOVE:
        onMouseMove(yOf(l));
        return 0;
    case WM_MOUSELEAVE:
        tracking_ = false;
        if (hot_ != -1) {
            hot_ = -1;
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return 0;
    case WM_KEYDOWN:
        if (onKey(w)) return 0;
        break;
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    case WM_GETDLGCODE:
        return DLGC_WANTARROWS | DLGC_WANTCHARS;
    case WM_NOTIFY:
        return onNotify(reinterpret_cast<NMHDR*>(l));
    case WM_THEMECHANGED:
        if (theme_) CloseThemeData(theme_);
        theme_ = OpenThemeData(hwnd_, L"Explorer::TreeView");
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    }
    return DefWindowProcW(hwnd_, m, w, l);
}

void TreeList::onCreate() {
    const HINSTANCE inst =
        reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(hwnd_, GWLP_HINSTANCE));
    header_ = CreateWindowExW(0, WC_HEADERW, nullptr,
                              WS_CHILD | WS_VISIBLE | HDS_BUTTONS | HDS_HORZ | HDS_FULLDRAG, 0, 0,
                              0, 0, hwnd_, nullptr, inst, nullptr);
    for (int i = 0; i < COL_COUNT; ++i) {
        colW_[i] = scaleDpi(kColumns[i].width, dpi_);
        HDITEMW item{};
        item.mask = HDI_TEXT | HDI_WIDTH | HDI_FORMAT;
        item.pszText = const_cast<wchar_t*>(kColumns[i].title);
        item.cxy = colW_[i];
        item.fmt = HDF_STRING | (kColumns[i].right ? HDF_RIGHT : HDF_LEFT);
        SendMessageW(header_, HDM_INSERTITEMW, static_cast<WPARAM>(i),
                     reinterpret_cast<LPARAM>(&item));
    }
    updateSortArrow();
    theme_ = OpenThemeData(hwnd_, L"Explorer::TreeView");
    iconW_ = GetSystemMetrics(SM_CXSMICON);
    iconH_ = GetSystemMetrics(SM_CYSMICON);
}

void TreeList::onDestroy() {
    if (memDC_) {
        if (bmp_) {
            SelectObject(memDC_, oldBmp_);
            DeleteObject(bmp_);
        }
        DeleteDC(memDC_);
    }
    memDC_ = nullptr;
    bmp_ = nullptr;
    if (theme_) CloseThemeData(theme_);
    theme_ = nullptr;
}

void TreeList::setFont(HFONT font, int dpi) {
    font_ = font;
    if (dpi != dpi_) {
        for (int i = 0; i < COL_COUNT; ++i) {
            colW_[i] = MulDiv(colW_[i], dpi, dpi_);
            HDITEMW item{};
            item.mask = HDI_WIDTH;
            item.cxy = colW_[i];
            SendMessageW(header_, HDM_SETITEMW, static_cast<WPARAM>(i),
                         reinterpret_cast<LPARAM>(&item));
        }
        dpi_ = dpi;
    }
    SendMessageW(header_, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);

    HDC         dc = GetDC(hwnd_);
    HGDIOBJ     old = SelectObject(dc, font);
    TEXTMETRICW tm{};
    GetTextMetricsW(dc, &tm);
    SIZE sz{};
    GetTextExtentPoint32W(dc, L"100.0%", 6, &sz);
    SelectObject(dc, old);
    ReleaseDC(hwnd_, dc);

    pctTextW_ = sz.cx;
    rowH_ = std::max<int>(tm.tmHeight + scaleDpi(6, dpi), iconH_ + 2);
    headerH_ = tm.tmHeight + scaleDpi(10, dpi);
    pad_ = scaleDpi(6, dpi);
    indent_ = scaleDpi(18, dpi);
    glyphW_ = scaleDpi(18, dpi);
    layout();
}

void TreeList::setTree(const Tree* tree) {
    tree_ = tree;
    rows_.clear();
    sel_ = -1;
    hot_ = -1;
    scrollY_ = 0;
    if (tree_) {
        rows_.push_back(makeRow(0, 0));
        expandRow(0);
        sel_ = 0;
    }
    layout();
    notifySel();
}

void TreeList::setShowFiles(bool show) {
    if (showFiles_ == show) return;
    showFiles_ = show;
    rebuild();
}

void TreeList::setOverlay(const std::wstring& text, double progress) {
    overlay_ = text;
    progress_ = progress;
    if (rows_.empty() && hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

uint32_t TreeList::selected() const {
    return sel_ >= 0 && sel_ < static_cast<int>(rows_.size()) ? rows_[sel_].node : NONE;
}

void TreeList::notifySel() {
    SendMessageW(GetParent(hwnd_), WM_TL_SELCHANGED, selected(), 0);
}

// ---------------------------------------------------------------------------------------
// Rows

TreeList::Row TreeList::makeRow(uint32_t node, uint16_t depth) const {
    const Node& n = tree_->nodes[node];
    const bool  kids = n.isDir() && (showFiles_ ? n.childCount > 0 : n.dirs > 0);
    return Row{node, depth, 0, static_cast<uint8_t>(kids ? 1 : 0)};
}

void TreeList::listChildren(uint32_t dir, std::vector<uint32_t>& out) const {
    out.clear();
    const Node* nodes = tree_->nodes;
    const Node& d = nodes[dir];
    out.reserve(d.childCount);
    for (uint32_t i = 0; i < d.childCount; ++i) {
        const uint32_t id = d.firstChild + i;
        if (showFiles_ || nodes[id].isDir()) out.push_back(id);
    }
    if (out.size() < 2) return;

    // Children are stored sorted by the active metric, largest first.
    const int metricCol = tree_->byLogical ? COL_SIZE : COL_ALLOC;
    if (sortCol_ == COL_PCT || sortCol_ == metricCol) {
        if (!sortDesc_) std::reverse(out.begin(), out.end());
        return;
    }

    const bool desc = sortDesc_;
    if (sortCol_ == COL_NAME) {
        const wchar_t* names = tree_->names;
        std::sort(out.begin(), out.end(), [=](uint32_t a, uint32_t b) {
            const Node& x = nodes[a];
            const Node& y = nodes[b];
            const int   r = CompareStringOrdinal(names + x.name, x.nameLen, names + y.name,
                                                 y.nameLen, TRUE);
            if (r == CSTR_EQUAL) return a < b;
            return desc ? r == CSTR_GREATER_THAN : r == CSTR_LESS_THAN;
        });
        return;
    }

    const int  col = sortCol_;
    const auto key = [=](uint32_t id) -> uint64_t {
        const Node& n = nodes[id];
        switch (col) {
        case COL_ALLOC:
            return n.alloc;
        case COL_SIZE:
            return n.size;
        case COL_FILES:
            return n.files;
        case COL_DIRS:
            return n.dirs;
        default:
            return n.mtime;
        }
    };
    std::stable_sort(out.begin(), out.end(), [=](uint32_t a, uint32_t b) {
        const uint64_t ka = key(a), kb = key(b);
        return desc ? ka > kb : ka < kb;
    });
}

void TreeList::expandRow(int row) {
    if (rows_[row].expanded || !rows_[row].hasKids) return;
    listChildren(rows_[row].node, tmp_);
    rows_[row].expanded = 1;
    const uint16_t depth = static_cast<uint16_t>(rows_[row].depth + 1);
    const size_t   n = tmp_.size();
    rows_.insert(rows_.begin() + row + 1, n, Row{});
    for (size_t k = 0; k < n; ++k) rows_[row + 1 + k] = makeRow(tmp_[k], depth);
    if (sel_ > row) sel_ += static_cast<int>(n);
    hot_ = -1;
}

void TreeList::collapseRow(int row) {
    if (!rows_[row].expanded) return;
    const int count = static_cast<int>(rows_.size());
    int       end = row + 1;
    while (end < count && rows_[end].depth > rows_[row].depth) ++end;
    rows_.erase(rows_.begin() + row + 1, rows_.begin() + end);
    rows_[row].expanded = 0;
    hot_ = -1;

    if (sel_ > row) {
        if (sel_ < end) {
            sel_ = row;
            notifySel();
        } else {
            sel_ -= end - (row + 1);
        }
    }
}

void TreeList::toggleRow(int row) {
    if (row < 0 || row >= static_cast<int>(rows_.size()) || !rows_[row].hasKids) return;
    if (rows_[row].expanded)
        collapseRow(row);
    else
        expandRow(row);
    layout();
}

void TreeList::buildRows(uint32_t node, uint16_t depth, const std::vector<uint32_t>& expanded) {
    rows_.push_back(makeRow(node, depth));
    const size_t at = rows_.size() - 1;
    if (!rows_[at].hasKids || !std::binary_search(expanded.begin(), expanded.end(), node))
        return;
    rows_[at].expanded = 1;
    std::vector<uint32_t> kids;
    listChildren(node, kids);
    for (uint32_t k : kids) buildRows(k, static_cast<uint16_t>(depth + 1), expanded);
}

// Rebuilds the visible rows after a change of sort order or filter, keeping the expanded
// folders and the selection.
void TreeList::rebuild() {
    std::vector<uint32_t> expanded;
    for (const Row& r : rows_) {
        if (r.expanded) expanded.push_back(r.node);
    }
    std::sort(expanded.begin(), expanded.end());
    const uint32_t keep = selected();

    rows_.clear();
    sel_ = -1;
    hot_ = -1;
    if (tree_) {
        buildRows(0, 0, expanded);
        // The selected item may have been filtered out: fall back to its closest
        // ancestor that is still shown.
        for (uint32_t want = keep; want != NONE && sel_ < 0; want = tree_->nodes[want].parent) {
            for (size_t i = 0; i < rows_.size(); ++i) {
                if (rows_[i].node == want) {
                    sel_ = static_cast<int>(i);
                    break;
                }
            }
        }
        if (sel_ < 0 && !rows_.empty()) sel_ = 0;
    }
    layout();
    ensureVisible(sel_);
    notifySel();
}

void TreeList::selectNode(uint32_t node) {
    if (!tree_ || rows_.empty() || node == NONE) return;
    const Node* nodes = tree_->nodes;
    if (!showFiles_ && !nodes[node].isDir()) node = nodes[node].parent;

    std::vector<uint32_t> chain;  // node ... root
    for (uint32_t i = node; i != NONE; i = nodes[i].parent) chain.push_back(i);

    int row = 0;
    for (size_t k = chain.size() - 1; k-- > 0;) {
        if (!rows_[row].expanded) expandRow(row);
        const uint32_t want = chain[k];
        const uint16_t depth = static_cast<uint16_t>(rows_[row].depth + 1);
        const int      count = static_cast<int>(rows_.size());
        int            found = -1;
        for (int j = row + 1; j < count && rows_[j].depth >= depth; ++j) {
            if (rows_[j].depth == depth && rows_[j].node == want) {
                found = j;
                break;
            }
        }
        if (found < 0) break;
        row = found;
    }
    layout();
    const bool changed = row != sel_;
    sel_ = row;
    ensureVisible(row);
    InvalidateRect(hwnd_, nullptr, FALSE);
    if (changed) notifySel();
}

void TreeList::setSort(int column) {
    if (column == sortCol_) {
        sortDesc_ = !sortDesc_;
    } else {
        sortCol_ = column;
        sortDesc_ = column != COL_NAME;
    }
    updateSortArrow();
    rebuild();
}

void TreeList::updateSortArrow() {
    for (int i = 0; i < COL_COUNT; ++i) {
        HDITEMW item{};
        item.mask = HDI_FORMAT;
        item.fmt = HDF_STRING | (kColumns[i].right ? HDF_RIGHT : HDF_LEFT);
        if (i == sortCol_) item.fmt |= sortDesc_ ? HDF_SORTDOWN : HDF_SORTUP;
        SendMessageW(header_, HDM_SETITEMW, static_cast<WPARAM>(i),
                     reinterpret_cast<LPARAM>(&item));
    }
}

// ---------------------------------------------------------------------------------------
// Layout and scrolling

int TreeList::totalWidth() const {
    int w = 0;
    for (int c : colW_) w += c;
    return w;
}

int TreeList::visibleRows(int clientHeight) const {
    return std::max(1, (clientHeight - headerH_) / rowH_);
}

int TreeList::rowAt(int y) const {
    if (y < headerH_) return -1;
    const int row = scrollY_ + (y - headerH_) / rowH_;
    return row < static_cast<int>(rows_.size()) ? row : -1;
}

void TreeList::layout() {
    if (!hwnd_ || inLayout_) return;
    inLayout_ = true;

    const int count = static_cast<int>(rows_.size());
    const int total = totalWidth();
    int       cw = 0;
    // Showing or hiding a scroll bar changes the client area, so settle in a few passes.
    for (int pass = 0; pass < 3; ++pass) {
        RECT rc;
        GetClientRect(hwnd_, &rc);
        cw = rc.right;
        const int ch = rc.bottom;
        const int page = visibleRows(ch);
        scrollY_ = std::clamp(scrollY_, 0, std::max(0, count - page));
        scrollX_ = std::clamp(scrollX_, 0, std::max(0, total - cw));

        SCROLLINFO si{};
        si.cbSize = sizeof(si);
        si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
        si.nMax = count > 0 ? count - 1 : 0;
        si.nPage = static_cast<UINT>(page);
        si.nPos = scrollY_;
        SetScrollInfo(hwnd_, SB_VERT, &si, TRUE);

        si.nMax = total > 0 ? total - 1 : 0;
        si.nPage = static_cast<UINT>(std::max(cw, 0));
        si.nPos = scrollX_;
        SetScrollInfo(hwnd_, SB_HORZ, &si, TRUE);

        RECT after;
        GetClientRect(hwnd_, &after);
        if (after.right == cw && after.bottom == ch) break;
    }

    if (header_) {
        SetWindowPos(header_, nullptr, -scrollX_, 0, std::max(cw + scrollX_, total), headerH_,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    }
    inLayout_ = false;
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void TreeList::scrollTo(int row) {
    RECT rc;
    GetClientRect(hwnd_, &rc);
    const int page = visibleRows(rc.bottom);
    row = std::clamp(row, 0, std::max(0, static_cast<int>(rows_.size()) - page));
    if (row == scrollY_) return;
    scrollY_ = row;
    hot_ = -1;
    SetScrollPos(hwnd_, SB_VERT, row, TRUE);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void TreeList::ensureVisible(int row) {
    if (row < 0) return;
    RECT rc;
    GetClientRect(hwnd_, &rc);
    const int page = visibleRows(rc.bottom);
    if (row < scrollY_)
        scrollTo(row);
    else if (row >= scrollY_ + page)
        scrollTo(row - page + 1);
}

void TreeList::setSel(int row) {
    if (row < 0 || row >= static_cast<int>(rows_.size())) return;
    const bool changed = row != sel_;
    sel_ = row;
    ensureVisible(row);
    InvalidateRect(hwnd_, nullptr, FALSE);
    if (changed) notifySel();
}

void TreeList::selectParent(int row) {
    for (int i = row - 1; i >= 0; --i) {
        if (rows_[i].depth < rows_[row].depth) {
            setSel(i);
            return;
        }
    }
}

void TreeList::onVScroll(int code) {
    SCROLLINFO si{};
    si.cbSize = sizeof(si);
    si.fMask = SIF_ALL;
    GetScrollInfo(hwnd_, SB_VERT, &si);
    int pos = scrollY_;
    switch (code) {
    case SB_LINEUP:
        pos -= 1;
        break;
    case SB_LINEDOWN:
        pos += 1;
        break;
    case SB_PAGEUP:
        pos -= static_cast<int>(si.nPage);
        break;
    case SB_PAGEDOWN:
        pos += static_cast<int>(si.nPage);
        break;
    case SB_THUMBTRACK:
        pos = si.nTrackPos;
        break;
    case SB_TOP:
        pos = 0;
        break;
    case SB_BOTTOM:
        pos = si.nMax;
        break;
    default:
        return;
    }
    scrollTo(pos);
}

void TreeList::onHScroll(int code) {
    SCROLLINFO si{};
    si.cbSize = sizeof(si);
    si.fMask = SIF_ALL;
    GetScrollInfo(hwnd_, SB_HORZ, &si);
    int pos = scrollX_;
    switch (code) {
    case SB_LINELEFT:
        pos -= scaleDpi(24, dpi_);
        break;
    case SB_LINERIGHT:
        pos += scaleDpi(24, dpi_);
        break;
    case SB_PAGELEFT:
        pos -= static_cast<int>(si.nPage);
        break;
    case SB_PAGERIGHT:
        pos += static_cast<int>(si.nPage);
        break;
    case SB_THUMBTRACK:
        pos = si.nTrackPos;
        break;
    case SB_LEFT:
        pos = 0;
        break;
    case SB_RIGHT:
        pos = si.nMax;
        break;
    default:
        return;
    }
    scrollX_ = pos;
    layout();
}

void TreeList::onWheel(int delta) {
    UINT lines = 3;
    SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &lines, 0);
    if (lines == WHEEL_PAGESCROLL) {
        RECT rc;
        GetClientRect(hwnd_, &rc);
        lines = static_cast<UINT>(visibleRows(rc.bottom));
    }
    if (lines == 0) return;

    wheelAcc_ += delta * static_cast<int>(lines);
    const int move = wheelAcc_ / WHEEL_DELTA;
    if (move) {
        wheelAcc_ -= move * WHEEL_DELTA;
        scrollTo(scrollY_ - move);
    }
}

// ---------------------------------------------------------------------------------------
// Input

void TreeList::onClick(int x, int y, bool dbl) {
    SetFocus(hwnd_);
    const int row = rowAt(y);
    if (row < 0) return;

    const Row& r = rows_[row];
    const int  glyphX = -scrollX_ + pad_ / 2 + r.depth * indent_;
    const bool onGlyph = r.hasKids && x >= glyphX && x < glyphX + glyphW_ &&
                         x < colW_[COL_NAME] - scrollX_;
    if (onGlyph) {
        toggleRow(row);
        return;
    }
    setSel(row);
    if (dbl) toggleRow(row);
}

void TreeList::onMouseMove(int y) {
    const int row = rowAt(y);
    if (row != hot_) {
        hot_ = row;
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
    if (!tracking_) {
        TRACKMOUSEEVENT t{};
        t.cbSize = sizeof(t);
        t.dwFlags = TME_LEAVE;
        t.hwndTrack = hwnd_;
        tracking_ = TrackMouseEvent(&t) != 0;
    }
}

void TreeList::onContextMenu(LPARAM l) {
    POINT pt{xOf(l), yOf(l)};
    if (pt.x == -1 && pt.y == -1) {
        // Keyboard: anchor the menu to the selected row.
        if (sel_ < 0) return;
        pt.x = pad_ * 4;
        pt.y = headerH_ + (sel_ - scrollY_) * rowH_ + rowH_ / 2;
        ClientToScreen(hwnd_, &pt);
    } else {
        POINT client = pt;
        ScreenToClient(hwnd_, &client);
        const int row = rowAt(client.y);
        if (row < 0) return;
        setSel(row);
    }
    const uint32_t node = selected();
    if (node != NONE)
        SendMessageW(GetParent(hwnd_), WM_TL_CONTEXT, node, MAKELPARAM(pt.x, pt.y));
}

bool TreeList::onKey(WPARAM vk) {
    const int count = static_cast<int>(rows_.size());
    if (!count) return false;
    const int cur = sel_ < 0 ? 0 : sel_;
    RECT      rc;
    GetClientRect(hwnd_, &rc);
    const int page = visibleRows(rc.bottom);

    switch (vk) {
    case VK_UP:
        setSel(std::max(0, cur - 1));
        return true;
    case VK_DOWN:
        setSel(std::min(count - 1, cur + 1));
        return true;
    case VK_PRIOR:
        setSel(std::max(0, cur - page));
        return true;
    case VK_NEXT:
        setSel(std::min(count - 1, cur + page));
        return true;
    case VK_HOME:
        setSel(0);
        return true;
    case VK_END:
        setSel(count - 1);
        return true;
    case VK_RIGHT:
        if (rows_[cur].hasKids) {
            if (!rows_[cur].expanded)
                toggleRow(cur);
            else
                setSel(cur + 1);
        }
        return true;
    case VK_LEFT:
        if (rows_[cur].expanded)
            toggleRow(cur);
        else
            selectParent(cur);
        return true;
    case VK_BACK:
        selectParent(cur);
        return true;
    case VK_RETURN:
    case VK_SPACE:
        toggleRow(cur);
        return true;
    case 'C':
        if (GetKeyState(VK_CONTROL) < 0 && selected() != NONE) {
            SendMessageW(GetParent(hwnd_), WM_TL_COPY, selected(), 0);
            return true;
        }
        return false;
    }
    return false;
}

LRESULT TreeList::onNotify(NMHDR* hdr) {
    if (hdr->hwndFrom != header_) return 0;
    switch (hdr->code) {
    case HDN_ITEMCHANGEDW:
    case HDN_ITEMCHANGEDA: {
        const auto* nh = reinterpret_cast<const NMHEADERW*>(hdr);
        if (nh->pitem && (nh->pitem->mask & HDI_WIDTH) && nh->iItem >= 0 &&
            nh->iItem < COL_COUNT) {
            colW_[nh->iItem] = nh->pitem->cxy;
            layout();
        }
        break;
    }
    case HDN_ITEMCLICKW:
    case HDN_ITEMCLICKA: {
        const auto* nh = reinterpret_cast<const NMHEADERW*>(hdr);
        if (nh->iItem >= 0 && nh->iItem < COL_COUNT) setSort(nh->iItem);
        break;
    }
    }
    return 0;
}

// ---------------------------------------------------------------------------------------
// Painting

void TreeList::onPaint() {
    PAINTSTRUCT ps;
    HDC         wdc = BeginPaint(hwnd_, &ps);
    RECT        rc;
    GetClientRect(hwnd_, &rc);
    const int cw = rc.right, ch = rc.bottom;

    if (cw > 0 && ch > headerH_) {
        if (!memDC_) memDC_ = CreateCompatibleDC(wdc);
        if (!bmp_ || bmpW_ < cw || bmpH_ < ch) {
            if (bmp_) {
                SelectObject(memDC_, oldBmp_);
                DeleteObject(bmp_);
            }
            bmpW_ = std::max(bmpW_, cw);
            bmpH_ = std::max(bmpH_, ch);
            bmp_ = CreateCompatibleBitmap(wdc, bmpW_, bmpH_);
            oldBmp_ = SelectObject(memDC_, bmp_);
        }

        HDC        dc = memDC_;
        const RECT body{0, headerH_, cw, ch};
        fillRect(dc, body, GetSysColor(COLOR_WINDOW));
        HGDIOBJ oldFont = SelectObject(dc, font_ ? font_ : GetStockObject(DEFAULT_GUI_FONT));
        SetBkMode(dc, TRANSPARENT);

        if (rows_.empty()) {
            drawOverlay(dc, body);
        } else {
            const int count = static_cast<int>(rows_.size());
            int       y = headerH_;
            for (int i = scrollY_; i < count && y < ch; ++i, y += rowH_) drawRow(dc, i, y, cw);
        }

        SelectObject(dc, oldFont);
        BitBlt(wdc, 0, headerH_, cw, ch - headerH_, dc, 0, headerH_, SRCCOPY);
    }
    EndPaint(hwnd_, &ps);
}

void TreeList::drawRow(HDC dc, int index, int y, int clientWidth) {
    const Row&  r = rows_[index];
    const Node& n = tree_->nodes[r.node];
    const RECT  rowRc{0, y, clientWidth, y + rowH_};

    if (index == sel_)
        fillRect(dc, rowRc, GetFocus() == hwnd_ ? RGB(204, 232, 255) : RGB(226, 226, 226));
    else if (index == hot_)
        fillRect(dc, rowRc, RGB(229, 243, 255));

    COLORREF textColor = GetSysColor(COLOR_WINDOWTEXT);
    if (n.flags & NF_DENIED)
        textColor = RGB(196, 43, 28);
    else if (n.flags & NF_LINK)
        textColor = RGB(110, 110, 110);
    SetTextColor(dc, textColor);

    wchar_t buf[64];
    int     x = -scrollX_;
    for (int col = 0; col < COL_COUNT; ++col) {
        const RECT cell{x, y, x + colW_[col], y + rowH_};
        x += colW_[col];
        if (colW_[col] <= 0 || cell.right <= 0 || cell.left >= clientWidth) continue;

        switch (col) {
        case COL_NAME:
            drawNameCell(dc, cell, r, n);
            break;
        case COL_PCT:
            drawPercentCell(dc, cell, n);
            break;
        case COL_ALLOC:
            drawCellText(dc, cell, buf, formatSize(buf, 64, n.alloc), true);
            break;
        case COL_SIZE:
            drawCellText(dc, cell, buf, formatSize(buf, 64, n.size), true);
            break;
        case COL_FILES:
            if (n.isDir()) drawCellText(dc, cell, buf, formatCount(buf, 64, n.files), true);
            break;
        case COL_DIRS:
            if (n.isDir()) drawCellText(dc, cell, buf, formatCount(buf, 64, n.dirs), true);
            break;
        case COL_MTIME:
            drawCellText(dc, cell, buf, formatTime(buf, 64, n.mtime), false);
            break;
        }
    }
}

void TreeList::drawCellText(HDC dc, const RECT& cell, const wchar_t* text, int len, bool right) {
    RECT rc{cell.left + pad_, cell.top, cell.right - pad_, cell.bottom};
    if (len <= 0 || rc.right <= rc.left) return;
    DrawTextW(dc, text, len, &rc, kTextFormat | (right ? DT_RIGHT : DT_LEFT));
}

void TreeList::drawNameCell(HDC dc, const RECT& cell, const Row& r, const Node& n) {
    const int saved = SaveDC(dc);
    IntersectClipRect(dc, cell.left, cell.top, cell.right, cell.bottom);

    int x = cell.left + pad_ / 2 + r.depth * indent_;
    if (r.hasKids) drawGlyph(dc, x, cell.top, r.expanded != 0);
    x += glyphW_;

    const std::wstring_view name = tree_->name(r.node);
    const int               icon = iconFor(n, name);
    if (icon >= 0 && sysImages_) {
        ImageList_Draw(sysImages_, icon, dc, x, cell.top + (rowH_ - iconH_) / 2,
                       ILD_TRANSPARENT);
    }
    x += iconW_ + pad_ / 2 + 1;

    RECT rc{x, cell.top, cell.right - pad_ / 2, cell.bottom};
    if (rc.right > rc.left) {
        if (n.flags & (NF_DENIED | NF_LINK)) {
            std::wstring text(name);
            text += (n.flags & NF_DENIED) ? L"  (アクセスできません)" : L"  (リンク: 集計対象外)";
            DrawTextW(dc, text.c_str(), static_cast<int>(text.size()), &rc, kTextFormat);
        } else {
            DrawTextW(dc, name.data(), static_cast<int>(name.size()), &rc, kTextFormat);
        }
    }
    RestoreDC(dc, saved);
}

void TreeList::drawPercentCell(HDC dc, const RECT& cell, const Node& n) {
    double pct = 100.0;
    if (n.parent != NONE) {
        const uint64_t whole = tree_->metric(tree_->nodes[n.parent]);
        pct = whole ? 100.0 * static_cast<double>(tree_->metric(n)) / static_cast<double>(whole)
                    : 0.0;
        pct = std::clamp(pct, 0.0, 100.0);
    }

    const int textLeft = std::max<int>(cell.left, cell.right - pad_ - pctTextW_);
    RECT      bar{cell.left + pad_, cell.top + rowH_ / 4, textLeft - pad_, cell.bottom - rowH_ / 4};
    if (bar.right - bar.left >= 8) {
        fillRect(dc, bar, RGB(228, 231, 236));
        RECT fill = bar;
        fill.right = bar.left + static_cast<LONG>((bar.right - bar.left) * pct / 100.0 + 0.5);
        if (pct > 0 && fill.right == fill.left) ++fill.right;
        // Blue for small shares through to red for the folders that dominate.
        if (fill.right > fill.left) fillRect(dc, fill, hslColor(210.0 - 2.1 * pct, 0.70, 0.55));
    }

    wchar_t   buf[16];
    const int len = swprintf_s(buf, 16, L"%.1f%%", pct);
    RECT      text{textLeft, cell.top, cell.right - pad_, cell.bottom};
    if (len > 0 && text.right > text.left)
        DrawTextW(dc, buf, len, &text, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_RIGHT);
}

void TreeList::drawGlyph(HDC dc, int x, int y, bool open) {
    if (theme_) {
        const int state = open ? GLPS_OPENED : GLPS_CLOSED;
        SIZE      sz{};
        if (SUCCEEDED(GetThemePartSize(theme_, dc, TVP_GLYPH, state, nullptr, TS_DRAW, &sz)) &&
            sz.cx > 0 && sz.cy > 0) {
            RECT g;
            g.left = x + (glyphW_ - sz.cx) / 2;
            g.top = y + (rowH_ - sz.cy) / 2;
            g.right = g.left + sz.cx;
            g.bottom = g.top + sz.cy;
            if (SUCCEEDED(DrawThemeBackground(theme_, dc, TVP_GLYPH, state, &g, nullptr))) return;
        }
    }

    const int cx = x + glyphW_ / 2, cy = y + rowH_ / 2;
    const int s = std::max(3, glyphW_ / 5);
    POINT     pts[3];
    if (open) {
        pts[0] = {cx - s, cy - s / 2};
        pts[1] = {cx + s, cy - s / 2};
        pts[2] = {cx, cy + s - s / 2};
    } else {
        pts[0] = {cx - s / 2, cy - s};
        pts[1] = {cx - s / 2, cy + s};
        pts[2] = {cx + s - s / 2, cy};
    }
    HGDIOBJ oldBrush = SelectObject(dc, GetStockObject(DC_BRUSH));
    HGDIOBJ oldPen = SelectObject(dc, GetStockObject(NULL_PEN));
    SetDCBrushColor(dc, RGB(96, 96, 96));
    Polygon(dc, pts, 3);
    SelectObject(dc, oldPen);
    SelectObject(dc, oldBrush);
}

void TreeList::drawOverlay(HDC dc, const RECT& body) {
    if (overlay_.empty()) return;
    SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));

    const UINT fmt = DT_CENTER | DT_WORDBREAK | DT_NOPREFIX;
    RECT       measure = body;
    DrawTextW(dc, overlay_.c_str(), -1, &measure, fmt | DT_CALCRECT);
    const int textH = measure.bottom - measure.top;
    const int barH = scaleDpi(8, dpi_);
    const int extra = progress_ >= 0 ? barH + pad_ * 3 : 0;
    const int top = body.top + std::max<int>(0, (body.bottom - body.top - textH - extra) / 2);

    RECT text{body.left, top, body.right, top + textH};
    DrawTextW(dc, overlay_.c_str(), -1, &text, fmt);

    if (progress_ >= 0) {
        const int width = std::min<int>(scaleDpi(380, dpi_), (body.right - body.left) * 2 / 3);
        RECT      bar;
        bar.left = (body.left + body.right - width) / 2;
        bar.top = text.bottom + pad_ * 3;
        bar.right = bar.left + width;
        bar.bottom = bar.top + barH;
        fillRect(dc, bar, RGB(225, 228, 233));
        RECT fill = bar;
        fill.right = bar.left + static_cast<LONG>(width * std::min(1.0, progress_));
        if (fill.right > fill.left) fillRect(dc, fill, RGB(0, 120, 212));
    }
}

int TreeList::iconFor(const Node& n, std::wstring_view name) {
    if (n.isDir()) {
        if (folderIcon_ == -2) folderIcon_ = queryIcon(L"folder", FILE_ATTRIBUTE_DIRECTORY);
        return folderIcon_;
    }

    // One shell query per distinct extension; the cache is keyed by a hash of it.
    const size_t dot = name.rfind(L'.');
    size_t       extLen = (dot == std::wstring_view::npos || dot == 0) ? 0 : name.size() - dot;
    if (extLen > 16) extLen = 0;

    wchar_t  fake[20] = L"x";
    uint64_t hash = 1469598103934665603ull;
    for (size_t i = 0; i < extLen; ++i) {
        wchar_t c = name[dot + i];
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c + 32);
        fake[1 + i] = c;
        hash = (hash ^ c) * 1099511628211ull;
    }
    fake[1 + extLen] = 0;

    const auto it = extIcons_.find(hash);
    if (it != extIcons_.end()) return it->second;
    const int icon = queryIcon(fake, FILE_ATTRIBUTE_NORMAL);
    extIcons_.emplace(hash, icon);
    return icon;
}

int TreeList::queryIcon(const wchar_t* name, DWORD attrs) {
    SHFILEINFOW     info{};
    const DWORD_PTR list =
        SHGetFileInfoW(name, attrs, &info, sizeof(info),
                       SHGFI_SYSICONINDEX | SHGFI_SMALLICON | SHGFI_USEFILEATTRIBUTES);
    if (!list) return -1;
    if (!sysImages_) {
        sysImages_ = reinterpret_cast<HIMAGELIST>(list);
        int w = 0, h = 0;
        if (ImageList_GetIconSize(sysImages_, &w, &h) && w > 0 && h > 0) {
            iconW_ = w;
            iconH_ = h;
        }
    }
    return info.iIcon;
}
