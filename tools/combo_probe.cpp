// combo_probe.cpp -- what a combobox dropdown really looks like in a dark window.
//
// The Size / Scaling / Refresh fields in the tray window are comboboxes. Their closed field comes out
// dark with the uxtheme app mode the window already asks for, but the list that drops down is a window
// of its own (class ComboLBox) that is created when the user opens it - after the per-window dark
// opt-in has run - so the opt-in may never have reached it. This window puts a plain themed combobox
// next to an owner-drawn one, opens both lists and writes a BMP of every piece so the pixel audit can
// say which of the two is actually dark. It changes no display and talks to no driver.
//
//   out\combo_a_closed.bmp  closed field of the plain themed combobox
//   out\combo_a_list.bmp    its list as it comes
//   out\combo_a_fixed.bmp   the same list after the dark opt-in is applied to the list window
//   out\combo_b_closed.bmp  closed field of the CBS_OWNERDRAWFIXED combobox
//   out\combo_b_list.bmp    its list
//
// build: build\build-probes.ps1, run: out\combo_probe.exe (it closes itself after ~2 s).
// Off-screen by default. The list capture needs --onscreen (PrintWindow answers a ComboLBox with
// a black bitmap), and that is the only case where this window should appear on the desktop.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <uxtheme.h>
#include <stdio.h>
#include <string.h>

static int gFail = 0;
// Run with --onscreen when a person is present: the dropdown list is a popup of its own and
// PrintWindow answers it with a black bitmap, so a real capture has to come off the desktop.
static bool gOnScreen = false;

// The same undocumented uxtheme entry points the tray window uses (see app\lkui.cpp).
static FARPROC UxOrdinal(int number)
{
    static HMODULE ux = nullptr;
    if (ux == nullptr) { ux = LoadLibraryW(L"uxtheme.dll"); }
    if (ux == nullptr) { return nullptr; }
    return GetProcAddress(ux, MAKEINTRESOURCEA(number));
}

static bool AllowDark(HWND h, bool on)
{
    typedef bool(WINAPI* Allow_t)(HWND, bool);
    Allow_t allow = (Allow_t)UxOrdinal(133);
    if (allow == nullptr) { return false; }
    return allow(h, on) ? true : false;
}

// ---------------------------------------------------------------- captures

static void WriteBmp(const char* path, int w, int h, const unsigned char* bgr)
{
    int row = ((w * 3 + 3) / 4) * 4;
    BITMAPFILEHEADER fh = {};
    fh.bfType = 0x4D42;                       // 'BM'
    fh.bfOffBits = 54;
    fh.bfSize = (DWORD)(54 + row * h);
    BITMAPINFOHEADER bh = {};
    bh.biSize = 40;
    bh.biWidth = w;
    bh.biHeight = h;                          // positive = bottom-up, as BMP wants it
    bh.biPlanes = 1;
    bh.biBitCount = 24;
    FILE* f = fopen(path, "wb");
    if (f == nullptr) { printf("cannot write %s\n", path); gFail++; return; }
    fwrite(&fh, sizeof(fh), 1, f);
    fwrite(&bh, sizeof(bh), 1, f);
    unsigned char* line = new unsigned char[row];
    for (int y = h - 1; y >= 0; y--)
    {
        memcpy(line, bgr + (size_t)y * w * 3, (size_t)w * 3);
        if (row > w * 3) { memset(line + w * 3, 0, row - w * 3); }
        fwrite(line, row, 1, f);
    }
    delete[] line;
    fclose(f);
    printf("wrote %s (%dx%d)\n", path, w, h);
}

// fromScreen takes the bits off the desktop instead of asking the window: the dropdown list is a popup
// that PrintWindow has been known to answer with an empty bitmap.
static void Capture(HWND h, const char* path, bool fromScreen)
{
    RECT r;
    GetWindowRect(h, &r);
    int w = r.right - r.left, hh = r.bottom - r.top;
    if (w <= 0 || hh <= 0) { printf("skip %s: %dx%d\n", path, w, hh); gFail++; return; }
    HDC src = GetDC(fromScreen ? nullptr : h);
    HDC mem = CreateCompatibleDC(src);
    HBITMAP bmp = CreateCompatibleBitmap(src, w, hh);
    HGDIOBJ old = SelectObject(mem, bmp);
    bool ok;
    if (fromScreen)
    {
        ok = BitBlt(mem, 0, 0, w, hh, src, r.left, r.top, SRCCOPY) ? true : false;
    }
    else
    {
        ok = PrintWindow(h, mem, 2 /* PW_RENDERFULLCONTENT */) ? true : false;
    }
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -hh;              // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 24;
    unsigned char* buf = new unsigned char[(size_t)w * hh * 3];
    int got = GetDIBits(mem, bmp, 0, hh, buf, &bi, BI_RGB);
    SelectObject(mem, old);
    DeleteObject(bmp);
    DeleteDC(mem);
    ReleaseDC(fromScreen ? nullptr : h, src);
    if (!ok || got == 0) { printf("capture failed %s (ok=%d got=%d)\n", path, (int)ok, got); gFail++; delete[] buf; return; }
    // An all-black capture is how a PrintWindow of a popup window presents itself. Saying so beats
    // handing the pixel audit a black square to read as "the list is dark".
    bool allBlack = true;
    for (int i = 0; i < w * hh * 3 && allBlack; i++) { if (buf[i] != 0) { allBlack = false; } }
    if (allBlack)
    {
        printf("capture of %s is all black - this window class cannot be printed; re-run with --onscreen\n", path);
        gFail++;
    }
    WriteBmp(path, w, hh, buf);
    delete[] buf;
}

