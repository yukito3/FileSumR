#include "model.h"
#include "resource.h"
#include "scanner.h"
#include "treelist.h"
#include "treemap.h"
#include "util.h"

#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>

namespace {

const wchar_t kTitle[] = L"FileSumR";
const wchar_t kMainClass[] = L"FileSumR.Main";
const wchar_t kWelcome[] =
    L"ドライブまたはフォルダーを選んで［スキャン］を押してください。\n\n"
    L"フォルダーをこのウィンドウにドロップしてもスキャンできます。";

enum : UINT {
    ID_BROWSE = 100,
    ID_SCAN,
    ID_STOP,
    ID_EXIT,
    ID_SHOW_FILES,
    ID_SHOW_MAP,
    ID_BY_ALLOC,
    ID_BY_LOGICAL,  // must follow ID_BY_ALLOC (radio group)
    ID_ABOUT,
    ID_OPEN_EXPLORER,
    ID_COPY_PATH,
    ID_SCAN_HERE,
    ID_PROPERTIES,
    ID_USE_MFT,
    ID_RUN_AS_ADMIN,
    ID_COMBO = 200,
};

constexpr UINT     WM_APP_SCANDONE = WM_APP + 1;
constexpr UINT     WM_APP_PICKED = WM_APP + 2;
constexpr UINT_PTR kProgressTimer = 1;

enum StatusPart { SP_INFO, SP_FILES, SP_DIRS, SP_ERRORS, SP_TOTAL, SP_TIME, SP_COUNT };

struct App {
    HINSTANCE inst = nullptr;
    HWND      wnd = nullptr;
    HWND      combo = nullptr, btnBrowse = nullptr, btnScan = nullptr, btnStop = nullptr;
    HWND      status = nullptr;
    HMENU     menu = nullptr;
    HFONT     font = nullptr;
    HICON     iconBig = nullptr, iconSmall = nullptr;  // sized for `dpi`
    int       dpi = 96;

    // Status bar parts are hidden when the window is too narrow for all of them.
    std::wstring statusText[SP_COUNT];
    int          statusSlot[SP_COUNT] = {0, 1, 2, 3, 4, 5};  // -1: hidden

    TreeList list;
    TreeMap  map;
    Scanner  scanner;

    bool         hasTree = false;
    bool         showFiles = true;
    bool         showMap = true;
    bool         byLogical = false;
    bool         useMft = true;     // read the MFT for whole volumes when allowed to
    bool         elevated = false;  // running with administrator rights
    std::wstring root;

    double split = 0.55;  // share of the content area given to the list
    bool   draggingSplit = false;
    RECT   splitRc{};
    int    contentTop = 0, contentBottom = 0;
};

App g;

int xOf(LPARAM l) { return static_cast<int>(static_cast<short>(LOWORD(l))); }
int yOf(LPARAM l) { return static_cast<int>(static_cast<short>(HIWORD(l))); }

// ---------------------------------------------------------------------------------------
// Shell helpers

bool isDirectory(const std::wstring& path) {
    if (path.empty()) return false;
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY);
}

bool isElevated() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    TOKEN_ELEVATION elevation{};
    DWORD           size = 0;
    const bool      yes =
        GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &size) &&
        elevation.TokenIsElevated;
    CloseHandle(token);
    return yes;
}

// Lets an elevated process list every directory whatever its permissions say. Without
// administrator rights the privilege is not held and nothing changes.
void enableBackupPrivilege() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES, &token)) return;
    TOKEN_PRIVILEGES tp{};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    if (LookupPrivilegeValueW(nullptr, SE_BACKUP_NAME, &tp.Privileges[0].Luid))
        AdjustTokenPrivileges(token, FALSE, &tp, 0, nullptr, nullptr);
    CloseHandle(token);
}

std::wstring quoteArg(const std::wstring& arg) {
    std::wstring q = L"\"" + arg;
    // A backslash right before the closing quote would escape it.
    for (size_t i = arg.size(); i > 0 && arg[i - 1] == L'\\'; --i) q.push_back(L'\\');
    q.push_back(L'"');
    return q;
}

// Starts this program again with administrator rights, which the user grants in a UAC
// prompt, on the folder that was scanned last. Returns false if that did not happen.
bool relaunchElevated(HWND owner, const std::wstring& folder) {
    std::wstring exe(32768, L'\0');
    const DWORD  len = GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size()));
    if (!len || len >= exe.size()) return false;
    exe.resize(len);
    const std::wstring args = folder.empty() ? std::wstring() : quoteArg(folder);

    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof(info);
    info.fMask = SEE_MASK_NOASYNC;
    info.hwnd = owner;
    info.lpVerb = L"runas";
    info.lpFile = exe.c_str();
    info.lpParameters = args.c_str();
    info.nShow = SW_SHOWNORMAL;
    return ShellExecuteExW(&info) != 0;
}

std::wstring pickFolder(HWND owner) {
    std::wstring     result;
    IFileOpenDialog* dlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&dlg))))
        return result;

    DWORD opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    dlg->SetTitle(L"スキャンするフォルダーを選択");
    if (SUCCEEDED(dlg->Show(owner))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dlg->GetResult(&item))) {
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                result = path;
                CoTaskMemFree(path);
            }
            item->Release();
        }
    }
    dlg->Release();
    return result;
}

void showInExplorer(const std::wstring& path) {
    PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(path.c_str());
    if (!pidl) {
        MessageBeep(MB_ICONWARNING);
        return;
    }
    SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0);
    ILFree(pidl);
}

