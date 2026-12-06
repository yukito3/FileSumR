#include "treemap.h"

#include "util.h"

#include <algorithm>

namespace {

const wchar_t kClassName[] = L"FileSumR.TreeMap";

int xOf(LPARAM l) { return static_cast<int>(static_cast<short>(LOWORD(l))); }
int yOf(LPARAM l) { return static_cast<int>(static_cast<short>(HIWORD(l))); }

int iround(double v) { return static_cast<int>(v + 0.5); }

COLORREF frameColor(int depth) {
    const int v = 46 + std::min(depth, 7) * 9;
    return RGB(v, v + 2, v + 8);
}

void frameRect(HDC dc, const RECT& rc, int thickness, COLORREF color) {
    const int t = std::min<int>(thickness, std::min(rc.right - rc.left, rc.bottom - rc.top));
    if (t <= 0) return;
    fillRect(dc, RECT{rc.left, rc.top, rc.right, rc.top + t}, color);
    fillRect(dc, RECT{rc.left, rc.bottom - t, rc.right, rc.bottom}, color);
    fillRect(dc, RECT{rc.left, rc.top, rc.left + t, rc.bottom}, color);
    fillRect(dc, RECT{rc.right - t, rc.top, rc.right, rc.bottom}, color);
}

}  // namespace

bool TreeMap::registerClass(HINSTANCE inst) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kClassName;
    return RegisterClassExW(&wc) != 0;
}

HWND TreeMap::create(HWND parent, HINSTANCE inst) {
    return CreateWindowExW(0, kClassName, nullptr, WS_CHILD | WS_VISIBLE, 0, 0, 0, 0, parent,
                           nullptr, inst, this);
}

LRESULT CALLBACK TreeMap::wndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    TreeMap* self;
    if (m == WM_NCCREATE) {
        self = static_cast<TreeMap*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
        self->hwnd_ = h;
        SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<TreeMap*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    }
    return self ? self->handle(m, w, l) : DefWindowProcW(h, m, w, l);
}

LRESULT TreeMap::handle(UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_DESTROY:
        if (memDC_) {
            if (bmp_) {
                SelectObject(memDC_, oldBmp_);
                DeleteObject(bmp_);
            }
            DeleteDC(memDC_);
        }
        memDC_ = nullptr;
        bmp_ = nullptr;
        return 0;
    case WM_SIZE:
        dirty_ = true;
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        onPaint();
        return 0;
    case WM_MOUSEMOVE:
        onMouseMove(xOf(l), yOf(l));
        return 0;
    case WM_MOUSELEAVE:
        tracking_ = false;
        setHover(-1);
        return 0;
    case WM_LBUTTONDOWN: {
        const int item = itemAt(xOf(l), yOf(l));
        if (item >= 0) SendMessageW(GetParent(hwnd_), WM_TM_SELECT, items_[item].node, 0);
        return 0;
    }
    case WM_CONTEXTMENU: {
        POINT pt{xOf(l), yOf(l)};
        if (pt.x == -1 && pt.y == -1) return 0;
        POINT client = pt;
        ScreenToClient(hwnd_, &client);
        const int item = itemAt(client.x, client.y);
        if (item < 0) return 0;
        const uint32_t node = items_[item].node;
        SendMessageW(GetParent(hwnd_), WM_TM_SELECT, node, 0);
        SendMessageW(GetParent(hwnd_), WM_TM_CONTEXT, node, MAKELPARAM(pt.x, pt.y));
        return 0;
    }
    }
    return DefWindowProcW(hwnd_, m, w, l);
}