// Every ComboLBox the thread has open, in creation order.
struct PopupFind { HWND found[8]; int n; };
static BOOL CALLBACK PopupEnum(HWND h, LPARAM lp)
{
    PopupFind* pf = (PopupFind*)lp;
    wchar_t cls[64] = {};
    GetClassNameW(h, cls, 64);
    if (wcscmp(cls, L"ComboLBox") == 0 && pf->n < 8) { pf->found[pf->n++] = h; }
    return TRUE;
}

static int CountPopups(void)
{
    PopupFind pf = {};
    EnumThreadWindows(GetCurrentThreadId(), PopupEnum, (LPARAM)&pf);
    return pf.n;
}

static void ForEachPopup(void (*act)(HWND, int, void*), void* ctx)
{
    PopupFind pf = {};
    EnumThreadWindows(GetCurrentThreadId(), PopupEnum, (LPARAM)&pf);
    for (int i = 0; i < pf.n; i++) { act(pf.found[i], i, ctx); }
}

static void DumpPopup(HWND h, int i, void* ctx)
{
    // The window is parked off-screen, so the screen holds nothing to copy: ask the popup itself.
    Capture(h, (const char*)ctx, gOnScreen);
}

static void DarkenPopup(HWND h, int i, void* ctx)
{
    AllowDark(h, true);
    SetWindowTheme(h, L"", L"DarkMode_Explorer");
    RedrawWindow(h, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_UPDATENOW);
}

// ---------------------------------------------------------------- window

#define ID_A 101
#define ID_B 102

static HBRUSH gBg = nullptr;
static HBRUSH gField = nullptr;
static COLORREF gInk = RGB(238, 238, 238);
static COLORREF gFieldBg = RGB(32, 32, 32);
static COLORREF gAccent = RGB(0, 120, 215);
static HBRUSH gAccentBrush = nullptr;