void copyToClipboard(HWND owner, const std::wstring& text) {
    if (!OpenClipboard(owner)) return;
    EmptyClipboard();
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    if (HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes)) {
        if (void* p = GlobalLock(mem)) {
            memcpy(p, text.c_str(), bytes);
            GlobalUnlock(mem);
            if (!SetClipboardData(CF_UNICODETEXT, mem)) GlobalFree(mem);
        } else {
            GlobalFree(mem);
        }
    }
    CloseClipboard();
}

// The application icon at `size` pixels. The .ico holds sizes from 16 to 256 px, so the
// system picks an exact or near match rather than stretching a small image.
HICON loadAppIcon(int size, UINT flags = 0) {
    return static_cast<HICON>(
        LoadImageW(g.inst, MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON, size, size, flags));
}

// Gives the window icons that fit its DPI (title bar, Alt+Tab, taskbar).
void applyIcons() {
    const UINT dpi = static_cast<UINT>(g.dpi);
    HICON      big = loadAppIcon(GetSystemMetricsForDpi(SM_CXICON, dpi));
    HICON      sm = loadAppIcon(GetSystemMetricsForDpi(SM_CXSMICON, dpi));
    // The window does not copy an icon it is given, so the one it showed before can be
    // freed only once it has the new one.
    auto set = [](WPARAM which, HICON icon, HICON& held) {
        if (!icon) return;
        SendMessageW(g.wnd, WM_SETICON, which, reinterpret_cast<LPARAM>(icon));
        if (held) DestroyIcon(held);
        held = icon;
    };
    set(ICON_BIG, big, g.iconBig);
    set(ICON_SMALL, sm, g.iconSmall);
}

// ---------------------------------------------------------------------------------------
// Status bar and controls

void setStatus(StatusPart part, const std::wstring& text) {
    g.statusText[part] = text;
    if (g.statusSlot[part] >= 0) {
        SendMessageW(g.status, SB_SETTEXTW, static_cast<WPARAM>(g.statusSlot[part]),
                     reinterpret_cast<LPARAM>(text.c_str()));
    }
}

void layoutStatus(int width) {
    // Widths at 96 dpi; the first part takes whatever is left.
    static const int kWidth[SP_COUNT] = {0, 135, 140, 105, 140, 165};
    // Dropped in this order while the selection info would get too little room.
    static const StatusPart kDropOrder[] = {SP_TIME, SP_ERRORS, SP_DIRS, SP_FILES};

    bool show[SP_COUNT];
    int  fixed = 0;
    for (int i = 0; i < SP_COUNT; ++i) {
        show[i] = true;
        fixed += scaleDpi(kWidth[i], g.dpi);
    }
    for (StatusPart p : kDropOrder) {
        if (width - fixed >= scaleDpi(340, g.dpi)) break;
        show[p] = false;
        fixed -= scaleDpi(kWidth[p], g.dpi);
    }

    int edges[SP_COUNT];
    int count = 0;
    int x = std::max(width - fixed, scaleDpi(40, g.dpi));
    for (int i = 0; i < SP_COUNT; ++i) {
        if (!show[i]) {
            g.statusSlot[i] = -1;
            continue;
        }
        x += scaleDpi(kWidth[i], g.dpi);
        g.statusSlot[i] = count;
        edges[count++] = x;
    }
    edges[count - 1] = -1;
    SendMessageW(g.status, SB_SETPARTS, static_cast<WPARAM>(count), reinterpret_cast<LPARAM>(edges));
    for (int i = 0; i < SP_COUNT; ++i) {
        if (g.statusSlot[i] >= 0) {
            SendMessageW(g.status, SB_SETTEXTW, static_cast<WPARAM>(g.statusSlot[i]),
                         reinterpret_cast<LPARAM>(g.statusText[i].c_str()));
        }
    }
}

void setStatusErrors(uint32_t errors) {
    setStatus(SP_ERRORS, errors ? L"読取不可 " + countText(errors) : std::wstring());
}

void showNodeStatus(uint32_t node) {
    if (!g.hasTree || node == NONE) {
        setStatus(SP_INFO, L"");
        return;
    }
    const Tree& t = g.scanner.tree();
    const Node& n = t.nodes[node];
    // Sizes first: a long path may be cut off at the end, the numbers must not be.
    std::wstring s = L"ディスク上 " + sizeText(n.alloc) + L" (" + countText(n.alloc) + L" バイト)";
    s += L" / サイズ " + sizeText(n.size) + L"    " + t.path(node);
    setStatus(SP_INFO, s);
}

void showElapsed() {
    wchar_t buf[64];
    if (g.scanner.usedMft())
        swprintf_s(buf, 64, L"%.2f 秒 / MFT 読み取り", g.scanner.elapsed());
    else
        swprintf_s(buf, 64, L"%.2f 秒 / %u スレッド", g.scanner.elapsed(), g.scanner.threads());
    setStatus(SP_TIME, buf);
}

void showTotals() {
    const Tree&        t = g.scanner.tree();
    const Node&        r = t.nodes[0];
    const ScanProgress p = g.scanner.progress();

    setStatus(SP_FILES, countText(r.files) + L" ファイル");
    setStatus(SP_DIRS, countText(r.dirs) + L" フォルダー");
    setStatusErrors(p.errors);
    setStatus(SP_TOTAL, sizeText(t.metric(r)) + (t.byLogical ? L" (サイズ)" : L" (ディスク上)"));
    showElapsed();
}