void TreeMap::setFont(HFONT font, int dpi) {
    font_ = font;
    dpi_ = dpi;

    HDC         dc = GetDC(hwnd_);
    HGDIOBJ     old = SelectObject(dc, font);
    TEXTMETRICW tm{};
    GetTextMetricsW(dc, &tm);
    SelectObject(dc, old);
    ReleaseDC(hwnd_, dc);

    titleH_ = tm.tmHeight + scaleDpi(3, dpi);
    titleMinW_ = scaleDpi(48, dpi);
    labelMinW_ = scaleDpi(56, dpi);
    minSplit_ = scaleDpi(8, dpi);
    dirty_ = true;
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void TreeMap::setTree(const Tree* tree) {
    tree_ = tree;
    sel_ = tree ? 0 : NONE;
    items_.clear();
    selItem_ = -1;
    hover_ = -1;
    dirty_ = true;
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void TreeMap::setSelection(uint32_t node) {
    if (node == sel_) return;
    sel_ = node;
    if (!dirty_) {
        invalidateItem(selItem_);
        selItem_ = findItem(sel_);
        invalidateItem(selItem_);
    }
}

// ---------------------------------------------------------------------------------------
// Layout

void TreeMap::rebuild(int w, int h) {
    items_.clear();
    if (!tree_ || w < 2 || h < 2) return;
    if (tree_->metric(tree_->nodes[0]) == 0) return;
    place(0, RECT{0, 0, w, h}, 0);
}

void TreeMap::place(uint32_t id, const RECT& rc, int depth) {
    const Node& n = tree_->nodes[id];
    const int   w = rc.right - rc.left, h = rc.bottom - rc.top;
    const bool  split = n.isDir() && n.childCount > 0 && tree_->metric(n) > 0 &&
                        w >= minSplit_ && h >= minSplit_;
    if (!split) {
        items_.push_back(Item{id, rc, static_cast<uint16_t>(depth), LEAF});
        return;
    }

    const bool titled = w >= titleMinW_ && h >= titleH_ + minSplit_;
    items_.push_back(Item{id, rc, static_cast<uint16_t>(depth), titled ? FRAME_TITLED : FRAME});
    const RECT inner{rc.left + 1, rc.top + (titled ? titleH_ : 1), rc.right - 1, rc.bottom - 1};
    squarify(n, inner, depth + 1);
}

// Squarified treemap (Bruls, Huizing, van Wijk). Relies on the children being stored
// largest first.
void TreeMap::squarify(const Node& dir, const RECT& rc, int depth) {
    double x = rc.left, y = rc.top;
    double w = rc.right - rc.left, h = rc.bottom - rc.top;
    if (w < 1.0 || h < 1.0) return;

    const Node*    c = tree_->nodes + dir.firstChild;
    const uint32_t n = dir.childCount;
    const double   total = static_cast<double>(tree_->metric(dir));
    if (total <= 0) return;
    const double scale = w * h / total;  // pixels per byte

    uint32_t i = 0;
    while (i < n && w >= 1.0 && h >= 1.0) {
        const double side = std::min(w, h);
        const double largest = static_cast<double>(tree_->metric(c[i])) * scale;
        if (largest <= 0) break;

        // Grow the row while its worst aspect ratio keeps improving.
        double   sum = 0, worst = 0;
        uint32_t j = i;
        while (j < n) {
            const double a = static_cast<double>(tree_->metric(c[j])) * scale;
            if (a <= 0) break;
            const double s2 = (sum + a) * (sum + a);
            const double ratio = std::max(side * side * largest / s2, s2 / (side * side * a));
            if (j > i && ratio > worst) break;
            sum += a;
            worst = ratio;
            ++j;
        }

        const double thick = sum / side;
        if (thick < 0.5) break;  // everything left is smaller than a pixel

        if (w >= h) {
            const int x0 = iround(x), x1 = iround(x + thick);
            double    pos = y;
            for (uint32_t k = i; k < j; ++k) {
                const double len = static_cast<double>(tree_->metric(c[k])) * scale / thick;
                const int    y0 = iround(pos), y1 = iround(pos + len);
                pos += len;
                if (x1 > x0 && y1 > y0) place(dir.firstChild + k, RECT{x0, y0, x1, y1}, depth);
            }
            x += thick;
            w -= thick;
        } else {
            const int y0 = iround(y), y1 = iround(y + thick);
            double    pos = x;
            for (uint32_t k = i; k < j; ++k) {
                const double len = static_cast<double>(tree_->metric(c[k])) * scale / thick;
                const int    x0 = iround(pos), x1 = iround(pos + len);
                pos += len;
                if (x1 > x0 && y1 > y0) place(dir.firstChild + k, RECT{x0, y0, x1, y1}, depth);
            }
            y += thick;
            h -= thick;
        }
        i = j;
    }
}

int TreeMap::itemAt(int x, int y) const {
    const POINT pt{x, y};
    // Children follow their parents, so the last hit is the deepest.
    for (size_t i = items_.size(); i-- > 0;) {
        if (PtInRect(&items_[i].rc, pt)) return static_cast<int>(i);
    }
    return -1;
}

// The item showing `node`, or its nearest ancestor that got a rectangle.
int TreeMap::findItem(uint32_t node) const {
    if (!tree_) return -1;
    for (uint32_t id = node; id != NONE; id = tree_->nodes[id].parent) {
        for (size_t i = 0; i < items_.size(); ++i) {
            if (items_[i].node == id) return static_cast<int>(i);
        }
    }
    return -1;
}

void TreeMap::invalidateItem(int item) {
    if (item < 0 || item >= static_cast<int>(items_.size())) return;
    RECT rc = items_[item].rc;
    InflateRect(&rc, 1, 1);
    InvalidateRect(hwnd_, &rc, FALSE);
}

void TreeMap::setHover(int item) {
    if (item == hover_) return;
    invalidateItem(hover_);
    hover_ = item;
    invalidateItem(hover_);
    SendMessageW(GetParent(hwnd_), WM_TM_HOVER, item >= 0 ? items_[item].node : NONE, 0);
}

void TreeMap::onMouseMove(int x, int y) {
    setHover(itemAt(x, y));
    if (!tracking_) {
        TRACKMOUSEEVENT t{};
        t.cbSize = sizeof(t);
        t.dwFlags = TME_LEAVE;
        t.hwndTrack = hwnd_;
        tracking_ = TrackMouseEvent(&t) != 0;
    }
}

// ---------------------------------------------------------------------------------------
// Painting

COLORREF TreeMap::leafColor(uint32_t id, const Node& n) {
    if (n.isDir()) return RGB(126, 136, 152);

    // Files are coloured by extension so that file types form visible groups.
    const std::wstring_view name = tree_->name(id);
    const size_t            dot = name.rfind(L'.');
    if (dot == std::wstring_view::npos || dot == 0 || name.size() - dot > 16)
        return RGB(172, 174, 178);

    uint64_t hash = 1469598103934665603ull;
    for (size_t i = dot + 1; i < name.size(); ++i) {
        wchar_t c = name[i];
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c + 32);
        hash = (hash ^ c) * 1099511628211ull;
    }
    const auto it = colors_.find(hash);
    if (it != colors_.end()) return it->second;

    const double   hue = static_cast<double>(hash % 360);
    const double   sat = 0.46 + static_cast<double>((hash >> 20) % 4) * 0.06;
    const double   lum = 0.58 + static_cast<double>((hash >> 28) % 3) * 0.05;
    const COLORREF color = hslColor(hue, sat, lum);
    colors_.emplace(hash, color);
    return color;
}

void TreeMap::render(int w, int h) {
    HDC dc = memDC_;
    fillRect(dc, RECT{0, 0, w, h}, GetSysColor(COLOR_BTNFACE));
    if (items_.empty()) return;

    HGDIOBJ oldFont = SelectObject(dc, font_ ? font_ : GetStockObject(DEFAULT_GUI_FONT));
    SetBkMode(dc, TRANSPARENT);
    const UINT   fmt = DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS;
    const int    inset = scaleDpi(4, dpi_);
    const Node*  nodes = tree_->nodes;
    wchar_t      buf[32];
    std::wstring title;

    for (const Item& it : items_) {
        const Node& n = nodes[it.node];
        const int   iw = it.rc.right - it.rc.left, ih = it.rc.bottom - it.rc.top;

        if (it.kind != LEAF) {
            fillRect(dc, it.rc, frameColor(it.depth));
            if (it.kind == FRAME_TITLED) {
                title.assign(tree_->name(it.node));
                title += L"   ";
                formatSize(buf, 32, tree_->metric(n));
                title += buf;
                RECT t{it.rc.left + inset, it.rc.top, it.rc.right - inset, it.rc.top + titleH_};
                SetTextColor(dc, RGB(236, 238, 242));
                DrawTextW(dc, title.c_str(), static_cast<int>(title.size()), &t, fmt);
            }
            continue;
        }

        // Leave a one pixel gap so the frame colour shows through as a grid.
        RECT rc = it.rc;
        if (iw > 2 && ih > 2) {
            --rc.right;
            --rc.bottom;
        }
        fillRect(dc, rc, leafColor(it.node, n));

        if (iw >= labelMinW_ && ih >= titleH_) {
            const std::wstring_view name = tree_->name(it.node);
            SetTextColor(dc, RGB(20, 22, 26));
            RECT t{rc.left + inset, rc.top, rc.right - inset, rc.top + titleH_};
            DrawTextW(dc, name.data(), static_cast<int>(name.size()), &t, fmt);
            if (ih >= titleH_ * 2) {
                const int len = formatSize(buf, 32, tree_->metric(n));
                t.top += titleH_;
                t.bottom += titleH_;
                DrawTextW(dc, buf, len, &t, fmt);
            }
        }
    }
    SelectObject(dc, oldFont);
}

void TreeMap::onPaint() {
    PAINTSTRUCT ps;
    HDC         wdc = BeginPaint(hwnd_, &ps);
    RECT        rc;
    GetClientRect(hwnd_, &rc);
    const int w = rc.right, h = rc.bottom;

    if (w > 0 && h > 0) {
        if (!memDC_) memDC_ = CreateCompatibleDC(wdc);
        if (!bmp_ || bmpW_ != w || bmpH_ != h) {
            if (bmp_) {
                SelectObject(memDC_, oldBmp_);
                DeleteObject(bmp_);
            }
            bmp_ = CreateCompatibleBitmap(wdc, w, h);
            oldBmp_ = SelectObject(memDC_, bmp_);
            bmpW_ = w;
            bmpH_ = h;
            dirty_ = true;
        }
        if (dirty_) {
            rebuild(w, h);
            render(w, h);
            dirty_ = false;
            hover_ = -1;
            selItem_ = findItem(sel_);
        }

        BitBlt(wdc, 0, 0, w, h, memDC_, 0, 0, SRCCOPY);

        const int count = static_cast<int>(items_.size());
        if (hover_ >= 0 && hover_ < count && hover_ != selItem_)
            frameRect(wdc, items_[hover_].rc, 1, RGB(255, 255, 255));
        if (selItem_ > 0 && selItem_ < count) {
            RECT s = items_[selItem_].rc;
            frameRect(wdc, s, 1, RGB(0, 0, 0));
            InflateRect(&s, -1, -1);
            frameRect(wdc, s, scaleDpi(2, dpi_), RGB(255, 255, 255));
        }
    }
    EndPaint(hwnd_, &ps);
}