static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m)
    {
    case WM_ERASEBKGND:
    {
        RECT cl;
        GetClientRect(h, &cl);
        FillRect((HDC)w, &cl, gBg);
        return 1;
    }
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORLISTBOX:
    case WM_CTLCOLOREDIT:
    {
        HDC dc = (HDC)w;
        SetTextColor(dc, gInk);
        SetBkColor(dc, gFieldBg);
        return (LRESULT)gField;
    }
    case WM_DRAWITEM:
    {
        const DRAWITEMSTRUCT* di = (const DRAWITEMSTRUCT*)l;
        if (di->CtlType != ODT_COMBOBOX) { return FALSE; }
        HDC dc = di->hDC;
        RECT r = di->rcItem;
        bool sel = (di->itemState & ODS_SELECTED) != 0;
        FillRect(dc, &r, sel ? gAccentBrush : gField);
        wchar_t text[128] = {};
        int id = di->itemID < 0 ? (int)SendMessageW(di->hwndItem, CB_GETCURSEL, 0, 0) : di->itemID;
        int n = (int)SendMessageW(di->hwndItem, CB_GETLBTEXT, id, (LPARAM)text);
        printf("drawitem id=%d n=%d text='%ls'\n", di->itemID, n, n > 0 ? text : L"");
        if (n > 0)
        {
            SetTextColor(dc, gInk);
            SetBkMode(dc, TRANSPARENT);
            RECT t = r;
            t.left += 8;
            DrawTextW(dc, text, -1, &t, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
        }
        return TRUE;
    }
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

int main(int argc, char** argv)
{
    for (int i = 1; i < argc; i++) { if (strcmp(argv[i], "--onscreen") == 0) { gOnScreen = true; } }
    HINSTANCE inst = GetModuleHandleW(nullptr);
    typedef int(WINAPI* SetPreferredAppMode_t)(int);
    typedef void(WINAPI* Refresh_t)(void);
    SetPreferredAppMode_t setMode = (SetPreferredAppMode_t)UxOrdinal(135);
    if (setMode != nullptr) { setMode(1); }               // allow dark
    Refresh_t refresh = (Refresh_t)UxOrdinal(104);
    if (refresh != nullptr) { refresh(); }

    WNDCLASSW wc = {};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"ComboProbe";
    RegisterClassW(&wc);

    gBg = CreateSolidBrush(RGB(32, 32, 32));
    gField = CreateSolidBrush(gFieldBg);
    gAccentBrush = CreateSolidBrush(gAccent);

    // Parked off-screen unless --onscreen was given: the window exists to be measured, not to
    // appear on the user's desktop. The dropdown list can only be captured off the desktop, so
    // measuring the list itself needs somebody present to run it with --onscreen.
    const int wx = gOnScreen ? 120 : -32000;
    const int wy = gOnScreen ? 120 : -32000;
    HWND top = CreateWindowExW(0, L"ComboProbe", L"combo probe", WS_OVERLAPPEDWINDOW,
                               wx, wy, 520, 420, nullptr, nullptr, inst, nullptr);
    AllowDark(top, true);
    typedef bool(WINAPI* AllowFallback_t)(HWND, bool);
    AllowFallback_t fallback = (AllowFallback_t)UxOrdinal(145);
    if (fallback != nullptr) { fallback(top, true); }

    const wchar_t* items[] = { L"1920 x 1080", L"2560 x 1440", L"3840 x 2160", L"native" };
    HFONT font = CreateFontW(-13 * 96 / 96, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                             OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                             DEFAULT_PITCH, L"Segoe UI");

    HWND a = CreateWindowExW(0, L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST,
                             20, 30, 240, 300, top, (HMENU)ID_A, inst, nullptr);
    // Exactly the recipe lkui.cpp uses: owner-drawn rows AND CBS_HASSTRINGS, so CB_GETLBTEXT answers.
    HWND b = CreateWindowExW(0, L"COMBOBOX", L"",
                             WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED |
                             CBS_HASSTRINGS | WS_VSCROLL,
                             20, 200, 240, 300, top, (HMENU)ID_B, inst, nullptr);
    {
        HMODULE u = GetModuleHandleW(L"user32.dll");
        typedef HRESULT(WINAPI* SetThemeFn)(HWND, PCWCHAR, PCWCHAR);
        SetThemeFn fn = (SetThemeFn)GetProcAddress(u, "SetWindowTheme");
        if (fn != nullptr) { fn(b, L"", L""); }
    }
    SendMessageW(a, WM_SETFONT, (WPARAM)font, TRUE);
    SendMessageW(b, WM_SETFONT, (WPARAM)font, TRUE);
    for (int i = 0; i < 4; i++)
    {
        SendMessageW(a, CB_ADDSTRING, 0, (LPARAM)items[i]);
        SendMessageW(b, CB_ADDSTRING, 0, (LPARAM)items[i]);
    }
    SendMessageW(a, CB_SETCURSEL, 1, 0);
    SendMessageW(b, CB_SETCURSEL, 1, 0);
    for (int i = 0; i < 4; i++) { SendMessageW(b, CB_SETITEMHEIGHT, i, 28); }

    ShowWindow(top, SW_SHOW);
    UpdateWindow(top);
    Sleep(400);

    Capture(a, "out\\combo_a_closed.bmp", false);
    Capture(b, "out\\combo_b_closed.bmp", false);

    SendMessageW(a, CB_SHOWDROPDOWN, TRUE, 0);
    Sleep(500);
    printf("popups open: %d\n", CountPopups());
    ForEachPopup(DumpPopup, (void*)"out\\combo_a_list.bmp");
    ForEachPopup(DarkenPopup, nullptr);
    Sleep(300);
    ForEachPopup(DumpPopup, (void*)"out\\combo_a_fixed.bmp");
    SendMessageW(a, CB_SHOWDROPDOWN, FALSE, 0);
    Sleep(200);

    SendMessageW(b, CB_SHOWDROPDOWN, TRUE, 0);
    Sleep(500);
    ForEachPopup(DumpPopup, (void*)"out\\combo_b_list.bmp");
    SendMessageW(b, CB_SHOWDROPDOWN, FALSE, 0);

    DestroyWindow(top);
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { DispatchMessageW(&msg); }
    printf("failures: %d\n", gFail);
    return gFail == 0 ? 0 : 1;
}