void updateTitle() {
    std::wstring title = kTitle;
    if (g.elevated) title += L" (管理者)";
    if (!g.root.empty()) {
        const Tree& t = g.scanner.tree();
        if (g.scanner.running())
            title += L" - " + g.root + L" (スキャン中)";
        else if (t.valid() && t.incomplete)
            // Without a tree the scan was stopped before it had anything to show.
            title += L" - " + g.root + (g.hasTree ? L" (中止: 途中までの結果)" : L" (中止)");
        else
            title += L" - " + g.root;
    }
    SetWindowTextW(g.wnd, title.c_str());
}

void updateControls() {
    const bool run = g.scanner.running();
    EnableWindow(g.combo, !run);
    EnableWindow(g.btnBrowse, !run);
    EnableWindow(g.btnScan, !run);
    EnableWindow(g.btnStop, run);
    EnableMenuItem(g.menu, ID_BROWSE, run ? MF_GRAYED : MF_ENABLED);
    EnableMenuItem(g.menu, ID_SCAN, run ? MF_GRAYED : MF_ENABLED);
    EnableMenuItem(g.menu, ID_STOP, run ? MF_ENABLED : MF_GRAYED);
    EnableMenuItem(g.menu, ID_RUN_AS_ADMIN, run || g.elevated ? MF_GRAYED : MF_ENABLED);
}

std::wstring comboText() {
    const int    len = GetWindowTextLengthW(g.combo);
    std::wstring s(static_cast<size_t>(len) + 1, L'\0');
    const int    got = GetWindowTextW(g.combo, s.data(), len + 1);
    s.resize(static_cast<size_t>(std::max(got, 0)));
    return s;
}

void rememberPath(const std::wstring& path) {
    if (SendMessageW(g.combo, CB_FINDSTRINGEXACT, static_cast<WPARAM>(-1),
                     reinterpret_cast<LPARAM>(path.c_str())) == CB_ERR) {
        SendMessageW(g.combo, CB_INSERTSTRING, 0, reinterpret_cast<LPARAM>(path.c_str()));
    }
}

void fillDrives() {
    wchar_t     buf[512];
    const DWORD n = GetLogicalDriveStringsW(511, buf);
    if (!n || n > 511) return;
    for (const wchar_t* p = buf; *p; p += wcslen(p) + 1) {
        const UINT type = GetDriveTypeW(p);
        if (type == DRIVE_FIXED || type == DRIVE_REMOVABLE || type == DRIVE_REMOTE ||
            type == DRIVE_RAMDISK) {
            SendMessageW(g.combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(p));
        }
    }
}

void applyFont() {
    NONCLIENTMETRICSW ncm{};
    ncm.cbSize = sizeof(ncm);
    HFONT font = nullptr;
    if (SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0,
                                   static_cast<UINT>(g.dpi)))
        font = CreateFontIndirectW(&ncm.lfMessageFont);
    if (!font) font = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));

    HFONT old = g.font;
    g.font = font;
    for (HWND h : {g.combo, g.btnBrowse, g.btnScan, g.btnStop, g.status})
        SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
    g.list.setFont(font, g.dpi);
    g.map.setFont(font, g.dpi);
    if (old) DeleteObject(old);
}

void layout() {
    RECT rc;
    GetClientRect(g.wnd, &rc);
    const int W = rc.right, H = rc.bottom;

    SendMessageW(g.status, WM_SIZE, 0, 0);
    RECT sb;
    GetWindowRect(g.status, &sb);
    const int statusH = sb.bottom - sb.top;
    layoutStatus(W);

    const int pad = scaleDpi(8, g.dpi);
    const int gap = scaleDpi(6, g.dpi);
    const int wBrowse = scaleDpi(84, g.dpi), wScan = scaleDpi(96, g.dpi);
    const int wStop = scaleDpi(72, g.dpi);
    const int comboW = std::max(scaleDpi(120, g.dpi), W - pad * 2 - gap * 3 - wBrowse - wScan - wStop);

    // For a drop-down combo box the height passed here is that of the opened list.
    MoveWindow(g.combo, pad, pad, comboW, scaleDpi(420, g.dpi), TRUE);
    // Resizing a combo box selects its text; undo that unless the user is typing in it.
    if (GetParent(GetFocus()) != g.combo) SendMessageW(g.combo, CB_SETEDITSEL, 0, MAKELPARAM(-1, 0));
    RECT cb;
    GetWindowRect(g.combo, &cb);
    const int rowH = std::max<int>(cb.bottom - cb.top, scaleDpi(22, g.dpi));

    int x = pad + comboW + gap;
    MoveWindow(g.btnBrowse, x, pad, wBrowse, rowH, TRUE);
    x += wBrowse + gap;
    MoveWindow(g.btnScan, x, pad, wScan, rowH, TRUE);
    x += wScan + gap;
    MoveWindow(g.btnStop, x, pad, wStop, rowH, TRUE);

    const int top = pad + rowH + pad;
    const int bottom = std::max(top, H - statusH);
    const int content = bottom - top;
    g.contentTop = top;
    g.contentBottom = bottom;

    if (g.showMap) {
        const int splitH = scaleDpi(6, g.dpi);
        const int listH = std::clamp(static_cast<int>((content - splitH) * g.split), 0,
                                     std::max(0, content - splitH));
        MoveWindow(g.list.hwnd(), 0, top, W, listH, TRUE);
        g.splitRc = RECT{0, top + listH, W, top + listH + splitH};
        MoveWindow(g.map.hwnd(), 0, top + listH + splitH, W,
                   std::max(0, content - listH - splitH), TRUE);
        ShowWindow(g.map.hwnd(), SW_SHOWNA);
    } else {
        MoveWindow(g.list.hwnd(), 0, top, W, content, TRUE);
        g.splitRc = RECT{};
        ShowWindow(g.map.hwnd(), SW_HIDE);
    }
}

