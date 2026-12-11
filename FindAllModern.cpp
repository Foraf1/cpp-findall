#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <winioctl.h>
#include <commctrl.h>
#include <shellapi.h>
#include <uxtheme.h>
#include <objidl.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cwctype>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

// GDI+ использует min/max, которые отключены через NOMINMAX.
namespace Gdiplus { using std::min; using std::max; }
#include <gdiplus.h>

#ifdef _MSC_VER
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "uxtheme.lib")
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")
#endif

struct Entry {
    uint64_t id = 0;
    uint64_t parent = 0;
    std::wstring name;
    std::wstring low;
    bool dir = false;
};

struct Drive {
    wchar_t letter = L'C';
    std::vector<Entry> e;
    std::unordered_map<uint64_t, uint32_t> map;
};

static std::vector<std::unique_ptr<Drive>> g_drives;
static std::mutex g_mtx;
static std::atomic<size_t> g_total{0};
static std::atomic<bool> g_indexing{true};

struct Hit { uint32_t drive; uint32_t idx; };
static std::vector<Hit> g_hits;

static HWND g_main, g_edit, g_list, g_status;

#define WM_INDEX_PROGRESS (WM_APP + 1)
#define WM_INDEX_DONE     (WM_APP + 2)
#define IDC_EDIT 101
#define IDC_LIST 102
#define IDC_OPEN   103
#define IDC_REVEAL 104
#define IDC_COPY   105
#define IDC_CLEAR  106
#define IDT_SEARCH 1
#define IDT_COPIED 2

static std::wstring Lower(const std::wstring& s) {
    std::wstring r = s;
    for (auto& c : r) c = (wchar_t)towlower(c);
    return r;
}

static bool IndexViaMFT(Drive& d) {
    wchar_t path[] = L"\\\\.\\X:";
    path[4] = d.letter;
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    std::vector<BYTE> buf(1 << 20);
    MFT_ENUM_DATA_V0 med = {};
    med.StartFileReferenceNumber = 0;
    med.LowUsn = 0;
    med.HighUsn = MAXLONGLONG;

    d.e.reserve(1 << 18);
    DWORD br = 0;
    while (DeviceIoControl(h, FSCTL_ENUM_USN_DATA, &med, sizeof(med),
                           buf.data(), (DWORD)buf.size(), &br, nullptr)) {
        if (br <= sizeof(DWORDLONG)) break;
        med.StartFileReferenceNumber = *(DWORDLONG*)buf.data();
        BYTE* p = buf.data() + sizeof(DWORDLONG);
        DWORD rem = br - sizeof(DWORDLONG);
        while (rem >= sizeof(USN_RECORD)) {
            USN_RECORD* r = (USN_RECORD*)p;
            if (r->RecordLength == 0 || r->RecordLength > rem) break;
            if (r->MajorVersion == 2) {
                Entry en;
                en.id = r->FileReferenceNumber;
                en.parent = r->ParentFileReferenceNumber;
                en.name.assign((wchar_t*)((BYTE*)r + r->FileNameOffset), r->FileNameLength / 2);
                en.low = Lower(en.name);
                en.dir = (r->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                d.map[en.id] = (uint32_t)d.e.size();
                d.e.push_back(std::move(en));
                if ((d.e.size() & 0x3FFF) == 0)
                    PostMessageW(g_main, WM_INDEX_PROGRESS, g_total + d.e.size(), 0);
            }
            rem -= r->RecordLength;
            p += r->RecordLength;
        }
    }
    CloseHandle(h);
    return !d.e.empty();
}

static void IndexViaScan(Drive& d) {
    d.e.clear();
    d.map.clear();
    uint64_t counter = 1;
    struct Item { std::wstring path; uint64_t id; };
    std::vector<Item> stack;
    stack.push_back({ std::wstring(1, d.letter) + L":", 0 });

    while (!stack.empty()) {
        Item cur = std::move(stack.back());
        stack.pop_back();
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileExW((cur.path + L"\\*").c_str(), FindExInfoBasic, &fd,
                                    FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (fd.cFileName[0] == L'.' &&
                (fd.cFileName[1] == 0 || (fd.cFileName[1] == L'.' && fd.cFileName[2] == 0)))
                continue;
            Entry en;
            en.id = ++counter;
            en.parent = cur.id;
            en.name = fd.cFileName;
            en.low = Lower(en.name);
            en.dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            if (en.dir && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
                stack.push_back({ cur.path + L"\\" + en.name, en.id });
            d.map[en.id] = (uint32_t)d.e.size();
            d.e.push_back(std::move(en));
            if ((d.e.size() & 0x3FFF) == 0)
                PostMessageW(g_main, WM_INDEX_PROGRESS, g_total + d.e.size(), 0);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
}

static void IndexThread() {
    DWORD mask = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if (!(mask & (1u << i))) continue;
        wchar_t root[] = { (wchar_t)(L'A' + i), L':', L'\\', 0 };
        if (GetDriveTypeW(root) != DRIVE_FIXED) continue;

        auto d = std::make_unique<Drive>();
        d->letter = root[0];

        wchar_t fsName[32] = {};
        GetVolumeInformationW(root, nullptr, 0, nullptr, nullptr, nullptr, fsName, 32);
        bool ok = false;
        if (_wcsicmp(fsName, L"NTFS") == 0) ok = IndexViaMFT(*d);
        if (!ok) IndexViaScan(*d);

        size_t n = d->e.size();
        {
            std::lock_guard<std::mutex> lk(g_mtx);
            g_drives.push_back(std::move(d));
        }
        g_total += n;
        PostMessageW(g_main, WM_INDEX_PROGRESS, g_total.load(), 0);
    }
    g_indexing = false;
    PostMessageW(g_main, WM_INDEX_DONE, g_total.load(), 0);
}

static bool Wild(const wchar_t* p, const wchar_t* s) {
    const wchar_t *star = nullptr, *ss = s;
    while (*s) {
        if (*p == L'?' || *p == *s) { ++p; ++s; }
        else if (*p == L'*') { star = p++; ss = s; }
        else if (star) { p = star + 1; s = ++ss; }
        else return false;
    }
    while (*p == L'*') ++p;
    return *p == 0;
}

struct Token { std::wstring t; bool wild = false; };

static std::vector<Token> ParseQuery(const std::wstring& q) {
    std::vector<Token> out;
    size_t i = 0;
    while (i < q.size()) {
        while (i < q.size() && q[i] == L' ') ++i;
        size_t j = i;
        while (j < q.size() && q[j] != L' ') ++j;
        if (j > i) {
            Token t;
            t.t = Lower(q.substr(i, j - i));
            t.wild = t.t.find_first_of(L"*?") != std::wstring::npos;
            out.push_back(std::move(t));
        }
        i = j;
    }
    return out;
}

static std::wstring FullPath(const Drive& d, uint32_t idx) {
    std::vector<const std::wstring*> parts;
    uint32_t cur = idx;
    for (int guard = 0; guard < 512; ++guard) {
        const Entry& e = d.e[cur];
        parts.push_back(&e.name);
        auto it = d.map.find(e.parent);
        if (it == d.map.end() || it->second == cur) break;
        cur = it->second;
    }
    std::wstring p(1, d.letter);
    p += L':';
    for (auto it = parts.rbegin(); it != parts.rend(); ++it) { p += L'\\'; p += **it; }
    return p;
}

static void DoSearch() {
    wchar_t buf[1024];
    GetWindowTextW(g_edit, buf, 1024);
    auto toks = ParseQuery(buf);

    g_hits.clear();
    if (!toks.empty()) {
        const size_t kMax = 500000;
        std::lock_guard<std::mutex> lk(g_mtx);
        for (uint32_t di = 0; di < g_drives.size() && g_hits.size() < kMax; ++di) {
            const Drive& d = *g_drives[di];
            for (uint32_t i = 0; i < d.e.size(); ++i) {
                const std::wstring& n = d.e[i].low;
                bool ok = true;
                for (auto& t : toks) {
                    if (t.wild ? !Wild(t.t.c_str(), n.c_str())
                               : n.find(t.t) == std::wstring::npos) { ok = false; break; }
                }
                if (ok) {
                    g_hits.push_back({ di, i });
                    if (g_hits.size() >= kMax) break;
                }
            }
        }
    }
    ListView_SetItemCountEx(g_list, (int)g_hits.size(), LVSICF_NOINVALIDATEALL);
    InvalidateRect(g_list, nullptr, TRUE);

    wchar_t st[200];
    swprintf(st, 200, L"  Найдено: %zu   |   В индексе: %zu%s", g_hits.size(),
             g_total.load(), g_indexing ? L"   (идёт индексация...)" : L"");
    SetWindowTextW(g_status, st);
}

// ---------------------------------------------------------------------------
// Оформление
// ---------------------------------------------------------------------------

static const COLORREF kBg          = RGB(0xF7, 0xF8, 0xFA);
static const COLORREF kField       = RGB(0xFF, 0xFF, 0xFF);
static const COLORREF kBorder      = RGB(0xD5, 0xD9, 0xE0);
static const COLORREF kText        = RGB(0x1B, 0x1F, 0x27);
static const COLORREF kMuted       = RGB(0x6B, 0x72, 0x80);
static const COLORREF kAccent      = RGB(0x25, 0x63, 0xEB);
static const COLORREF kAccentHover = RGB(0x1D, 0x4E, 0xD8);
static const COLORREF kAccentDown  = RGB(0x1E, 0x40, 0xAF);

static const wchar_t* const kCopyText = L"Копировать путь";
static const wchar_t* const kCopiedText = L"Скопировано";

// Значки из системного шрифта Segoe Fluent Icons / Segoe MDL2 Assets.
#define ICON_SEARCH L"\xE721"
#define ICON_OPEN   L"\xE8E5"
#define ICON_FOLDER L"\xE838"
#define ICON_COPY   L"\xE8C8"
#define ICON_CHECK  L"\xE73E"
#define ICON_CLEAR  L"\xE894"

struct Button {
    int id;
    const wchar_t* icon;
    const wchar_t* text;
    bool primary;
    bool iconOnly;
    HWND hwnd;
    bool hover;
};

enum { BTN_OPEN, BTN_REVEAL, BTN_COPY, BTN_CLEAR, BTN_COUNT };
static Button g_btn[BTN_COUNT] = {
    { IDC_OPEN,   ICON_OPEN,   L"Открыть",          true,  false, nullptr, false },
    { IDC_REVEAL, ICON_FOLDER, L"Показать в папке", false, false, nullptr, false },
    { IDC_COPY,   ICON_COPY,   kCopyText,           false, false, nullptr, false },
    { IDC_CLEAR,  ICON_CLEAR,  L"Очистить",         false, true,  nullptr, false },
};

static int g_dpi = 96;
static HFONT g_font, g_iconFont;
static HBRUSH g_bgBrush, g_fieldBrush;
static RECT g_field;          // рамка поля поиска
static bool g_kbNav = false;  // рамку фокуса показываем только при работе с клавиатуры

static int Px(int v) { return MulDiv(v, g_dpi, 96); }

static Gdiplus::Color Gp(COLORREF c) {
    return Gdiplus::Color(255, GetRValue(c), GetGValue(c), GetBValue(c));
}

static void DrawRound(HDC dc, const RECT& rc, int radius, COLORREF fill, COLORREF border, int borderW) {
    Gdiplus::Graphics g(dc);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    const float half = borderW / 2.0f;
    const float x = rc.left + half, y = rc.top + half;
    const float w = rc.right - rc.left - borderW - 0.5f;
    const float h = rc.bottom - rc.top - borderW - 0.5f;
    const float d = radius * 2.0f;
    Gdiplus::GraphicsPath path;
    path.AddArc(x, y, d, d, 180, 90);
    path.AddArc(x + w - d, y, d, d, 270, 90);
    path.AddArc(x + w - d, y + h - d, d, d, 0, 90);
    path.AddArc(x, y + h - d, d, d, 90, 90);
    path.CloseFigure();
    Gdiplus::SolidBrush brush(Gp(fill));
    g.FillPath(&brush, &path);
    Gdiplus::Pen pen(Gp(border), (float)borderW);
    g.DrawPath(&pen, &path);
}

static bool FontExists(const wchar_t* face) {
    HDC dc = GetDC(nullptr);
    HFONT f = CreateFontW(-16, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, 0, 0, face);
    HGDIOBJ old = SelectObject(dc, f);
    wchar_t got[LF_FACESIZE] = {};
    GetTextFaceW(dc, LF_FACESIZE, got);
    SelectObject(dc, old);
    DeleteObject(f);
    ReleaseDC(nullptr, dc);
    return _wcsicmp(got, face) == 0;
}

static void ApplyFonts() {
    HFONT oldFont = g_font, oldIcon = g_iconFont;
    g_font = CreateFontW(-Px(14), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0,
                         CLEARTYPE_QUALITY, 0, L"Segoe UI");
    g_iconFont = CreateFontW(-Px(16), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0,
                             ANTIALIASED_QUALITY, 0,
                             FontExists(L"Segoe Fluent Icons") ? L"Segoe Fluent Icons"
                                                               : L"Segoe MDL2 Assets");
    for (HWND w : { g_edit, g_list, g_status }) SendMessageW(w, WM_SETFONT, (WPARAM)g_font, TRUE);
    if (oldFont) DeleteObject(oldFont);
    if (oldIcon) DeleteObject(oldIcon);

    // Пустой список картинок нужной высоты делает строки таблицы просторнее.
    HIMAGELIST il = ImageList_Create(1, Px(28), ILC_COLOR32, 1, 1);
    HIMAGELIST oldIl = ListView_SetImageList(g_list, il, LVSIL_SMALL);
    if (oldIl) ImageList_Destroy(oldIl);
}

static int TextWidth(const wchar_t* s) {
    HDC dc = GetDC(g_main);
    HGDIOBJ old = SelectObject(dc, g_font);
    SIZE sz = {};
    GetTextExtentPoint32W(dc, s, lstrlenW(s), &sz);
    SelectObject(dc, old);
    ReleaseDC(g_main, dc);
    return sz.cx;
}

static void DrawButton(const DRAWITEMSTRUCT* dis, const Button& b) {
    const bool disabled = (dis->itemState & ODS_DISABLED) != 0;
    const bool down = (dis->itemState & ODS_SELECTED) != 0;
    const bool focus = (dis->itemState & ODS_FOCUS) != 0 && g_kbNav;
    const COLORREF back = b.iconOnly ? kField : kBg;

    COLORREF fill, border, text;
    if (disabled) {
        fill = RGB(0xEE, 0xF0, 0xF3); border = RGB(0xE3, 0xE6, 0xEB); text = RGB(0x9A, 0xA1, 0xAD);
    } else if (b.primary) {
        fill = down ? kAccentDown : b.hover ? kAccentHover : kAccent;
        border = fill;
        text = RGB(255, 255, 255);
    } else {
        fill = down ? RGB(0xDF, 0xE4, 0xEC) : b.hover ? RGB(0xEC, 0xEF, 0xF4) : kField;
        border = b.iconOnly ? fill : kBorder;
        text = b.iconOnly ? kMuted : kText;
    }

    RECT rc = dis->rcItem;
    HDC dc = CreateCompatibleDC(dis->hDC);
    HBITMAP bmp = CreateCompatibleBitmap(dis->hDC, rc.right, rc.bottom);
    HGDIOBJ oldBmp = SelectObject(dc, bmp);

    SetDCBrushColor(dc, back);
    FillRect(dc, &rc, (HBRUSH)GetStockObject(DC_BRUSH));
    if (focus) DrawRound(dc, rc, Px(8), fill, b.primary ? kText : kAccent, Px(2));
    else       DrawRound(dc, rc, Px(8), fill, border, Px(1));

    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, text);
    HGDIOBJ oldFont = SelectObject(dc, g_iconFont);
    const UINT fmt = DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX;
    if (b.iconOnly) {
        DrawTextW(dc, b.icon, -1, &rc, fmt | DT_CENTER);
    } else {
        const int iconW = Px(16), gap = Px(8);
        RECT r = rc;
        r.left = (rc.right - iconW - gap - TextWidth(b.text)) / 2;
        DrawTextW(dc, b.icon, -1, &r, fmt | DT_NOCLIP);
        r.left += iconW + gap;
        SelectObject(dc, g_font);
        DrawTextW(dc, b.text, -1, &r, fmt | DT_NOCLIP);
    }
    SelectObject(dc, oldFont);

    BitBlt(dis->hDC, 0, 0, rc.right, rc.bottom, dc, 0, 0, SRCCOPY);
    SelectObject(dc, oldBmp);
    DeleteObject(bmp);
    DeleteDC(dc);
}

static LRESULT CALLBACK ButtonProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                   UINT_PTR, DWORD_PTR ref) {
    Button& b = *(Button*)ref;
    switch (msg) {
    case WM_MOUSEMOVE:
        if (!b.hover) {
            b.hover = true;
            TRACKMOUSEEVENT t = { sizeof(t), TME_LEAVE, hwnd, 0 };
            TrackMouseEvent(&t);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        break;
    case WM_MOUSELEAVE:
        b.hover = false;
        InvalidateRect(hwnd, nullptr, FALSE);
        break;
    case WM_ERASEBKGND:
        return 1;
    case WM_KEYDOWN:
        if (wp == VK_RETURN) { SendMessageW(hwnd, BM_CLICK, 0, 0); return 0; }
        break;
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

static void PaintMain(HWND hwnd) {
    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(hwnd, &ps);
    RECT rc;
    GetClientRect(hwnd, &rc);
    if (rc.right > 0 && rc.bottom > 0) {
        HDC dc = CreateCompatibleDC(hdc);
        HBITMAP bmp = CreateCompatibleBitmap(hdc, rc.right, rc.bottom);
        HGDIOBJ oldBmp = SelectObject(dc, bmp);
        FillRect(dc, &rc, g_bgBrush);

        const bool focus = GetFocus() == g_edit;
        DrawRound(dc, g_field, Px(8), kField, focus ? kAccent : kBorder, focus ? Px(2) : Px(1));

        RECT r = g_field;
        r.left += Px(12);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, focus ? kAccent : kMuted);
        HGDIOBJ oldFont = SelectObject(dc, g_iconFont);
        DrawTextW(dc, ICON_SEARCH, -1, &r, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
        SelectObject(dc, oldFont);

        BitBlt(hdc, 0, 0, rc.right, rc.bottom, dc, 0, 0, SRCCOPY);
        SelectObject(dc, oldBmp);
        DeleteObject(bmp);
        DeleteDC(dc);
    }
    EndPaint(hwnd, &ps);
}

static void Layout(int w, int h) {
    const int pad = Px(12), fieldH = Px(40), btnH = Px(36), gap = Px(8), statH = Px(30);

    g_field = { pad, pad, w - pad, pad + fieldH };
    const int clearSz = Px(28), editH = Px(22);
    const int clearX = g_field.right - clearSz - Px(6);
    const int editX = g_field.left + Px(40);
    MoveWindow(g_btn[BTN_CLEAR].hwnd, clearX, pad + (fieldH - clearSz) / 2, clearSz, clearSz, TRUE);
    MoveWindow(g_edit, editX, pad + (fieldH - editH) / 2, clearX - Px(6) - editX, editH, TRUE);

    int x = pad;
    int y = g_field.bottom + gap;
    for (int i = BTN_OPEN; i <= BTN_COPY; ++i) {
        // Ширина кнопки копирования не меняется, когда на ней появляется «Скопировано».
        int tw = TextWidth(i == BTN_COPY ? kCopyText : g_btn[i].text);
        int bw = tw + Px(16 + 8 + 2 * 14);
        MoveWindow(g_btn[i].hwnd, x, y, bw, btnH, TRUE);
        x += bw + gap;
    }

    y += btnH + pad;
    MoveWindow(g_list, 0, y, w, h - y - statH, TRUE);
    MoveWindow(g_status, Px(6), h - statH, w - Px(6), statH, TRUE);
}

// Кнопки действий доступны, только когда в списке выбран файл.
static void UpdateButtons() {
    const BOOL sel = ListView_GetNextItem(g_list, -1, LVNI_SELECTED) >= 0;
    for (int i = BTN_OPEN; i <= BTN_COPY; ++i) {
        HWND b = g_btn[i].hwnd;
        if ((IsWindowEnabled(b) != FALSE) == (sel != FALSE)) continue;
        if (!sel && GetFocus() == b) SetFocus(g_edit);
        EnableWindow(b, sel);
    }
}

static bool SelectedPath(std::wstring& p) {
    int sel = ListView_GetNextItem(g_list, -1, LVNI_SELECTED);
    if (sel < 0 || sel >= (int)g_hits.size()) return false;
    std::lock_guard<std::mutex> lk(g_mtx);
    p = FullPath(*g_drives[g_hits[sel].drive], g_hits[sel].idx);
    return true;
}

static void RevealSelected() {
    std::wstring p;
    if (!SelectedPath(p)) return;
    std::wstring args = L"/select,\"" + p + L"\"";
    ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOW);
}

// Открываем через проводник: FindAll работает от администратора,
// и прямой запуск передал бы эти права найденному файлу.
static void OpenSelected() {
    std::wstring p;
    if (!SelectedPath(p)) return;
    std::wstring args = L"\"" + p + L"\"";
    ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOW);
}

static void SetCopyLabel(bool copied) {
    Button& b = g_btn[BTN_COPY];
    b.icon = copied ? ICON_CHECK : ICON_COPY;
    b.text = copied ? kCopiedText : kCopyText;
    SetWindowTextW(b.hwnd, b.text);
    InvalidateRect(b.hwnd, nullptr, FALSE);
}

static void CopySelected() {
    std::wstring p;
    if (!SelectedPath(p) || !OpenClipboard(g_main)) return;
    bool ok = false;
    const size_t bytes = (p.size() + 1) * sizeof(wchar_t);
    if (HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes)) {
        if (void* dst = GlobalLock(mem)) {
            memcpy(dst, p.c_str(), bytes);
            GlobalUnlock(mem);
            EmptyClipboard();
            ok = SetClipboardData(CF_UNICODETEXT, mem) != nullptr;
        }
        if (!ok) GlobalFree(mem);
    }
    CloseClipboard();
    if (ok) {
        SetCopyLabel(true);
        SetTimer(g_main, IDT_COPIED, 1500, nullptr);
    }
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        g_main = hwnd;
        g_dpi = (int)GetDpiForWindow(hwnd);
        g_bgBrush = CreateSolidBrush(kBg);
        g_fieldBrush = CreateSolidBrush(kField);

        g_edit = CreateWindowExW(0, L"EDIT", L"",
                                 WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                                 0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)IDC_EDIT, nullptr, nullptr);
        SendMessageW(g_edit, EM_SETCUEBANNER, TRUE,
                     (LPARAM)L"Введите имя или часть имени (поддерживаются * и ?)");
        for (Button& b : g_btn) {
            // «Очистить» появляется вместе с текстом, остальные — после выбора файла.
            DWORD style = WS_CHILD | WS_TABSTOP | BS_OWNERDRAW |
                          (b.iconOnly ? 0 : WS_VISIBLE | WS_DISABLED);
            b.hwnd = CreateWindowExW(0, L"BUTTON", b.text, style, 0, 0, 0, 0, hwnd,
                                     (HMENU)(INT_PTR)b.id, nullptr, nullptr);
            SetWindowSubclass(b.hwnd, ButtonProc, 1, (DWORD_PTR)&b);
        }
        g_list = CreateWindowExW(0, WC_LISTVIEWW, L"",
                                 WS_CHILD | WS_VISIBLE | WS_TABSTOP | LVS_REPORT | LVS_OWNERDATA |
                                 LVS_SINGLESEL | LVS_SHOWSELALWAYS,
                                 0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)IDC_LIST, nullptr, nullptr);
        ListView_SetExtendedListViewStyle(g_list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
        ListView_SetTextColor(g_list, kText);
        SetWindowTheme(g_list, L"Explorer", nullptr);
        g_status = CreateWindowExW(0, L"STATIC", L"  Индексация...",
                                   WS_CHILD | WS_VISIBLE | SS_CENTERIMAGE,
                                   0, 0, 0, 0, hwnd, nullptr, nullptr, nullptr);
        ApplyFonts();

        LVCOLUMNW c = {};
        c.mask = LVCF_TEXT | LVCF_WIDTH;
        c.pszText = (LPWSTR)L"Имя";   c.cx = Px(320); ListView_InsertColumn(g_list, 0, &c);
        c.pszText = (LPWSTR)L"Путь";  c.cx = Px(700); ListView_InsertColumn(g_list, 1, &c);

        std::thread(IndexThread).detach();
        SetFocus(g_edit);
        return 0;
    }
    case WM_SIZE:
        if (wp != SIZE_MINIMIZED) Layout(LOWORD(lp), HIWORD(lp));
        return 0;
    case WM_GETMINMAXINFO:
        ((MINMAXINFO*)lp)->ptMinTrackSize = { Px(560), Px(360) };
        return 0;
    case WM_DPICHANGED: {
        const int oldDpi = g_dpi;
        g_dpi = HIWORD(wp);
        ApplyFonts();
        for (int i = 0; i < 2; ++i)
            ListView_SetColumnWidth(g_list, i, MulDiv(ListView_GetColumnWidth(g_list, i), g_dpi, oldDpi));
        const RECT* r = (const RECT*)lp;
        SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        PaintMain(hwnd);
        return 0;
    case WM_DRAWITEM:
        for (const Button& b : g_btn)
            if (b.id == (int)wp) { DrawButton((const DRAWITEMSTRUCT*)lp, b); return TRUE; }
        break;
    case WM_CTLCOLOREDIT:
        SetTextColor((HDC)wp, kText);
        SetBkColor((HDC)wp, kField);
        return (LRESULT)g_fieldBrush;
    case WM_CTLCOLORSTATIC:
        SetTextColor((HDC)wp, kMuted);
        SetBkColor((HDC)wp, kBg);
        return (LRESULT)g_bgBrush;
    case WM_LBUTTONDOWN: {
        // Щелчок по рамке или значку лупы тоже ставит курсор в поле.
        POINT pt = { (short)LOWORD(lp), (short)HIWORD(lp) };
        if (PtInRect(&g_field, pt)) SetFocus(g_edit);
        return 0;
    }
    case WM_SETFOCUS:
        SetFocus(g_edit);
        return 0;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDC_EDIT:
            if (HIWORD(wp) == EN_CHANGE) {
                ShowWindow(g_btn[BTN_CLEAR].hwnd, GetWindowTextLengthW(g_edit) ? SW_SHOWNA : SW_HIDE);
                SetTimer(hwnd, IDT_SEARCH, 120, nullptr);
            } else if (HIWORD(wp) == EN_SETFOCUS || HIWORD(wp) == EN_KILLFOCUS) {
                InvalidateRect(hwnd, &g_field, FALSE);
            }
            break;
        case IDC_OPEN:   if (HIWORD(wp) == BN_CLICKED) OpenSelected();   break;
        case IDC_REVEAL: if (HIWORD(wp) == BN_CLICKED) RevealSelected(); break;
        case IDC_COPY:   if (HIWORD(wp) == BN_CLICKED) CopySelected();   break;
        case IDC_CLEAR:
            if (HIWORD(wp) == BN_CLICKED) { SetFocus(g_edit); SetWindowTextW(g_edit, L""); }
            break;
        }
        return 0;
    case WM_TIMER:
        if (wp == IDT_SEARCH) {
            KillTimer(hwnd, IDT_SEARCH);
            // Иначе выделение осталось бы на том же номере строки, но уже на другом файле.
            ListView_SetItemState(g_list, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
            DoSearch();
            UpdateButtons();
        } else if (wp == IDT_COPIED) {
            KillTimer(hwnd, IDT_COPIED);
            SetCopyLabel(false);
        }
        return 0;
    case WM_INDEX_PROGRESS: {
        wchar_t st[100];
        swprintf(st, 100, L"  Индексация... файлов: %zu", (size_t)wp);
        SetWindowTextW(g_status, st);
        return 0;
    }
    case WM_INDEX_DONE:
        DoSearch();
        return 0;
    case WM_NOTIFY: {
        NMHDR* nh = (NMHDR*)lp;
        if (nh->hwndFrom != g_list) break;
        if (nh->code == LVN_GETDISPINFOW) {
            NMLVDISPINFOW* di = (NMLVDISPINFOW*)lp;
            if (!(di->item.mask & LVIF_TEXT)) return 0;
            int i = di->item.iItem;
            if (i < 0 || i >= (int)g_hits.size()) return 0;
            static std::wstring tmp;
            std::lock_guard<std::mutex> lk(g_mtx);
            const Hit& hit = g_hits[i];
            if (hit.drive >= g_drives.size() || hit.idx >= g_drives[hit.drive]->e.size()) return 0;
            const Drive& d = *g_drives[hit.drive];
            if (di->item.iSubItem == 0) {
                tmp = d.e[hit.idx].name;
            } else {
                tmp = FullPath(d, hit.idx);
                size_t pos = tmp.find_last_of(L'\\');
                if (pos != std::wstring::npos) tmp.resize(pos);
                if (tmp.size() == 2) tmp += L'\\';
            }
            di->item.pszText = (LPWSTR)tmp.c_str();
            return 0;
        }
        if (nh->code == LVN_ITEMCHANGED || nh->code == LVN_ODSTATECHANGED) { UpdateButtons(); return 0; }
        if (nh->code == NM_DBLCLK) { RevealSelected(); return 0; }
        if (nh->code == LVN_KEYDOWN) {
            if (((NMLVKEYDOWN*)lp)->wVKey == VK_RETURN) RevealSelected();
            return 0;
        }
        break;
    }
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI wWinMain(_In_ HINSTANCE hInst, _In_opt_ HINSTANCE, _In_ PWSTR, _In_ int nShow) {
    // Чёткая картинка на экранах с масштабом 125–200 %.
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_LISTVIEW_CLASSES };
    InitCommonControlsEx(&icc);

    ULONG_PTR gdip = 0;
    Gdiplus::GdiplusStartupInput gdipIn;
    Gdiplus::GdiplusStartup(&gdip, &gdipIn, nullptr);

    WNDCLASSW wc = {};
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = L"FindAllWnd";
    RegisterClassW(&wc);

    const int dpi = (int)GetDpiForSystem();
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"FindAll — поиск файлов",
                                WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT,
                                MulDiv(1100, dpi, 96), MulDiv(650, dpi, 96),
                                nullptr, nullptr, hInst, nullptr);
    ShowWindow(hwnd, nShow);
    UpdateWindow(hwnd);

    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        if (m.message == WM_LBUTTONDOWN) g_kbNav = false;
        if (m.message == WM_KEYDOWN && m.wParam == VK_TAB) {
            g_kbNav = true;
            if (HWND next = GetNextDlgTabItem(hwnd, GetFocus(), GetKeyState(VK_SHIFT) < 0))
                SetFocus(next);
            continue;
        }
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    Gdiplus::GdiplusShutdown(gdip);
    return 0;
}