// ---------------------------------------------------------------------------------------
// Scanning

void onProgress() {
    if (!g.scanner.running()) return;
    const ScanProgress p = g.scanner.progress();

    std::wstring text = L"スキャン中...\n\n" + g.root + L"\n\n";
    text += countText(p.files) + L" ファイル    " + countText(p.dirs) + L" フォルダー    " +
            sizeText(p.bytes);
    wchar_t buf[48];
    swprintf_s(buf, 48, L"\n%.1f 秒", g.scanner.elapsed());
    text += buf;

    double         progress = -1;
    const uint64_t used = g.scanner.volumeUsed();
    if (used) progress = std::min(1.0, static_cast<double>(p.bytes) / static_cast<double>(used));
    g.list.setOverlay(text, progress);

    setStatus(SP_FILES, countText(p.files) + L" ファイル");
    setStatus(SP_DIRS, countText(p.dirs) + L" フォルダー");
    setStatusErrors(p.errors);
    setStatus(SP_TOTAL, sizeText(p.bytes));
    setStatus(SP_TIME, buf + 1);
}

void startScan(const std::wstring& input) {
    if (g.scanner.running()) return;

    const std::wstring root = normalizeDir(input);
    if (!isDirectory(root)) {
        const std::wstring msg = L"フォルダーが見つかりません。\n\n" + input;
        MessageBoxW(g.wnd, msg.c_str(), kTitle, MB_ICONWARNING);
        return;
    }

    // The views must let go of the old tree before the scanner frees it.
    g.hasTree = false;
    g.list.setTree(nullptr);
    g.map.setTree(nullptr);

    if (!g.scanner.start(root, g.byLogical, g.wnd, WM_APP_SCANDONE, 0,
                         g.useMft ? ScanMode::Auto : ScanMode::Walk)) {
        g.list.setOverlay(kWelcome, -1);
        MessageBoxW(g.wnd, L"スキャンを開始できませんでした。", kTitle, MB_ICONERROR);
        return;
    }

    g.root = root;
    SetWindowTextW(g.combo, root.c_str());
    rememberPath(root);
    setStatus(SP_INFO, L"スキャン中: " + root);
    updateControls();
    updateTitle();
    SetFocus(g.list.hwnd());
    SetTimer(g.wnd, kProgressTimer, 100, nullptr);
    onProgress();
}

void onScanDone() {
    KillTimer(g.wnd, kProgressTimer);
    g.scanner.join();

    Tree& t = g.scanner.tree();
    if (t.byLogical != g.byLogical) t.resort(g.byLogical);

    // Reading the MFT builds the tree only once the whole table is read, so a stopped MFT
    // scan leaves an empty root; so does a scan stopped before the walk listed the root.
    // An empty root would read as an empty folder, so it is not shown at all.
    const bool nothing =
        t.valid() && t.incomplete && (g.scanner.usedMft() || t.nodes[0].childCount == 0);

    g.hasTree = t.valid() && !nothing;
    g.list.setOverlay(L"", -1);
    if (g.hasTree) {
        g.list.setTree(&t);
        g.map.setTree(&t);
        showTotals();
        if (t.incomplete) setStatus(SP_INFO, L"スキャンを中止しました (途中までの結果です)");
    } else if (nothing) {
        g.list.setOverlay(g.scanner.usedMft()
                              ? L"スキャンを中止しました。\n\n"
                                L"MFT 読み取りでは、最後まで読み終えないと結果を表示できません。"
                              : L"スキャンを中止しました。",
                          -1);
        setStatus(SP_INFO, L"スキャンを中止しました");
        setStatus(SP_FILES, L"");
        setStatus(SP_DIRS, L"");
        setStatusErrors(0);
        setStatus(SP_TOTAL, L"");
        showElapsed();
    }
    updateControls();
    updateTitle();
}

void setMetric(bool logical) {
    if (g.byLogical == logical) return;
    g.byLogical = logical;
    CheckMenuRadioItem(g.menu, ID_BY_ALLOC, ID_BY_LOGICAL, logical ? ID_BY_LOGICAL : ID_BY_ALLOC,
                       MF_BYCOMMAND);
    if (!g.hasTree || g.scanner.running()) return;

    // Re-sorting moves nodes, so the views are detached and start over.
    const HCURSOR old = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
    g.list.setTree(nullptr);
    g.map.setTree(nullptr);
    Tree& t = g.scanner.tree();
    t.resort(logical);
    g.list.setTree(&t);
    g.map.setTree(&t);
    showTotals();
    SetCursor(old);
}

void showContextMenu(uint32_t node, POINT pt) {
    if (!g.hasTree || node == NONE) return;
    const Tree& t = g.scanner.tree();
    const Node& n = t.nodes[node];

    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, ID_OPEN_EXPLORER, L"エクスプローラーで表示(&E)");
    AppendMenuW(menu, MF_STRING, ID_COPY_PATH, L"パスをコピー(&C)\tCtrl+C");
    if (n.isDir() && node != 0 && !(n.flags & NF_LINK))
        AppendMenuW(menu, MF_STRING, ID_SCAN_HERE, L"このフォルダーをスキャン(&S)");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, ID_PROPERTIES, L"プロパティ(&R)");
    const UINT cmd = static_cast<UINT>(TrackPopupMenu(
        menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, g.wnd, nullptr));
    DestroyMenu(menu);
    if (!cmd) return;

    const std::wstring path = t.path(node);
    switch (cmd) {
    case ID_OPEN_EXPLORER:
        showInExplorer(path);
        break;
    case ID_COPY_PATH:
        copyToClipboard(g.wnd, path);
        break;
    case ID_SCAN_HERE:
        startScan(path);
        break;
    case ID_PROPERTIES:
        SHObjectProperties(g.wnd, SHOP_FILEPATH, path.c_str(), nullptr);
        break;
    }
}

// ---------------------------------------------------------------------------------------
// Main window

HMENU buildMenu() {
    HMENU bar = CreateMenu();

    HMENU file = CreatePopupMenu();
    AppendMenuW(file, MF_STRING, ID_BROWSE, L"フォルダーを選択(&O)...\tCtrl+O");
    AppendMenuW(file, MF_STRING, ID_SCAN, L"スキャン(&S)\tF5");
    AppendMenuW(file, MF_STRING, ID_STOP, L"中止(&C)\tEsc");
    AppendMenuW(file, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(file, MF_STRING | MF_CHECKED, ID_USE_MFT,
                L"ドライブ全体は MFT を直接読み取る (管理者として実行時)(&M)");
    AppendMenuW(file, MF_STRING, ID_RUN_AS_ADMIN, L"管理者として再起動(&A)...");
    AppendMenuW(file, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(file, MF_STRING, ID_EXIT, L"終了(&X)");
    AppendMenuW(bar, MF_POPUP, reinterpret_cast<UINT_PTR>(file), L"ファイル(&F)");

    HMENU view = CreatePopupMenu();
    AppendMenuW(view, MF_STRING | MF_CHECKED, ID_SHOW_FILES, L"ファイルも表示(&F)");
    AppendMenuW(view, MF_STRING | MF_CHECKED, ID_SHOW_MAP, L"ツリーマップ(&T)");
    AppendMenuW(view, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(view, MF_STRING, ID_BY_ALLOC, L"ディスク上のサイズで集計(&D)");
    AppendMenuW(view, MF_STRING, ID_BY_LOGICAL, L"ファイルサイズで集計(&L)");
    CheckMenuRadioItem(view, ID_BY_ALLOC, ID_BY_LOGICAL, ID_BY_ALLOC, MF_BYCOMMAND);
    AppendMenuW(bar, MF_POPUP, reinterpret_cast<UINT_PTR>(view), L"表示(&V)");

    HMENU help = CreatePopupMenu();
    AppendMenuW(help, MF_STRING, ID_ABOUT, L"バージョン情報(&A)");
    AppendMenuW(bar, MF_POPUP, reinterpret_cast<UINT_PTR>(help), L"ヘルプ(&H)");
    return bar;
}

HWND makeChild(const wchar_t* cls, const wchar_t* text, DWORD style, UINT id) {
    return CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, g.wnd,
                           reinterpret_cast<HMENU>(static_cast<UINT_PTR>(id)), g.inst, nullptr);
}

void onCreate() {
    g.dpi = static_cast<int>(GetDpiForWindow(g.wnd));

    g.combo = makeChild(WC_COMBOBOXW, nullptr,
                        WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWN | CBS_AUTOHSCROLL, ID_COMBO);
    g.btnBrowse = makeChild(WC_BUTTONW, L"参照...", WS_TABSTOP | BS_PUSHBUTTON, ID_BROWSE);
    g.btnScan = makeChild(WC_BUTTONW, L"スキャン", WS_TABSTOP | BS_DEFPUSHBUTTON, ID_SCAN);
    g.btnStop = makeChild(WC_BUTTONW, L"中止", WS_TABSTOP | BS_PUSHBUTTON, ID_STOP);
    g.status = CreateWindowExW(0, STATUSCLASSNAMEW, nullptr,
                               WS_CHILD | WS_VISIBLE | SBARS_SIZEGRIP, 0, 0, 0, 0, g.wnd, nullptr,
                               g.inst, nullptr);
    g.list.create(g.wnd, g.inst);
    g.map.create(g.wnd, g.inst);

    fillDrives();
    if (SendMessageW(g.combo, CB_GETCOUNT, 0, 0) > 0) SendMessageW(g.combo, CB_SETCURSEL, 0, 0);
    applyFont();
    applyIcons();
    g.list.setOverlay(kWelcome, -1);
    updateControls();
    updateTitle();
    DragAcceptFiles(g.wnd, TRUE);
    // Windows does not pass messages from Explorer, which runs without administrator
    // rights, to an elevated window unless the window lets them through: WM_DROPFILES and
    // the two messages that carry the dropped names over (0x0049 is WM_COPYGLOBALDATA).
    if (g.elevated) {
        for (UINT m : {static_cast<UINT>(WM_DROPFILES), static_cast<UINT>(WM_COPYDATA), 0x0049u})
            ChangeWindowMessageFilterEx(g.wnd, m, MSGFLT_ALLOW, nullptr);
    }
}

void onCommand(UINT id, UINT code) {
    switch (id) {
    case ID_COMBO:
        // Picking a drive from the opened list starts the scan right away.
        if (code == CBN_SELENDOK && SendMessageW(g.combo, CB_GETDROPPEDSTATE, 0, 0))
            PostMessageW(g.wnd, WM_APP_PICKED, 0, 0);
        break;
    case ID_BROWSE:
        if (!g.scanner.running()) {
            const std::wstring path = pickFolder(g.wnd);
            if (!path.empty()) startScan(path);
        }
        break;
    case ID_SCAN:
        startScan(comboText());
        break;
    case ID_STOP:
        g.scanner.cancel();
        break;
    case ID_USE_MFT:
        g.useMft = !g.useMft;
        CheckMenuItem(g.menu, ID_USE_MFT, g.useMft ? MF_CHECKED : MF_UNCHECKED);
        break;
    case ID_RUN_AS_ADMIN:
        if (!g.scanner.running() && !g.elevated && relaunchElevated(g.wnd, g.root))
            PostMessageW(g.wnd, WM_CLOSE, 0, 0);
        break;
    case ID_EXIT:
        SendMessageW(g.wnd, WM_CLOSE, 0, 0);
        break;
    case ID_SHOW_FILES:
        g.showFiles = !g.showFiles;
        CheckMenuItem(g.menu, ID_SHOW_FILES, g.showFiles ? MF_CHECKED : MF_UNCHECKED);
        g.list.setShowFiles(g.showFiles);
        break;
    case ID_SHOW_MAP:
        g.showMap = !g.showMap;
        CheckMenuItem(g.menu, ID_SHOW_MAP, g.showMap ? MF_CHECKED : MF_UNCHECKED);
        layout();
        break;
    case ID_BY_ALLOC:
        setMetric(false);
        break;
    case ID_BY_LOGICAL:
        setMetric(true);
        break;
    case ID_ABOUT: {
        MSGBOXPARAMSW box{};
        box.cbSize = sizeof(box);
        box.hwndOwner = g.wnd;
        box.hInstance = g.inst;
        box.lpszText = L"FileSumR 1.1\n\n"
                       L"フォルダーごとのディスク使用量を集計して表示します。\n\n"
                       L"NT ネイティブ API と全 CPU コアを使った並列スキャンで高速に動作します。\n"
                       L"管理者として実行すると、ドライブ全体のスキャンでは MFT を直接読み取り、"
                       L"さらに高速になります。";
        box.lpszCaption = kTitle;
        box.dwStyle = MB_OK | MB_USERICON;
        box.lpszIcon = MAKEINTRESOURCEW(IDI_APP);
        MessageBoxIndirectW(&box);
        break;
    }
    }
}

void onDropFiles(HDROP drop) {
    const UINT   len = DragQueryFileW(drop, 0, nullptr, 0);
    std::wstring path(static_cast<size_t>(len) + 1, L'\0');
    DragQueryFileW(drop, 0, path.data(), len + 1);
    path.resize(len);
    DragFinish(drop);
    if (path.empty()) return;

    // A dropped file stands for the folder that contains it.
    const DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        const size_t slash = path.find_last_of(L'\\');
        if (slash != std::wstring::npos) path.resize(slash);
    }
    startScan(path);
}

LRESULT CALLBACK mainProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_CREATE:
        g.wnd = h;
        onCreate();
        return 0;
    case WM_SIZE:
        if (w != SIZE_MINIMIZED) layout();
        return 0;
    case WM_GETMINMAXINFO: {
        auto* mm = reinterpret_cast<MINMAXINFO*>(l);
        mm->ptMinTrackSize.x = scaleDpi(640, g.dpi);
        mm->ptMinTrackSize.y = scaleDpi(420, g.dpi);
        return 0;
    }
    case WM_COMMAND:
        onCommand(LOWORD(w), HIWORD(w));
        return 0;
    case WM_TIMER:
        if (w == kProgressTimer) onProgress();
        return 0;
    case WM_APP_SCANDONE:
        onScanDone();
        return 0;
    case WM_APP_PICKED: {
        const LRESULT sel = SendMessageW(g.combo, CB_GETCURSEL, 0, 0);
        if (sel == CB_ERR) return 0;
        const LRESULT len = SendMessageW(g.combo, CB_GETLBTEXTLEN, static_cast<WPARAM>(sel), 0);
        if (len == CB_ERR) return 0;
        std::wstring text(static_cast<size_t>(len) + 1, L'\0');
        SendMessageW(g.combo, CB_GETLBTEXT, static_cast<WPARAM>(sel),
                     reinterpret_cast<LPARAM>(text.data()));
        text.resize(static_cast<size_t>(len));
        startScan(text);
        return 0;
    }

    case WM_TL_SELCHANGED:
        g.map.setSelection(static_cast<uint32_t>(w));
        showNodeStatus(static_cast<uint32_t>(w));
        return 0;
    case WM_TL_CONTEXT:
    case WM_TM_CONTEXT:
        showContextMenu(static_cast<uint32_t>(w), POINT{xOf(l), yOf(l)});
        return 0;
    case WM_TL_COPY:
        if (g.hasTree && static_cast<uint32_t>(w) != NONE)
            copyToClipboard(h, g.scanner.tree().path(static_cast<uint32_t>(w)));
        return 0;
    case WM_TM_SELECT:
        g.list.selectNode(static_cast<uint32_t>(w));
        return 0;
    case WM_TM_HOVER:
        showNodeStatus(static_cast<uint32_t>(w) == NONE ? g.list.selected()
                                                        : static_cast<uint32_t>(w));
        return 0;

    case WM_SETCURSOR:
        if (reinterpret_cast<HWND>(w) == h && LOWORD(l) == HTCLIENT) {
            POINT pt;
            GetCursorPos(&pt);
            ScreenToClient(h, &pt);
            if (PtInRect(&g.splitRc, pt)) {
                SetCursor(LoadCursorW(nullptr, IDC_SIZENS));
                return TRUE;
            }
        }
        break;
    case WM_LBUTTONDOWN: {
        const POINT pt{xOf(l), yOf(l)};
        if (PtInRect(&g.splitRc, pt)) {
            g.draggingSplit = true;
            SetCapture(h);
        }
        return 0;
    }
    case WM_MOUSEMOVE:
        if (g.draggingSplit) {
            const int span = g.contentBottom - g.contentTop;
            if (span > 0) {
                g.split = std::clamp(static_cast<double>(yOf(l) - g.contentTop) / span, 0.1, 0.9);
                layout();
            }
        }
        return 0;
    case WM_LBUTTONUP:
        if (g.draggingSplit) ReleaseCapture();
        return 0;
    case WM_CAPTURECHANGED:
        g.draggingSplit = false;
        return 0;

    case WM_DPICHANGED: {
        g.dpi = HIWORD(w);
        applyFont();
        applyIcons();
        const RECT* r = reinterpret_cast<const RECT*>(l);
        SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        layout();
        return 0;
    }
    case WM_DROPFILES:
        onDropFiles(reinterpret_cast<HDROP>(w));
        return 0;
    case WM_SETFOCUS:
        SetFocus(g.list.hwnd());
        return 0;
    case WM_CLOSE:
        g.scanner.cancel();
        g.scanner.join();
        DestroyWindow(h);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

int runGui(const std::wstring& initialPath, int show) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    INITCOMMONCONTROLSEX icc{};
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_WIN95_CLASSES | ICC_STANDARD_CLASSES;
    InitCommonControlsEx(&icc);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = mainProc;
    wc.hInstance = g.inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(static_cast<INT_PTR>(COLOR_BTNFACE + 1));
    wc.lpszClassName = kMainClass;
    wc.hIcon = loadAppIcon(GetSystemMetrics(SM_CXICON), LR_SHARED);
    wc.hIconSm = loadAppIcon(GetSystemMetrics(SM_CXSMICON), LR_SHARED);
    if (!RegisterClassExW(&wc) || !TreeList::registerClass(g.inst) ||
        !TreeMap::registerClass(g.inst))
        return 1;

    const int dpi = static_cast<int>(GetDpiForSystem());
    g.menu = buildMenu();
    HWND wnd = CreateWindowExW(0, kMainClass, kTitle, WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                               CW_USEDEFAULT, CW_USEDEFAULT, scaleDpi(1180, dpi),
                               scaleDpi(800, dpi), nullptr, g.menu, g.inst, nullptr);
    if (!wnd) return 1;
    ShowWindow(wnd, show);
    UpdateWindow(wnd);

    if (!initialPath.empty()) startScan(initialPath);

    ACCEL accels[] = {
        {FVIRTKEY, VK_F5, static_cast<WORD>(ID_SCAN)},
        {FVIRTKEY, VK_ESCAPE, static_cast<WORD>(ID_STOP)},
        {FVIRTKEY | FCONTROL, 'O', static_cast<WORD>(ID_BROWSE)},
    };
    HACCEL accel = CreateAcceleratorTableW(accels, static_cast<int>(std::size(accels)));

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN) {
            const bool inCombo = msg.hwnd == g.combo || GetParent(msg.hwnd) == g.combo;
            const bool dropped = SendMessageW(g.combo, CB_GETDROPPEDSTATE, 0, 0) != 0;
            if (dropped) {
                // Let the open list handle Enter and Esc itself.
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
                continue;
            }
            if (msg.wParam == VK_RETURN && inCombo) {
                SendMessageW(g.wnd, WM_COMMAND, ID_SCAN, 0);
                continue;
            }
            if (msg.wParam == VK_TAB) {
                SetFocus(inCombo ? g.list.hwnd() : g.combo);
                continue;
            }
        }
        if (accel && TranslateAcceleratorW(g.wnd, accel, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (accel) DestroyAcceleratorTable(accel);
    CoUninitialize();
    return static_cast<int>(msg.wParam);
}

// ---------------------------------------------------------------------------------------
// Headless mode: FileSumR.exe --bench <path> [--threads N] [--top N] [--logical]
//                             [--verify] [--dump] [--mft | --no-mft]
// Prints tab-separated results (UTF-8 when redirected), for benchmarking and testing.

struct BenchOptions {
    std::wstring path;
    unsigned     threads = 0;
    int          top = 0;
    bool         logical = false;
    bool         verify = false;
    bool         dump = false;
    ScanMode     mode = ScanMode::Auto;
};

void writeOut(const std::wstring& text) {
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!out || out == INVALID_HANDLE_VALUE) {
        if (!AttachConsole(ATTACH_PARENT_PROCESS)) return;
        out = CreateFileW(L"CONOUT$", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                          OPEN_EXISTING, 0, nullptr);
        if (out == INVALID_HANDLE_VALUE) return;
    }

    DWORD mode = 0;
    if (GetConsoleMode(out, &mode)) {
        size_t done = 0;
        while (done < text.size()) {
            const DWORD chunk = static_cast<DWORD>(std::min<size_t>(text.size() - done, 16384));
            DWORD       written = 0;
            if (!WriteConsoleW(out, text.data() + done, chunk, &written, nullptr) || !written)
                return;
            done += written;
        }
        return;
    }

    const int bytes = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                          nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) return;
    std::string utf8(static_cast<size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), utf8.data(), bytes,
                        nullptr, nullptr);
    size_t done = 0;
    while (done < utf8.size()) {
        DWORD written = 0;
        if (!WriteFile(out, utf8.data() + done, static_cast<DWORD>(utf8.size() - done), &written,
                       nullptr) ||
            !written)
            return;
        done += written;
    }
}

void appendNodeLine(std::wstring& out, const Tree& t, uint32_t id, const std::wstring& label) {
    const Node& n = t.nodes[id];
    wchar_t     buf[160];
    swprintf_s(buf, 160, L"%ls\t%llu\t%llu\t%u\t%u\t0x%02X\t", n.isDir() ? L"D" : L"F", n.alloc,
               n.size, n.files, n.dirs, n.flags);
    out += buf;
    out += label;
    out += L"\n";
}

int runBench(const BenchOptions& o) {
    const std::wstring root = normalizeDir(o.path);
    Scanner            scanner;
    if (!isDirectory(root) || !scanner.start(root, o.logical, nullptr, 0, o.threads, o.mode)) {
        writeOut(L"error\tcannot scan: " + o.path + L"\n");
        return 2;
    }
    scanner.join();
    if (o.mode == ScanMode::Mft && !scanner.usedMft()) {
        writeOut(L"error\tcannot read the MFT (needs administrator rights and NTFS)\n");
        return 4;
    }

    const Tree&        t = scanner.tree();
    const Node&        r = t.nodes[0];
    const ScanProgress p = scanner.progress();
    int                exitCode = 0;

    std::wstring out;
    wchar_t      buf[256];
    out += L"root\t" + root + L"\n";
    swprintf_s(buf, 256,
               L"mode\t%ls\nthreads\t%u\nelapsed_ms\t%.3f\nfiles\t%u\ndirs\t%u\n"
               L"size_bytes\t%llu\nalloc_bytes\t%llu\nerrors\t%u\nincomplete\t%d\n",
               scanner.usedMft() ? L"mft" : L"walk", scanner.threads(), scanner.elapsed() * 1000.0,
               r.files, r.dirs, r.size, r.alloc, p.errors, t.incomplete ? 1 : 0);
    out += buf;
    if (scanner.usedMft()) {
        const MftTimes& m = scanner.mftTimes();
        swprintf_s(buf, 256,
                   L"mft_inspect_ms\t%.3f\nmft_open_ms\t%.3f\nmft_locate_ms\t%.3f\n"
                   L"mft_read_ms\t%.3f\nmft_build_ms\t%.3f\nmft_close_ms\t%.3f\n",
                   m.inspect * 1000.0, m.open * 1000.0, m.locate * 1000.0, m.read * 1000.0,
                   m.build * 1000.0, m.close * 1000.0);
        out += buf;
    }

    if (o.verify) {
        uint64_t       visited = 0;
        const uint64_t bad = t.verify(&visited);
        swprintf_s(buf, 256, L"verify\t%ls\t%llu problems\t%llu nodes\n", bad ? L"FAILED" : L"OK",
                   bad, visited);
        out += buf;
        if (bad) exitCode = 3;
    }

    if (o.top > 0) {
        out += L"# top children: type, alloc, size, files, dirs, flags, name\n";
        const uint32_t n = std::min<uint32_t>(r.childCount, static_cast<uint32_t>(o.top));
        for (uint32_t i = 0; i < n; ++i)
            appendNodeLine(out, t, r.firstChild + i, std::wstring(t.name(r.firstChild + i)));
    }

    if (o.dump) {
        out += L"# all nodes: type, alloc, size, files, dirs, flags, path\n";
        std::vector<uint32_t> stack{0};
        while (!stack.empty()) {
            const uint32_t id = stack.back();
            stack.pop_back();
            // The path is rebuilt from the parent links, which exercises them.
            appendNodeLine(out, t, id, t.path(id));
            const Node& n = t.nodes[id];
            for (uint32_t i = n.childCount; i-- > 0;) stack.push_back(n.firstChild + i);
        }
    }

    writeOut(out);
    return exitCode;
}

}  // namespace

int APIENTRY wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int show) {
    g.inst = inst;
    g.elevated = isElevated();
    enableBackupPrivilege();

    int     argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);

    BenchOptions bench;
    bool         isBench = false;
    std::wstring path;
    for (int i = 1; argv && i < argc; ++i) {
        const std::wstring a = argv[i];
        if (a == L"--bench") {
            isBench = true;
        } else if (a == L"--threads" && i + 1 < argc) {
            bench.threads = static_cast<unsigned>(std::max(0, _wtoi(argv[++i])));
        } else if (a == L"--top" && i + 1 < argc) {
            bench.top = _wtoi(argv[++i]);
        } else if (a == L"--logical") {
            bench.logical = true;
        } else if (a == L"--verify") {
            bench.verify = true;
        } else if (a == L"--dump") {
            bench.dump = true;
        } else if (a == L"--mft") {
            bench.mode = ScanMode::Mft;
        } else if (a == L"--no-mft") {
            bench.mode = ScanMode::Walk;
        } else if (path.empty()) {
            path = a;
        }
    }
    if (argv) LocalFree(argv);

    if (isBench) {
        bench.path = path;
        return runBench(bench);
    }
    return runGui(path, show);
}
