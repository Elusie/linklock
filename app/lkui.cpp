// lkui.cpp -- the LinkLock window.
//
// Two pages. "LinkLock" draws the live display set the way Windows Display Settings draws it -
// one tile per display, placed in proportion to their real desktop rectangles - and lets you pick a
// display and turn its mirror on or off. "Virtual displays" is for LinkLock monitors that are not
// mirrors of anything: pick a size, pick a scaling, add one or more.
//
// Everything is drawn by hand (no dialog resources) so every size is derived from the window's
// own DPI. Since 0.2.4 the drawing goes through Direct2D and DirectWrite (the "gfx" helpers below):
// anti-aliased rounded shapes, soft shadows and smooth text, with GDI kept only as the fallback when
// Direct2D cannot start. on a 4K panel at 150 % the tiles and their labels are rendered at the panel's resolution
// rather than being resampled by the DWM. Child controls (buttons, edits, combos) are ordinary
// themed controls with a DPI-sized font, which is what keeps them looking native.

#pragma comment(linker, "/manifestdependency:\"type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

#include <windows.h>
#include <commctrl.h>
#include <windowsx.h>          // Button_GetCheck / Button_SetCheck
#include <dwmapi.h>            // DwmSetWindowAttribute: the dark title bar
#include <math.h>              // pow for the WCAG contrast arithmetic
#include <strsafe.h>
#include <wchar.h>
#include "lkui.h"
#include "version.h"             // LK_VERSION_LABEL_W: the window says which release it is
#include <d2d1.h>                // 0.2.4: shapes and text are drawn by Direct2D / DirectWrite
#include <dwrite.h>

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")

static const wchar_t* kUiClass = L"LinkLockUiWnd";

enum
{
    IDC_BTN_LINK = 100,
    IDC_BTN_UNLINK, IDC_BTN_UNLINKALL,
    IDC_CHK_AUTOSTART,
    IDC_LBL_RES, IDC_LBL_SCALE, IDC_LBL_HZ,
    IDC_COMBO_RES, IDC_COMBO_SCALE, IDC_COMBO_HZ,
    IDC_ADD_VIRT, IDC_DEL_VIRT,
};

// -------------------------------------------------------------- window state

static HWND  gUi = nullptr;
static HFONT gFont = nullptr, gFontSmall = nullptr, gFontBig = nullptr;
static int   gTab = 0;              // 0 = LinkLock, 1 = Virtual displays
static UINT  gSelId = 0;            // the display the details column talks about
static Panel gPanels[24];
static UINT  gPanelCount = 0;
static UINT  gSelMirrorId = 0;      // mirror guarding gSelId, if any
static Slot  gSlots[16];
static UINT  gSlotCount = 0;
static int   gTileHit[24];          // control-free hit list: index into gPanels per tile
static int   gTileN = 0;
static RECT  gTileRect[24];
static RECT  gCanvas = {};          // the area the tiles are drawn into
static RECT  gDetails = {};         // the right-hand column
static RECT  gOptions = {};         // the option strip under the canvas
static RECT  gTabRect[2] = {};      // the two page tabs
static RECT  gVirtRowRect[24] = {}; // the LinkLock rows on the Virtual displays page
static int   gVirtRowN = 0;
static RECT  gLblRect[3] = {};      // where the Size / Scaling / Refresh labels are drawn
static wchar_t gStatus[256] = L"";  // what the last action did, shown in the window itself
static int   gHoverTile = -1;       // tile under the pointer: it gets a ring and a hand cursor, no more
static float gTileAnim[24] = {};    // 0..1 per tile/row: how far its hover look has faded in (0.2.4)
static float gTabPos = 0.0f;        // where the tab pill stands, 0 = first tab .. 1 = second
static bool  gAnimOn = false;       // the animation timer is running
static ULONGLONG gAnimLast = 0;
static const UINT_PTR kAnimTimer = 0x4C41;
static void StartAnim(void);
static bool  gHoverTracked = false; // TrackMouseEvent is only asked once per visit to the window

// The log file is where detail lives, but the person clicking should not have to open it to know
// whether the click worked. Every action leaves one sentence here.
static void SetStatus(const wchar_t* text)
{
    lstrcpynW(gStatus, text, (int)ARRAYSIZE(gStatus));
}

// Themed common controls: without this the buttons look like Windows 2000.
static void EnsureCommonControls(void)
{
    INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_STANDARD_CLASSES | ICC_TAB_CLASSES };
    InitCommonControlsEx(&icc);
}

// Every child gets the Segoe UI font, or the dialog looks like a Windows 3.1 app.
static BOOL CALLBACK SetChildFont(HWND child, LPARAM font)
{
    SendMessageW(child, WM_SETFONT, (WPARAM)font, TRUE);
    return TRUE;
}

static int S(HWND h, int logical)
{
    // logical is a 96-dpi design unit; scale it to the dpi this window is drawn at.
    UINT dpi = GetDpiForWindow(h);
    return MulDiv(logical, (int)dpi, 96);
}

static void GfxFlushFonts(void);

static void MakeFonts(HWND h)
{
    GfxFlushFonts();      // the cached text formats are keyed on these handles, which are about to go
    if (gFont != nullptr) { DeleteObject(gFont); gFont = nullptr; }
    if (gFontSmall != nullptr) { DeleteObject(gFontSmall); gFontSmall = nullptr; }
    if (gFontBig != nullptr) { DeleteObject(gFontBig); gFontBig = nullptr; }

    LOGFONTW lf = {};
    lf.lfHeight = -MulDiv(9, (int)GetDpiForWindow(h), 72);
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = CLEARTYPE_QUALITY;
    StringCchCopyW(lf.lfFaceName, ARRAYSIZE(lf.lfFaceName), L"Segoe UI");
    gFont = CreateFontIndirectW(&lf);

    lf.lfHeight = -MulDiv(8, (int)GetDpiForWindow(h), 72);
    gFontSmall = CreateFontIndirectW(&lf);

    lf.lfHeight = -MulDiv(12, (int)GetDpiForWindow(h), 72);
    lf.lfWeight = FW_SEMIBOLD;
    gFontBig = CreateFontIndirectW(&lf);
}

// -------------------------------------------------------------- data

static void Reload(void)
{
    gPanelCount = ReadPanels(gPanels, ARRAYSIZE(gPanels));
    gSlotCount = ReadSlots(gSlots, ARRAYSIZE(gSlots));

    // The selection is the user's, so it survives everything except the display itself going away.
    // The old test keyed on "has no mirror", which silently moved the selection to the first panel
    // every time an unlinked display was clicked or a mirror was released - the tile under the
    // pointer appeared to do nothing.
    gSelMirrorId = 0;
    const Panel* sel = nullptr;
    for (UINT i = 0; i < gPanelCount; i++)
    {
        if (gPanels[i].id == gSelId) { sel = &gPanels[i]; break; }
    }
    if (sel == nullptr && gPanelCount > 0)
    {
        for (UINT i = 0; i < gPanelCount; i++)
        {
            if (!gPanels[i].linklock) { gSelId = gPanels[i].id; sel = &gPanels[i]; break; }
        }
    }
    if (sel != nullptr && !sel->linklock)
    {
        const Panel* m = MirrorHoldingRect(gPanels, gPanelCount, sel->w, sel->h, sel->x, sel->y);
        gSelMirrorId = (m != nullptr) ? m->id : 0;
    }
}

static const Panel* Selected(void)
{
    for (UINT i = 0; i < gPanelCount; i++) { if (gPanels[i].id == gSelId) { return &gPanels[i]; } }
    return nullptr;
}

static UINT CountLinklockDisplays(void)
{
    UINT n = 0;
    for (UINT i = 0; i < gPanelCount; i++) { if (gPanels[i].linklock) { n++; } }
    return n;
}

// Which LinkLock display (if any) is holding the selected panel's area. Selecting a tile must refresh
// this: it decides whether the detail text says ON or OFF and which of the two buttons is live.
// Doing it without a full Reload keeps a click instant.
static void RecomputeSelMirror(void)
{
    gSelMirrorId = 0;
    const Panel* sel = Selected();
    if (sel != nullptr && !sel->linklock)
    {
        const Panel* m = MirrorHoldingRect(gPanels, gPanelCount, sel->w, sel->h, sel->x, sel->y);
        gSelMirrorId = (m != nullptr) ? m->id : 0;
    }
}

// -------------------------------------------------------------- gfx: Direct2D / DirectWrite
//
// One DC render target is bound to whatever the window paints into (the back buffer of WM_PAINT, the
// DC of an owner-drawn button) for the length of one frame. While a frame is open the helpers below
// draw with Direct2D; outside one they fall back to the GDI code they always had, so a machine where
// Direct2D does not start still gets the whole window. Coordinates stay device pixels: the target
// runs at 96 dpi and every size is still derived from the window's DPI by S().

template <class T> static void SafeRelease(T*& p)
{
    if (p != nullptr) { p->Release(); p = nullptr; }
}

static ID2D1Factory*         gD2D = nullptr;
static IDWriteFactory*       gDW = nullptr;
static ID2D1DCRenderTarget*  gRT = nullptr;
static ID2D1SolidColorBrush* gBr = nullptr;
static ID2D1StrokeStyle*     gDash = nullptr;
static ID2D1StrokeStyle*     gRoundCap = nullptr;
static bool                  gFrame = false;     // a frame is open: the helpers draw with Direct2D
static bool                  gGfxFailed = false;

struct FmtCache { HFONT font; IDWriteTextFormat* fmt; IDWriteInlineObject* ellipsis; };
static FmtCache gFmt[12];
static int gFmtN = 0;

static void GfxFlushFonts(void)
{
    for (int i = 0; i < gFmtN; i++) { SafeRelease(gFmt[i].ellipsis); SafeRelease(gFmt[i].fmt); }
    gFmtN = 0;
}

static bool GfxInit(void)
{
    if (gGfxFailed) { return false; }
    if (gD2D == nullptr && FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &gD2D)))
    {
        gGfxFailed = true;
        Log(L"window: Direct2D did not start - drawing with GDI");
        return false;
    }
    if (gDW == nullptr && FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                                     reinterpret_cast<IUnknown**>(&gDW))))
    {
        gGfxFailed = true;
        Log(L"window: DirectWrite did not start - drawing with GDI");
        return false;
    }
    if (gDash == nullptr)
    {
        float dashes[] = { 4.0f, 3.0f };
        D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_LINE_JOIN_ROUND, 10.0f,
            D2D1_DASH_STYLE_CUSTOM, 0.0f);
        gD2D->CreateStrokeStyle(sp, dashes, 2, &gDash);
        D2D1_STROKE_STYLE_PROPERTIES rp = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
        gD2D->CreateStrokeStyle(rp, nullptr, 0, &gRoundCap);
    }
    if (gRT == nullptr)
    {
        // 96 dpi on purpose: one unit is one pixel, so the layout code keeps working in pixels.
        D2D1_RENDER_TARGET_PROPERTIES pr = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
        if (FAILED(gD2D->CreateDCRenderTarget(&pr, &gRT)))
        {
            gGfxFailed = true;
            Log(L"window: no Direct2D render target - drawing with GDI");
            return false;
        }
        gRT->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        gRT->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
        SafeRelease(gBr);
        gRT->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f), &gBr);
    }
    return gBr != nullptr;
}

static D2D1_COLOR_F Col(COLORREF c, float a = 1.0f)
{
    return D2D1::ColorF(GetRValue(c) / 255.0f, GetGValue(c) / 255.0f, GetBValue(c) / 255.0f, a);
}

static ID2D1SolidColorBrush* Br(COLORREF c, float a = 1.0f)
{
    gBr->SetColor(Col(c, a));
    return gBr;
}

// Opens a frame on `dc` for the rectangle `r` (in that DC's coordinates) and paints it `clear`. The
// render target never reads what the DC already holds, so the frame owns the whole rectangle.
static bool BeginFrame(HDC dc, const RECT& r, COLORREF clear)
{
    if (!GfxInit()) { return false; }
    if (FAILED(gRT->BindDC(dc, &r))) { return false; }
    gRT->BeginDraw();
    gRT->SetTransform(D2D1::Matrix3x2F::Translation((float)-r.left, (float)-r.top));
    gRT->Clear(Col(clear));
    gFrame = true;
    return true;
}

static void EndFrame(void)
{
    if (!gFrame) { return; }
    gFrame = false;
    HRESULT hr = gRT->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) { SafeRelease(gBr); SafeRelease(gRT); }
}

static IDWriteTextFormat* FormatFor(HFONT f, IDWriteInlineObject** ellipsis)
{
    for (int i = 0; i < gFmtN; i++)
    {
        if (gFmt[i].font == f) { *ellipsis = gFmt[i].ellipsis; return gFmt[i].fmt; }
    }
    LOGFONTW lf = {};
    if (f == nullptr || GetObjectW(f, sizeof(lf), &lf) == 0) { return nullptr; }
    // A negative height is the em size in pixels; a positive one is the cell, which for Segoe UI is
    // 1.33 em.
    float size = (lf.lfHeight < 0) ? (float)-lf.lfHeight : (float)lf.lfHeight / 1.33f;
    if (size < 1.0f) { size = 12.0f; }
    IDWriteTextFormat* fmt = nullptr;
    if (FAILED(gDW->CreateTextFormat(lf.lfFaceName[0] ? lf.lfFaceName : L"Segoe UI", nullptr,
                                     (DWRITE_FONT_WEIGHT)(lf.lfWeight ? lf.lfWeight : 400),
                                     DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"en-us",
                                     &fmt)))
    {
        return nullptr;
    }
    IDWriteInlineObject* sign = nullptr;
    gDW->CreateEllipsisTrimmingSign(fmt, &sign);
    if (gFmtN >= (int)ARRAYSIZE(gFmt)) { GfxFlushFonts(); }
    gFmt[gFmtN].font = f;
    gFmt[gFmtN].fmt = fmt;
    gFmt[gFmtN].ellipsis = sign;
    gFmtN++;
    *ellipsis = sign;
    return fmt;
}

// A rounded rectangle with see-through paint: the shadows and the selection glow.
static void RoundedA(const RECT& r, int radius, COLORREF c, float alpha)
{
    if (!gFrame) { return; }
    D2D1_ROUNDED_RECT rr = { D2D1::RectF((float)r.left, (float)r.top, (float)r.right, (float)r.bottom),
                             (float)radius, (float)radius };
    gRT->FillRoundedRectangle(rr, Br(c, alpha));
}

// -------------------------------------------------------------- drawing helpers

static void Text(HDC dc, int x, int y, int w, HFONT f, const COLORREF c, UINT fmt, const wchar_t* s)
{
    if (gFrame)
    {
        IDWriteInlineObject* sign = nullptr;
        IDWriteTextFormat* tf = FormatFor(f, &sign);
        if (tf == nullptr || s == nullptr) { return; }
        tf->SetTextAlignment((fmt & DT_CENTER) ? DWRITE_TEXT_ALIGNMENT_CENTER
                             : (fmt & DT_RIGHT) ? DWRITE_TEXT_ALIGNMENT_TRAILING
                                                : DWRITE_TEXT_ALIGNMENT_LEADING);
        tf->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        DWRITE_TRIMMING trim = {};
        if (fmt & DT_WORDBREAK)
        {
            tf->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
            trim.granularity = DWRITE_TRIMMING_GRANULARITY_NONE;
            tf->SetTrimming(&trim, nullptr);
        }
        else
        {
            tf->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            trim.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
            tf->SetTrimming(&trim, sign);
        }
        gRT->DrawText(s, (UINT32)wcslen(s), tf,
                      D2D1::RectF((float)x, (float)y, (float)(x + (w > 0 ? w : 1)), (float)(y + 1000)), Br(c));
        return;
    }
    HFONT old = (HFONT)SelectObject(dc, f);
    COLORREF oldc = SetTextColor(dc, c);
    SetBkMode(dc, TRANSPARENT);
    RECT r = { x, y, x + w, y + 1000 };
    DrawTextW(dc, s, -1, &r, fmt | DT_NOPREFIX | DT_END_ELLIPSIS);
    SelectObject(dc, old);
    SetTextColor(dc, oldc);
}

// `radius` is the corner radius in pixels. (The GDI fallback hands it to RoundRect as the corner
// ellipse's width, which draws a little tighter; close enough for a fallback.)
static void Rounded(HDC dc, const RECT& r, int radius, COLORREF fill, COLORREF border, int borderW)
{
    if (gFrame)
    {
        D2D1_RECT_F f = D2D1::RectF((float)r.left, (float)r.top, (float)r.right, (float)r.bottom);
        D2D1_ROUNDED_RECT rr = { f, (float)radius, (float)radius };
        gRT->FillRoundedRectangle(rr, Br(fill));
        if (borderW > 0 && border != fill)
        {
            float h = borderW / 2.0f;
            D2D1_ROUNDED_RECT sr = { D2D1::RectF(f.left + h, f.top + h, f.right - h, f.bottom - h),
                                     radius - h > 0 ? radius - h : 0.0f, radius - h > 0 ? radius - h : 0.0f };
            gRT->DrawRoundedRectangle(sr, Br(border), (float)borderW);
        }
        return;
    }
    HBRUSH br = CreateSolidBrush(fill);
    HPEN pen = CreatePen(PS_SOLID, borderW, border);
    HBRUSH oldb = (HBRUSH)SelectObject(dc, br);
    HPEN oldp = (HPEN)SelectObject(dc, pen);
    RoundRect(dc, r.left, r.top, r.right, r.bottom, radius, radius);
    SelectObject(dc, oldb);
    SelectObject(dc, oldp);
    DeleteObject(br);
    DeleteObject(pen);
}

// One step between two palette colours. Everything this window draws for depth - a shadow, a tinted
// chip, a hover ring, the active tab - is a mix of colours already in the palette, so light mode and
// dark mode stay consistent without a second table of hard-coded greys to keep in step.
static COLORREF Mix(COLORREF a, COLORREF b, int percentB)
{
    return RGB(GetRValue(a) + (GetRValue(b) - GetRValue(a)) * percentB / 100,
               GetGValue(a) + (GetGValue(b) - GetGValue(a)) * percentB / 100,
               GetBValue(a) + (GetBValue(b) - GetBValue(a)) * percentB / 100);
}

static void Hair(HDC dc, COLORREF c, int x1, int y1, int x2, int y2)
{
    if (gFrame)
    {
        gRT->DrawLine(D2D1::Point2F(x1 + 0.5f, y1 + 0.5f), D2D1::Point2F(x2 + 0.5f, y2 + 0.5f), Br(c), 1.0f);
        return;
    }
    HPEN pen = CreatePen(PS_SOLID, 1, c);
    HPEN old = (HPEN)SelectObject(dc, pen);
    MoveToEx(dc, x1, y1, nullptr);
    LineTo(dc, x2, y2);
    SelectObject(dc, old);
    DeleteObject(pen);
}

// A state as something seen rather than read: a rounded chip with one or two words in it. The chip is
// the same shape on a tile, in the details column and on a list row, so "this is the state" is
// recognisable without reading the word first. Returns the width it used.
// The room a line of this font takes, and the room a chip takes. Both are asked of the font that is
// really selected rather than assumed: a tile's box comes from the desktop's scale factor, which has
// nothing to do with the UI scale the fonts use, and the two only agree by accident.
static int TextHeight(HDC dc, HFONT f)
{
    HFONT old = (HFONT)SelectObject(dc, f);
    TEXTMETRICW tm = {};
    GetTextMetricsW(dc, &tm);
    SelectObject(dc, old);
    return tm.tmHeight;
}

// The chip's vertical padding lives here once: the tile has to know how tall a chip will be before
// it draws one, and a second copy of the number in the layout is how the two stop agreeing.
static int ChipPad() { return S(gUi, 3); }

static int ChipWidth(HDC dc, const wchar_t* text)
{
    SIZE ts = {};
    HFONT old = (HFONT)SelectObject(dc, gFontSmall);
    GetTextExtentPoint32W(dc, text, (int)wcslen(text), &ts);
    SelectObject(dc, old);
    return ts.cx + 2 * S(gUi, 7);
}

static int Chip(HDC dc, int x, int y, const wchar_t* text,
                COLORREF fill, COLORREF border, COLORREF ink)
{
    SIZE ts = {};
    HFONT old = (HFONT)SelectObject(dc, gFontSmall);
    GetTextExtentPoint32W(dc, text, (int)wcslen(text), &ts);
    SelectObject(dc, old);
    int px = S(gUi, 7), py = ChipPad();
    RECT r = { x, y, x + ts.cx + 2 * px, y + ts.cy + 2 * py };
    Rounded(dc, r, (r.bottom - r.top) / 2, fill, border, S(gUi, 1));
    // The width is measured with GDI and the text drawn with DirectWrite, which can come out a pixel or
    // two wider: the text may use the right padding rather than be cut to "none add...".
    Text(dc, x + px, y + py, ts.cx + px, gFontSmall, ink, DT_LEFT | DT_SINGLELINE, text);
    return r.right - r.left;
}

static COLORREF Accent(void)
{
    // COLOR_ACCENT is only defined on Windows 10+; a plain dark blue is a safe stand-in.
    COLORREF c = GetSysColor(COLOR_HIGHLIGHT);
    return (c != CLR_INVALID) ? c : RGB(0, 102, 197);
}

// WCAG relative luminance and contrast ratio - the same arithmetic the accessibility checkers use,
// and the only way to say "this text is readable" without arguing about it afterwards.
static double Luminance(COLORREF c)
{
    double part[3];
    BYTE v[3] = { (BYTE)GetRValue(c), (BYTE)GetGValue(c), (BYTE)GetBValue(c) };
    for (int i = 0; i < 3; i++)
    {
        double s = v[i] / 255.0;
        part[i] = (s <= 0.03928) ? s / 12.92 : pow((s + 0.055) / 1.055, 2.4);
    }
    return 0.2126 * part[0] + 0.7152 * part[1] + 0.0722 * part[2];
}

static double Contrast(COLORREF a, COLORREF b)
{
    double la = Luminance(a), lb = Luminance(b);
    if (la < lb) { double t = la; la = lb; lb = t; }
    return (la + 0.05) / (lb + 0.05);
}

// The accent used as text: the user's own accent colour, mixed a little towards the ink of the
// surface it sits on until it clears 4.6:1. 4.6 rather than 4.5 because this is small text.
static COLORREF AccentTextOn(COLORREF surface, COLORREF ink)
{
    COLORREF accent = Accent();
    if (Contrast(accent, surface) >= 4.6) { return accent; }
    // The ink of the same palette is the direction that increases contrast in both modes.
    COLORREF toward = ink;
    for (int percent = 5; percent <= 100; percent += 5)
    {
        COLORREF mixed = RGB(GetRValue(accent) + (GetRValue(toward) - GetRValue(accent)) * percent / 100,
                             GetGValue(accent) + (GetGValue(toward) - GetGValue(accent)) * percent / 100,
                             GetBValue(accent) + (GetBValue(toward) - GetBValue(accent)) * percent / 100);
        if (Contrast(mixed, surface) >= 4.6) { return mixed; }
    }
    return toward;
}

// -------------------------------------------------------------- light and dark
//
// The machine's own setting decides: Settings > Personalization > Colors writes AppsUseLightTheme
// under HKCU\...\Themes\Personalize, and 0 there means dark apps. Classic GDI does not follow that
// setting by itself - GetSysColor keeps answering with the light palette even on a dark machine - so
// every colour this window draws by hand comes from this table instead. The same table also decides
// which mark file is loaded (see MarkPath) and whether the frame is asked for a dark title bar.
//
// LINKLOCK_THEME=dark|light overrides the registry, which is how both looks get checked without
// changing the setting on a machine somebody is working at.
struct Palette
{
    bool     dark;
    COLORREF bg, ink, muted, edge;              // window, text, secondary text, hairlines
    COLORREF panel, panelEdge;                  // the details column
    COLORREF tile, tileVirt;                    // a display tile, and one that is from LinkLock
    COLORREF tabOff, tabOffEdge;                // the page tab that is not the current one
    COLORREF accentText;                        // the accent, made readable as text
};

static Palette gPal =
{
    false, RGB(255, 255, 255), RGB(0, 0, 0), RGB(96, 96, 96), RGB(160, 160, 160),
    RGB(250, 250, 250), RGB(220, 220, 220), RGB(245, 245, 245), RGB(232, 240, 250),
    RGB(246, 246, 246), RGB(205, 205, 205),
    RGB(0, 102, 197)                            // replaced by MakePalette before anything is drawn
};

bool UiDarkMode(void) { return gPal.dark; }

static bool ThemePrefersDark(void)
{
    wchar_t force[16] = L"";
    if (GetEnvironmentVariableW(L"LINKLOCK_THEME", force, ARRAYSIZE(force)) > 0)
    {
        return _wcsicmp(force, L"dark") == 0;
    }
    HKEY  k;
    DWORD v = 1, cb = sizeof(v);
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                      0, KEY_READ, &k) == ERROR_SUCCESS)
    {
        RegQueryValueExW(k, L"AppsUseLightTheme", nullptr, nullptr, (BYTE*)&v, &cb);
        RegCloseKey(k);
    }
    return v == 0;
}

// The tray agent holds its own copy of the mark and asks this when it (re)loads its shell icon: the
// window and the tray have to make the same call, and neither one owns the decision.
bool UiThemeWantsDark(void) { return ThemePrefersDark(); }

static HBRUSH gBgBrush = nullptr;      // the brush that erases behind STATIC text

static void MakePalette(void)
{
    gPal.dark = ThemePrefersDark();
    if (gPal.dark)
    {
        // The values Windows uses for its own dark pages: a near-black window, one step up for a
        // card, off-white text. The LinkLock tile keeps a blue cast so it still reads as "ours".
        gPal.bg         = RGB(32, 32, 32);
        gPal.ink        = RGB(242, 242, 242);
        gPal.muted      = RGB(168, 168, 168);
        gPal.edge       = RGB(112, 112, 112);
        gPal.panel      = RGB(43, 43, 43);
        gPal.panelEdge  = RGB(68, 68, 68);
        gPal.tile       = RGB(52, 52, 52);
        gPal.tileVirt   = RGB(39, 55, 78);
        gPal.tabOff     = RGB(43, 43, 43);
        gPal.tabOffEdge = RGB(76, 76, 76);
    }
    else
    {
        gPal.bg         = RGB(255, 255, 255);
        gPal.ink        = RGB(0, 0, 0);
        gPal.muted      = RGB(96, 96, 96);
        gPal.edge       = RGB(160, 160, 160);
        gPal.panel      = RGB(250, 250, 250);
        gPal.panelEdge  = RGB(220, 220, 220);
        gPal.tile       = RGB(245, 245, 245);
        gPal.tileVirt   = RGB(232, 240, 250);
        gPal.tabOff     = RGB(246, 246, 246);
        gPal.tabOffEdge = RGB(205, 205, 205);
    }
    // The accent is also used as a text colour; Windows chose it for light surfaces, so on a dark
    // window it has to be pushed until it can be read there. Compared against the lightest surface
    // it is ever drawn on, so one value covers tiles, cards and the window itself.
    COLORREF lightest = gPal.bg;
    COLORREF candidates[] = { gPal.panel, gPal.tile, gPal.tileVirt, gPal.tabOff };
    for (COLORREF c : candidates)
    {
        if (Luminance(c) > Luminance(lightest)) { lightest = c; }
    }
    gPal.accentText = AccentTextOn(lightest, gPal.ink);
    double ratio = Contrast(gPal.accentText, lightest);
    Log(L"window palette: %s%s, text accent #%02X%02X%02X at %d.%d:1",
        gPal.dark ? L"dark" : L"light",
        GetEnvironmentVariableW(L"LINKLOCK_THEME", nullptr, 0) > 0 ? L" (LINKLOCK_THEME)" : L"",
        GetRValue(gPal.accentText), GetGValue(gPal.accentText), GetBValue(gPal.accentText),
        (int)(ratio * 10) / 10, (int)(ratio * 10) % 10);
    if (gBgBrush != nullptr) { DeleteObject(gBgBrush); gBgBrush = nullptr; }
}

// The labels and the explanatory paragraphs are painted by Windows itself, and it would paint them
// with the classic palette: dark ink on the white card it still thinks the window has.
static HBRUSH BgBrush(void)
{
    if (gBgBrush == nullptr) { gBgBrush = CreateSolidBrush(gPal.bg); }
    return gBgBrush;
}

// The title bar belongs to the DWM and the buttons, checkboxes, dropdowns and the edit box belong to
// uxtheme; neither follows the registry on its own for a plain Win32 window.
static void ApplyFrameTheme(HWND h)
{
    BOOL on = gPal.dark ? TRUE : FALSE;
    if (FAILED(DwmSetWindowAttribute(h, 20, &on, sizeof(on))))   // DWMWA_USE_IMMERSIVE_DARK_MODE
    {
        DwmSetWindowAttribute(h, 19, &on, sizeof(on));           // its number before build 18985
    }
}

// uxtheme's dark plumbing has no published names, so it is all reached by ordinal:
//   135 SetPreferredAppMode            - the process may paint dark (0 = leave it alone, 1 = allow)
//   104 RefreshImmersiveColorPolicyState - makes uxtheme re-read the registry after a switch
//   136 FlushMenuThemes                - menus drop the theme they cached
//   133 AllowDarkModeForWindow         - the per-window opt-in on Windows 10 1809 and up
//   145 AllowDarkModeForWindowWithParentFallback - the same for children, and it follows a
//       light/dark switch by itself (Windows 11)
// A build without them keeps its light controls, which is wrong but visible; that is better than a
// window that has been painted black by a guess.
static FARPROC UxOrdinal(int number)
{
    static HMODULE ux = nullptr;
    if (ux == nullptr) { ux = LoadLibraryW(L"uxtheme.dll"); }
    if (ux == nullptr) { return nullptr; }
    return GetProcAddress(ux, MAKEINTRESOURCEA(number));
}

static void EnableDarkControls(bool dark)
{
    typedef int(WINAPI* SetPreferredAppMode_t)(int);
    typedef void(WINAPI* Refresh_t)(void);
    typedef void(WINAPI* Flush_t)(void);
    SetPreferredAppMode_t setMode = (SetPreferredAppMode_t)UxOrdinal(135);
    if (setMode == nullptr) { Log(L"dark controls: uxtheme ordinal 135 is not there"); return; }
    // "allow dark", never "force dark": the palette above already decided what the window looks like,
    // and forcing would let the controls disagree with the canvas.
    int previous = setMode(dark ? 1 : 0);
    Refresh_t refresh = (Refresh_t)UxOrdinal(104);
    if (refresh != nullptr) { refresh(); }
    Flush_t flush = (Flush_t)UxOrdinal(136);
    if (flush != nullptr) { flush(); }
    Log(L"dark controls: app mode %s (it was %d)", dark ? L"allow dark" : L"leave alone", previous);
}

// The app mode alone is not enough - the window has to ask for it too. On Windows 11 the children
// inherit it and follow later switches on their own; on Windows 10 every control has to be told.
static BOOL CALLBACK AllowDarkChild(HWND child, LPARAM dark)
{
    typedef bool(WINAPI* Allow_t)(HWND, bool);
    Allow_t allow = (Allow_t)UxOrdinal(133);
    if (allow != nullptr) { allow(child, dark != 0); }
    return TRUE;
}

static void AllowDarkFrame(HWND h, bool dark)
{
    if (h == nullptr) { return; }
    typedef bool(WINAPI* AllowWithFallback_t)(HWND, bool);
    AllowWithFallback_t withFallback = (AllowWithFallback_t)UxOrdinal(145);
    if (withFallback != nullptr)
    {
        withFallback(h, TRUE);       // TRUE: follow the setting while the window is open
        return;
    }
    typedef bool(WINAPI* Allow_t)(HWND, bool);
    Allow_t allow = (Allow_t)UxOrdinal(133);
    if (allow == nullptr) { Log(L"dark controls: uxtheme has no per-window opt-in"); return; }
    allow(h, dark);
    EnumChildWindows(h, AllowDarkChild, (LPARAM)(dark ? 1 : 0));
}

// -------------------------------------------------------------- the tile canvas

// The tiles are laid out geometrically: the bounding box of all desktop rectangles is scaled into
// the canvas, so the picture matches what Windows Display Settings shows.
static void DrawCanvas(HDC dc, const RECT& area)
{
    long minX = 0x7fffffff, minY = 0x7fffffff, maxX = -0x7fffffff, maxY = -0x7fffffff;
    UINT phys = 0, total = 0;
    for (UINT i = 0; i < gPanelCount; i++)
    {
        const Panel& p = gPanels[i];
        if (p.rw == 0 || p.rh == 0) { continue; }
        total++;
        if (p.x < minX) { minX = p.x; }
        if (p.y < minY) { minY = p.y; }
        if (p.x + (long)p.rw > maxX) { maxX = p.x + (long)p.rw; }
        if (p.y + (long)p.rh > maxY) { maxY = p.y + (long)p.rh; }
        if (!p.linklock) { phys++; }
    }
    if (maxX <= minX || maxY <= minY)
    {
        Text(dc, area.left, area.top, area.right - area.left, gFont, gPal.ink,
             DT_LEFT, L"No displays with a desktop rectangle were found.");
        gTileN = 0;
        return;
    }

    int pad = S(gUi, 18);
    int cw = (area.right - area.left) - 2 * pad;
    int ch = (area.bottom - area.top) - 2 * pad;
    double sx = (double)cw / (double)(maxX - minX);
    double sy = (double)ch / (double)(maxY - minY);
    double s = (sx < sy) ? sx : sy;

    int boxW = (int)((maxX - minX) * s);
    int boxH = (int)((maxY - minY) * s);
    int ox = area.left + pad + (cw - boxW) / 2;
    int oy = area.top + pad + (ch - boxH) / 2;

    // The extent of the desktop as a hairline box behind the tiles, with its size: it shows where
    // Windows would put a display that is added, and it makes the picture a drawing of a desktop
    // rather than a set of boxes floating in a window.
    if (gFrame)
    {
        D2D1_ROUNDED_RECT box = { D2D1::RectF(ox + 0.5f, oy + 0.5f, ox + boxW - 0.5f, oy + boxH - 0.5f),
                                  (float)S(gUi, 6), (float)S(gUi, 6) };
        gRT->DrawRoundedRectangle(box, Br(gPal.panelEdge, 0.85f), 1.0f, gDash);
    }
    else
    {
        HPEN dash = CreatePen(PS_DASH, 1, gPal.panelEdge);
        HPEN oldPen = (HPEN)SelectObject(dc, dash);
        HBRUSH oldBr = (HBRUSH)SelectObject(dc, GetStockObject(NULL_BRUSH));
        Rectangle(dc, ox, oy, ox + boxW, oy + boxH);
        SelectObject(dc, oldPen);
        SelectObject(dc, oldBr);
        DeleteObject(dash);
    }
    wchar_t dim[48];
    StringCchPrintfW(dim, ARRAYSIZE(dim), L"desktop %li x %li", maxX - minX, maxY - minY);
    Text(dc, ox, oy - S(gUi, 17), boxW, gFontSmall, gPal.muted, DT_LEFT, dim);

    gTileN = 0;
    for (UINT i = 0; i < gPanelCount && gTileN < 24; i++)
    {
        const Panel& p = gPanels[i];
        if (p.rw == 0 || p.rh == 0) { continue; }

        // A mirror has no desktop area of its own: it holds the rectangle of the panel it guards, so
        // drawing it would cover that panel's tile with an identical box labelled "virtual monitor" -
        // which is exactly what happened on 2026-12-02, when the two guarded panels seemed to have
        // vanished. The panel's own tile carries the state instead ("LinkLock on").
        if (p.linklock)
        {
            bool holdsAPanel = false;
            for (UINT k = 0; k < gPanelCount; k++)
            {
                const Panel& q = gPanels[k];
                if (q.linklock) { continue; }
                if (q.x == p.x && q.y == p.y && q.rw == p.rw && q.rh == p.rh)
                {
                    holdsAPanel = true;
                    break;
                }
            }
            if (holdsAPanel) { continue; }
        }

        RECT r;
        r.left = ox + (int)((p.x - minX) * s);
        r.top = oy + (int)((p.y - minY) * s);
        r.right = ox + (int)((p.x + (long)p.rw - minX) * s);
        r.bottom = oy + (int)((p.y + (long)p.rh - minY) * s);
        // No minimum tile size: this picture is a map of the desktop, and a tile inflated to a
        // clickable size would sit on top of its neighbour and claim space the desktop does not have.
        // Small tiles are reached by HitTile instead, which forgives a near miss.
        int slot = gTileN;         // which entry this tile is: the hover test refers to the same slot
        // Neighbouring displays share an edge on the desktop, and drawn edge to edge their borders ran
        // into one thick seam. Each tile gives up a few pixels on every side, so there is a clear gap
        // between neighbours; HitTile forgives a click that lands in it.
        {
            int g = S(gUi, 3);
            if (r.right - r.left > 4 * g && r.bottom - r.top > 4 * g) { InflateRect(&r, -g, -g); }
        }
        gTileRect[gTileN] = r;
        gTileHit[gTileN] = (int)i;
        gTileN++;

        bool sel = (p.id == gSelId);
        bool linked = false;
        if (!p.linklock)
        {
            // Two questions, both needed: did the user ask for LinkLock here, and is a LinkLock
            // display really riding this panel right now? A stored request the driver cannot back is
            // not a link, and the tile must not claim one (measured 14:10: 'linked=37121' in the ini
            // against 0 slots painted this tile 'LinkLock on').
            linked = LinkLockRequested(p.id) && LinkLockLive(gPanels, gPanelCount, p.id);
        }

        bool hover = (slot == gHoverTile);

        // Depth without a gradient: one darker copy of the tile, offset down and right, under the
        // tile itself. It reads as a card lying on the desktop instead of a rectangle painted onto
        // it, and both colours come from the palette.
        const int rad = S(gUi, 8);
        const float hov = (slot < 24) ? gTileAnim[slot] : (hover ? 1.0f : 0.0f);
        COLORREF fill = p.linklock ? gPal.tileVirt : gPal.tile;
        if (gFrame)
        {
            // A soft shadow under the card (two see-through layers) and, for the selected display, a
            // faint accent glow around it - instead of the solid offset slab 0.2.3 drew.
            RECT s1 = r, s2 = r;
            OffsetRect(&s1, 0, S(gUi, 2));
            InflateRect(&s2, S(gUi, 1), S(gUi, 1));
            OffsetRect(&s2, 0, S(gUi, 3));
            RoundedA(s2, rad + S(gUi, 1), RGB(0, 0, 0), gPal.dark ? 0.22f : 0.06f);
            RoundedA(s1, rad, RGB(0, 0, 0), gPal.dark ? 0.30f : 0.08f);
            if (sel)
            {
                RECT gl = r;
                InflateRect(&gl, S(gUi, 3), S(gUi, 3));
                RoundedA(gl, rad + S(gUi, 3), Accent(), 0.22f);
            }
        }
        else
        {
            COLORREF shade = Mix(gPal.bg, RGB(0, 0, 0), gPal.dark ? 55 : 12);
            RECT sh = { r.left + S(gUi, 2), r.top + S(gUi, 3), r.right + S(gUi, 2), r.bottom + S(gUi, 3) };
            Rounded(dc, sh, rad, shade, shade, 0);
        }
        if (hov > 0.0f) { fill = Mix(fill, gPal.ink, (int)(hov * (gPal.dark ? 6 : 4))); }
        COLORREF edge = sel ? Accent() : Mix(gPal.panelEdge, gPal.edge, (int)(hov * 100));
        Rounded(dc, r, rad, fill, edge, sel ? S(gUi, 2) : S(gUi, 1));

        // What goes inside a tile is decided by measuring, not by fixed offsets. The tile's height
        // comes from the desktop's own scale factor - unrelated to the UI scale the fonts and the
        // margins use - so rows placed at fixed distances from the top walk into the chip as soon as
        // the desktop is wide and a panel is small. Measured 2026-12-02 on the development desktop
        // (9600x4320, six displays): the 1920x1080 PVM-A250 tile lost the lower half of its cable
        // line under the LinkLock chip, and the tile text ran to the border on the narrow tiles.
        COLORREF ink = gPal.ink;
        wchar_t line[160];

        int nameH = TextHeight(dc, sel ? gFontBig : gFont);
        int rowH = TextHeight(dc, gFontSmall);
        int side = S(gUi, 8), top = S(gUi, 5), bot = S(gUi, 4), gap = S(gUi, 3);
        int tw = (r.right - r.left) - 2 * side;

        // Name, mode and cable is the whole story of a panel. When a tile comes out a few pixels too
        // short for all three plus the chip, the air between the rows is what gives: the cable line
        // is the one this picture is read for, so it should be the last thing to go, not the first.
        if (nameH + 3 * (rowH + gap) > (r.bottom - bot - ChipPad() - gap) - (r.top + top))
        {
            side = S(gUi, 6); top = S(gUi, 2); bot = S(gUi, 2); gap = S(gUi, 1);
            tw = (r.right - r.left) - 2 * side;
        }

        const wchar_t* chipText = nullptr;
        COLORREF chipFill = 0, chipEdge = 0, chipInk = 0;
        if (!p.linklock)
        {
            // The same words as the button and the details column, so the tile, the card and the
            // button all name the state the same way - as a chip, because the state is what the
            // picture is there to answer.
            chipText = linked ? L"LinkLock on" : L"LinkLock off";
            chipFill = linked ? Mix(Accent(), fill, 80) : Mix(fill, gPal.bg, 45);
            chipEdge = linked ? Accent() : gPal.panelEdge;
            chipInk = linked ? gPal.accentText : gPal.muted;
        }
        else { chipText = L"virtual display"; chipFill = Mix(Accent(), fill, 76); chipEdge = Accent();
               chipInk = gPal.accentText; }
        // A chip wider than the tile would hang over its border; the tile's border and the details
        // column say the same thing, so the chip is dropped rather than clipped.
        if (ChipWidth(dc, chipText) > tw) { chipText = nullptr; }

        int chipH = rowH + 2 * ChipPad();
        int chipTop = r.bottom - bot - chipH;
        int budget = (chipText != nullptr) ? chipTop - gap : r.bottom - bot;
        int tx = r.left + side, ty = r.top + top;

        StringCchCopyW(line, ARRAYSIZE(line), p.name[0] ? p.name : L"display");
        Text(dc, tx, ty, tw, sel ? gFontBig : gFont, ink, DT_LEFT, line);
        int y = ty + nameH + gap;

        if (y + rowH <= budget)
        {
            StringCchPrintfW(line, ARRAYSIZE(line), L"%ux%u @ %u Hz", p.w, p.h, p.refresh);
            Text(dc, tx, y, tw, gFontSmall, ink, DT_LEFT, line);
            y += rowH + gap;
        }
        if (y + rowH <= budget)
        {
            const wchar_t* kind = p.linklock ? (IsStandalone(p) ? L"standalone" : L"for a linked monitor")
                                             : (p.conn[0] ? p.conn : L"cable unknown");
            Text(dc, tx, y, tw, gFontSmall, gPal.muted, DT_LEFT, kind);
            y += rowH + gap;
        }
        if (chipText != nullptr) { Chip(dc, tx, chipTop, chipText, chipFill, chipEdge, chipInk); }
    }

    wchar_t foot[128];
    // The tile count is not the display count: a guard mirror is a real display in Windows' list but
    // is drawn as a badge on the panel it holds. The footer reports what the desktop actually has.
    StringCchPrintfW(foot, ARRAYSIZE(foot),
                     L"%u display%s on the desktop - %u physical, %u virtual",
                     total, (total == 1) ? L"" : L"s", phys, total - phys);
    Text(dc, area.left + pad, area.bottom - S(gUi, 26), cw, gFontSmall,
         gPal.muted, DT_LEFT, foot);

    if (gStatus[0] != L'\0')
    {
        Text(dc, area.left + pad, area.bottom - S(gUi, 52), cw, gFont, gPal.accentText, DT_LEFT, gStatus);
    }
}

// Which tile the pointer means. The drawn tile is the display's real rectangle at the map's scale,
// so a small panel in a small window can be only a few pixels wide; rather than inflate the drawing,
// a point within a few pixels of a tile counts as that tile, and the closest one wins. Inside a tile,
// the one drawn last wins, because that is the one actually under the pointer.
static int HitTile(const POINT& pt)
{
    // 'near' is not usable as a name: windef.h still defines it as a macro.
    int best = -1, bestD = 0x7fffffff, nearPx = S(gUi, 6);
    nearPx *= nearPx;
    for (int i = gTileN - 1; i >= 0; i--)
    {
        const RECT& r = gTileRect[i];
        if (PtInRect(&r, pt)) { return i; }
        int dx = (pt.x < r.left) ? (r.left - pt.x) : ((pt.x >= r.right) ? pt.x - (r.right - 1) : 0);
        int dy = (pt.y < r.top) ? (r.top - pt.y) : ((pt.y >= r.bottom) ? pt.y - (r.bottom - 1) : 0);
        int d = dx * dx + dy * dy;
        if (d <= nearPx && d < bestD) { bestD = d; best = i; }
    }
    return best;
}

// One labelled fact in the details column: label muted on the left, value in ink against the right
// edge, hairline underneath. Rows are all the same height, so a card of six of them can be scanned
// down the middle instead of read as a paragraph.
static int DetailRow(HDC dc, int x, int w, int y, const wchar_t* label, const wchar_t* value)
{
    int split = w * 42 / 100;
    Text(dc, x, y + S(gUi, 2), split, gFontSmall, gPal.muted, DT_LEFT | DT_SINGLELINE, label);
    Text(dc, x + split, y, w - split, gFont, gPal.ink, DT_RIGHT | DT_SINGLELINE, value);
    Hair(dc, gPal.panelEdge, x, y + S(gUi, 21), x + w, y + S(gUi, 21));
    return y + S(gUi, 27);
}

// -------------------------------------------------------------- the pages

// Is a LinkLock display attached to this panel's desktop rectangle at this moment? Windows decides
// that on its own when the modes match, and it changes as a panel sleeps, is unplugged or is being
// re-modelled, so it is a detail about the moment - the LinkLock state itself is LinkLockRequested.
static bool MirrorOnRectHere(const Panel* p)
{
    return MirrorHoldingRect(gPanels, gPanelCount, p->w, p->h, p->x, p->y) != nullptr;
}

static void DrawLinkPage(HDC dc)
{
    DrawCanvas(dc, gCanvas);

    // Details column.
    Rounded(dc, gDetails, S(gUi, 12), gPal.panel, Mix(gPal.panelEdge, gPal.panel, 30), S(gUi, 1));
    const Panel* p = Selected();
    int x = gDetails.left + S(gUi, 12);
    int w = (gDetails.right - gDetails.left) - 2 * S(gUi, 12);
    int y = gDetails.top + S(gUi, 10);
    COLORREF ink = gPal.ink;
    wchar_t line[512];   // 220 cut the "on" card mid-sentence ("Right now one is")

    if (p == nullptr)
    {
        Text(dc, x, y, w, gFont, ink, DT_LEFT, L"Select a display.");
        return;
    }

    StringCchCopyW(line, ARRAYSIZE(line), p->name[0] ? p->name : L"display");
    Text(dc, x, y, w, gFontBig, ink, DT_LEFT, line);
    y += S(gUi, 30);

    // The numbers as rows of the same shape, and the state as a chip under them: the card answers
    // "which display is this" first and "what does LinkLock do here" second.
    StringCchPrintfW(line, ARRAYSIZE(line), L"%ux%u @ %u Hz", p->w, p->h, p->refresh);
    y = DetailRow(dc, x, w, y, L"mode", line);

    StringCchPrintfW(line, ARRAYSIZE(line), L"%li,%li  %ux%u", p->x, p->y, p->rw, p->rh);
    y = DetailRow(dc, x, w, y, L"on the desktop", line);

    StringCchPrintfW(line, ARRAYSIZE(line), L"%u", p->id);
    y = DetailRow(dc, x, w, y, L"target id", line);

    if (!p->linklock)
    {
        StringCchPrintfW(line, ARRAYSIZE(line), L"%s", p->conn[0] ? p->conn : L"unknown");
        y = DetailRow(dc, x, w, y, L"connected with", line);
    }
    // What the cable is actually carrying. The OS is asked per target (lkctl display panels reads
    // it), because neither the bit depth nor RGB-vs-YCbCr can be derived from the connector: the
    // same DisplayPort plug runs 8-bit RGB or 10-bit YCbCr depending on what the driver negotiated.
    if (p->bits > 0)
    {
        if (p->enc[0]) { StringCchPrintfW(line, ARRAYSIZE(line), L"%u-bit %s", p->bits, p->enc); }
        else { StringCchPrintfW(line, ARRAYSIZE(line), L"%u-bit", p->bits); }
        y = DetailRow(dc, x, w, y, L"colour", line);
    }

    y += S(gUi, 4);
    if (p->linklock)
    {
        Chip(dc, x, y, L"virtual display", Mix(Accent(), gPal.panel, 76), Accent(), gPal.accentText);
        y += S(gUi, 26);
        bool paired = false;
        for (UINT k = 0; k < gPanelCount; k++)
        {
            const Panel& q = gPanels[k];
            if (!q.linklock && q.x == p->x && q.y == p->y && q.rw == p->rw && q.rh == p->rh) { paired = true; }
        }
        Text(dc, x, y, w, gFontSmall, ink, DT_LEFT | DT_WORDBREAK,
             IsStandalone(*p)
                 ? L"An extra screen without a physical monitor. It is not linked to any of your monitors "
                   L"and does not mirror anything. You can move it in Windows' display settings, and "
                   L"remove it on the Virtual displays page."
             : paired
                 ? L"This display is mirrored with a linked monitor: both show the same picture. If the "
                   L"monitor sleeps or is unplugged, its windows stay where they are."
                 : L"This display is keeping the place of a linked monitor that is asleep, switched off or "
                   L"unplugged. The windows stay here, and the monitor joins again when it is back.");
    }
    else
    {
        // One state for the tile, the chip, the paragraph and the button: asked for AND really
        // attached. 'Asked for' alone used to be enough, which is how a stored request against an
        // empty adapter read as 'LinkLock on' with nothing behind it.
        bool asked = LinkLockRequested(p->id);
        bool on = asked && LinkLockLive(gPanels, gPanelCount, p->id);
        if (on)
        {
            Chip(dc, x, y, L"LinkLock on", Mix(Accent(), gPal.panel, 80), Accent(), gPal.accentText);
            y += S(gUi, 26);
            StringCchCopyW(line, ARRAYSIZE(line),
                           L"A LinkLock display of this size is mirrored with this screen: one "
                           L"surface, both showing the same picture. If this screen sleeps or is "
                           L"unplugged, the area stays and the windows here stay where they are.");
            if (MirrorOnRectHere(p))
            {
                StringCchCatW(line, ARRAYSIZE(line), L" Right now one is attached to this area.");
            }
            Text(dc, x, y, w, gFontSmall, ink, DT_LEFT | DT_WORDBREAK, line);
        }
        else
        {
            // Mirrored without being asked for (Windows replayed an old pair): "off" would be untrue.
            const bool down = LinkLockDriverDown();
            const bool mirrored = !asked && LinkLockLive(gPanels, gPanelCount, p->id);
            Chip(dc, x, y, down ? L"driver restarting" : mirrored ? L"mirrored, not turned on"
                                : asked ? L"LinkLock not attached" : L"LinkLock off",
                 Mix(gPal.panel, gPal.bg, 45), gPal.panelEdge, gPal.muted);
            y += S(gUi, 26);
            if (down)
            {
                Text(dc, x, y, w, gFontSmall, gPal.muted, DT_LEFT | DT_WORDBREAK,
                     L"The LinkLock driver is not answering. Windows normally restarts it within a minute "
                     L"or two, and the LinkLock displays you had come back by themselves.");
            }
            else if (mirrored)
            {
                Text(dc, x, y, w, gFontSmall, gPal.muted, DT_LEFT | DT_WORDBREAK,
                     L"Windows is mirroring a LinkLock display with this screen, but LinkLock is not "
                     L"turned on for it, so the mirror is not kept if it goes away. Turning LinkLock on "
                     L"keeps the mirror that is there.");
            }
            else if (asked)
            {
                // The request is stored and the driver has nothing on this area. Say which of the
                // two it is rather than let the card look switched on.
                Text(dc, x, y, w, gFontSmall, gPal.muted, DT_LEFT | DT_WORDBREAK,
                     L"A LinkLock display for this screen was asked for, but nothing is attached to "
                     L"this area right now. The agent is putting that right; turning LinkLock on asks "
                     L"again at once, and if it cannot be attached this screen stays off.");
            }
            else
            {
                Text(dc, x, y, w, gFontSmall, gPal.muted, DT_LEFT | DT_WORDBREAK,
                     L"Turning LinkLock on mirrors a LinkLock display of the same size with this "
                     L"screen - one surface, both showing the same picture - so that when this screen "
                     L"sleeps or is unplugged the area survives and the windows on it keep their "
                     L"place.");
            }
        }
    }
}

static void DrawVirtPage(HDC dc)
{
    const RECT& cl = gCanvas;
    int pad = S(gUi, 14);
    gVirtRowN = 0;

    int x = cl.left + pad;
    int y = gTabRect[1].bottom + S(gUi, 96);      // the form and its buttons are laid out above this
    int w = (cl.right - cl.left) - 2 * pad;
    COLORREF ink = gPal.ink;
    wchar_t line[512];   // 220 cut the "on" card mid-sentence ("Right now one is")

    const wchar_t* labels[3] = { L"Size", L"Scaling", L"Refresh" };
    for (int i = 0; i < 3; i++)
    {
        if (gLblRect[i].right > gLblRect[i].left)
        {
            Text(dc, gLblRect[i].left, gLblRect[i].top, gLblRect[i].right - gLblRect[i].left, gFont, ink,
                 DT_LEFT | DT_SINGLELINE, labels[i]);
        }
    }
    Text(dc, x, y, w, gFontBig, ink, DT_LEFT, L"Virtual displays on the desktop");
    y += S(gUi, 28);

    // One row card per display: the name carries the row, the numbers sit against the right edge in
    // secondary colour. A list of plain lines in one colour reads as a log file.
    int listed = 0;
    for (UINT i = 0; i < gPanelCount; i++)
    {
        if (!gPanels[i].linklock) { continue; }
        bool sel = (gPanels[i].id == gSelId);
        int rowH = S(gUi, 30);
        RECT row = { x, y, x + w, y + rowH };
        const float hov = (gVirtRowN < 24) ? gTileAnim[gVirtRowN] : 0.0f;
        Rounded(dc, row, S(gUi, 8), sel ? Mix(Accent(), gPal.panel, 82) : Mix(gPal.panel, gPal.ink, (int)(hov * 5)),
                sel ? Accent() : Mix(gPal.panelEdge, gPal.edge, (int)(hov * 100)), sel ? S(gUi, 2) : S(gUi, 1));
        Text(dc, x + S(gUi, 10), y + S(gUi, 7), w / 2, sel ? gFontBig : gFont, ink,
             DT_LEFT | DT_SINGLELINE, gPanels[i].name[0] ? gPanels[i].name : L"virtual display");
        StringCchPrintfW(line, ARRAYSIZE(line), L"t=%u   %ux%u @ %u Hz   at %li,%li",
                         gPanels[i].id, gPanels[i].w, gPanels[i].h, gPanels[i].refresh,
                         gPanels[i].x, gPanels[i].y);
        Text(dc, x + w / 2, y + S(gUi, 8), w - w / 2 - S(gUi, 10), gFontSmall,
             sel ? gPal.accentText : gPal.muted, DT_RIGHT | DT_SINGLELINE, line);
        if (gVirtRowN < 24)
        {
            gVirtRowRect[gVirtRowN] = row;
            gVirtRowN++;
        }
        y += rowH + S(gUi, 6);
        listed++;
    }
    if (listed == 0)
    {
        Chip(dc, x, y, L"none added", Mix(gPal.panel, gPal.bg, 45), gPal.panelEdge, gPal.muted);
        y += S(gUi, 26);
    }

    y += S(gUi, 8);
    // Where a new display lands is the first question this page raises, and the form above does not
    // answer it.
    Text(dc, x, y, w, gFontSmall, gPal.muted, DT_LEFT | DT_WORDBREAK,
         L"A display added here joins the desktop to the right of the ones you have. Windows keeps "
         L"its place and text size, so an added display comes back the same next time.");
    y += S(gUi, 36);

    y += S(gUi, 10);
    Text(dc, x, y, w, gFontBig, ink, DT_LEFT, L"Driver slots");
    y += S(gUi, 28);
    for (UINT i = 0; i < gSlotCount; i++)
    {
        StringCchPrintfW(line, ARRAYSIZE(line), L"slot %u", gSlots[i].slot);
        Text(dc, x, y, w / 3, gFont, ink, DT_LEFT | DT_SINGLELINE, line);
        StringCchPrintfW(line, ARRAYSIZE(line), L"t=%u   %ux%u @ %u Hz",
                         gSlots[i].targetId, gSlots[i].w, gSlots[i].h, gSlots[i].refresh);
        Text(dc, x + w / 3, y, (2 * w) / 3 - S(gUi, 90), gFontSmall, gPal.muted,
             DT_RIGHT | DT_SINGLELINE, line);
        Chip(dc, x + w - S(gUi, 84), y - S(gUi, 2), gSlots[i].arrived ? L"live" : L"empty",
             gSlots[i].arrived ? Mix(Accent(), gPal.panel, 78) : Mix(gPal.panel, gPal.bg, 45),
             gSlots[i].arrived ? Accent() : gPal.panelEdge,
             gSlots[i].arrived ? gPal.accentText : gPal.muted);
        Hair(dc, gPal.panelEdge, x, y + S(gUi, 21), x + w, y + S(gUi, 21));
        y += S(gUi, 26);
    }
    if (gSlotCount == 0)
    {
        Text(dc, x, y, w, gFontSmall, gPal.muted, DT_LEFT, L"none");
    }

    if (gStatus[0] != L'\0')
    {
        Text(dc, cl.left + pad, cl.bottom - S(gUi, 52), w, gFont, gPal.accentText, DT_LEFT, gStatus);
    }
}

// -------------------------------------------------------------- the logo
//
// linklock.ico next to the exe is the mark (the same one the notification area shows) and it now
// carries 16..256, so the title bar, the taskbar, Alt+Tab and the header row below each get it at
// the size they ask for instead of a stretch of a 16 px bitmap. The same .ico is also compiled into
// the exe (app/linklock.rc), which is what puts the logo on lktray.exe itself in Explorer and keeps
// the window wearing it if the file ever goes missing.

static const int kTabW = 170, kTabH = 32;      // header row, in 96 dpi units

static HICON gMark = nullptr;                  // the mark at header size
static HICON gIconSm = nullptr, gIconBig = nullptr;
static int   gMarkPx = 0;
static int   gBrandLeft = 0;                   // where the header brand begins (0 = not drawn)
static int   gMarkX = 0, gMarkY = 0;           // where the mark goes; drawn with GDI after the frame

static void MarkPath(wchar_t* out, size_t cch)
{
    wchar_t dir[MAX_PATH] = L"";
    GetModuleFileNameW(g_hInst, dir, ARRAYSIZE(dir));
    wchar_t* slash = wcsrchr(dir, L'\\');
    if (slash != nullptr) { *slash = L'\0'; }
    // The dark counterpart is the same glyph with the navy plate swapped for off-white: on the
    // near-black taskbar and window of a dark desktop the navy monitor bodies ARE the background and
    // the mark collapses into a blue outline. build/make_logo.py writes both .ico files.
    StringCchPrintfW(out, cch, L"%s\\%s", dir, gPal.dark ? L"linklock-dark.ico" : L"linklock.ico");
}

static HICON LoadMarkPx(int px)
{
    wchar_t path[MAX_PATH] = L"";
    MarkPath(path, ARRAYSIZE(path));
    HICON h = (HICON)LoadImageW(nullptr, path, IMAGE_ICON, px, px, LR_LOADFROMFILE);
    if (h == nullptr)
    {
        h = (HICON)LoadImageW(g_hInst, MAKEINTRESOURCEW(gPal.dark ? 2 : 1), IMAGE_ICON, px, px, 0);
    }
    return h;
}

static void SetIconSlot(HICON* slot, int px)
{
    HICON fresh = LoadMarkPx(px);
    if (fresh == nullptr) { return; }
    if (*slot != nullptr) { DestroyIcon(*slot); }
    *slot = fresh;
}

// Title bar and taskbar icon plus the header mark, (re)loaded whenever the window's DPI changes.
static void MakeMark(HWND h)
{
    gMarkPx = S(h, kTabH);
    SetIconSlot(&gMark, gMarkPx);
    UINT dpi = GetDpiForWindow(h);
    SetIconSlot(&gIconSm, MulDiv(16, (int)dpi, 96));
    SetIconSlot(&gIconBig, MulDiv(32, (int)dpi, 96));
    if (gIconSm != nullptr) { SendMessageW(h, WM_SETICON, ICON_SMALL, (LPARAM)gIconSm); }
    if (gIconBig != nullptr) { SendMessageW(h, WM_SETICON, ICON_BIG, (LPARAM)gIconBig); }
}

// Settings > Personalization > Colors changed while the window was open. The palette, the title bar,
// the common controls and the mark all answer to that one setting, so the window is re-skinned where
// it stands: the selected tile and the state of the page survive, only the paints change.
static void ReskinWindow(HWND h)
{
    MakePalette();
    EnableDarkControls(gPal.dark);
    ApplyFrameTheme(h);
    AllowDarkFrame(h, gPal.dark);
    MakeMark(h);
    Log(L"the Windows colour setting changed: re-skinning the window");
    RedrawWindow(h, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
}

// Mark and name at the right end of the header row, so the window reads as the product rather than
// as an unnamed dialog. It stops at the details column on the LinkLock page (that column starts in
// the same band) and gives up when there is no room for the name, rather than drawing over a tab.
static void DrawBrand(HDC dc, const RECT& cl)
{
    gBrandLeft = 0;
    if (gMark == nullptr) { return; }
    int pad = S(gUi, 14), m = gMarkPx;
    int edge = cl.right - pad;
    if (gTab == 0 && gDetails.left > 0) { edge = gDetails.left - pad; }
    int mx = edge - m;
    int my = gTabRect[0].top + (gTabRect[0].bottom - gTabRect[0].top - m) / 2;
    SIZE ts = {};
    HFONT old = (HFONT)SelectObject(dc, gFontBig);
    GetTextExtentPoint32W(dc, L"LinkLock", 8, &ts);
    SelectObject(dc, old);
    // The version rides next to the name in the small face, so the window says out loud which
    // release it is - the number a report about a bug has to quote. It is dropped before the name
    // is: a clipped product name would be worse than a missing number.
    static const wchar_t* kVer = LK_VERSION_LABEL_W;
    SIZE vs = {};
    old = (HFONT)SelectObject(dc, gFontSmall);
    GetTextExtentPoint32W(dc, kVer, (int)wcslen(kVer), &vs);
    SelectObject(dc, old);
    int gap = S(gUi, 8);
    int txBoth = mx - S(gUi, 10) - ts.cx - gap - vs.cx;
    int txName = mx - S(gUi, 10) - ts.cx;
    bool withVer = (txBoth > gTabRect[1].right + S(gUi, 24));
    int tx = withVer ? txBoth : txName;
    static bool logged = false;
    if (!logged)
    {
        logged = true;
        Log(L"brand: client=%dx%d mark=%d px at x=%d y=%d, text x=%d (ver %d px), tabs end=%d",
            cl.right, cl.bottom, m, mx, my, tx, vs.cx, gTabRect[1].right);
    }
    if (withVer || txName > gTabRect[1].right + S(gUi, 24))
    {
        int ty = gTabRect[0].top + S(gUi, 4);
        Text(dc, tx, ty, ts.cx + S(gUi, 4), gFontBig,
             gPal.ink, DT_LEFT | DT_SINGLELINE, L"LinkLock");
        if (withVer)
        {
            // The two faces sit on one band: the small text is centred on the big text's height.
            int hBig = TextHeight(dc, gFontBig), hSmall = TextHeight(dc, gFontSmall);
            Text(dc, tx + ts.cx + gap, ty + (hBig - hSmall) / 2, vs.cx + S(gUi, 4), gFontSmall,
                 gPal.muted, DT_LEFT | DT_SINGLELINE, kVer);
        }
        gBrandLeft = tx;
    }
    else
    {
        gBrandLeft = mx;
    }
    gMarkX = mx;
    gMarkY = my;
    if (!gFrame)
    {
        SetBkMode(dc, TRANSPARENT);
        DrawIconEx(dc, mx, my, gMark, m, m, 0, nullptr, DI_NORMAL);
    }
}

static void DrawTabs(HDC dc)
{
    const wchar_t* names[2] = { L"Displays", L"Virtual displays" };
    if (gFrame)
    {
        // One segmented control: a quiet track behind both tabs and an accent pill that slides to the
        // page that is showing (gTabPos is animated by the window's timer).
        RECT track;
        UnionRect(&track, &gTabRect[0], &gTabRect[1]);
        InflateRect(&track, S(gUi, 4), S(gUi, 4));
        int rad = S(gUi, 10);
        Rounded(dc, track, rad, gPal.tabOff, Mix(gPal.tabOffEdge, gPal.tabOff, 40), S(gUi, 1));
        float t = gTabPos;
        RECT pill;
        pill.left = (LONG)(gTabRect[0].left + (gTabRect[1].left - gTabRect[0].left) * t);
        pill.right = (LONG)(gTabRect[0].right + (gTabRect[1].right - gTabRect[0].right) * t);
        pill.top = gTabRect[0].top;
        pill.bottom = gTabRect[0].bottom;
        RECT glow = pill;
        OffsetRect(&glow, 0, S(gUi, 1));
        RoundedA(glow, rad - S(gUi, 3), RGB(0, 0, 0), gPal.dark ? 0.30f : 0.10f);
        Rounded(dc, pill, rad - S(gUi, 3), Mix(Accent(), gPal.panel, gPal.dark ? 55 : 70),
                Mix(Accent(), gPal.panel, 30), S(gUi, 1));
        for (int k = 0; k < 2; k++)
        {
            bool on = (k == gTab);
            COLORREF ink = on ? gPal.ink : gPal.muted;
            int th = TextHeight(dc, gFont);
            Text(dc, gTabRect[k].left, gTabRect[k].top + (gTabRect[k].bottom - gTabRect[k].top - th) / 2,
                 gTabRect[k].right - gTabRect[k].left, gFont, ink, DT_CENTER | DT_SINGLELINE, names[k]);
        }
        return;
    }
    for (int t = 0; t < 2; t++)
    {
        bool on = (t == gTab);
        // The current tab takes a tint of the accent; the other one stays back. tileVirt is kept for
        // what it means - a display that comes from the driver - so a tab is not allowed to borrow it.
        Rounded(dc, gTabRect[t], S(gUi, 6), on ? Mix(Accent(), gPal.panel, 84) : gPal.tabOff,
                on ? Accent() : gPal.tabOffEdge, on ? S(gUi, 2) : S(gUi, 1));
        Text(dc, gTabRect[t].left, gTabRect[t].top + S(gUi, 6), gTabRect[t].right - gTabRect[t].left,
             on ? gFontBig : gFont, on ? gPal.accentText : gPal.muted, DT_CENTER, names[t]);
    }
}

// -------------------------------------------------------------- flat controls
//
// comctl32 keeps the face of a BUTTON to itself: on a dark window the push buttons still come out as
// raised grey slabs and the check box as a white square with a black frame, which is the one part of
// this window that reads as Windows 95. Handing the painting over with BS_OWNERDRAW takes it back:
// the face below comes from the same palette as the cards (one flat rounded field, one hairline, no
// bevel, no shadow) and the accent marks the action the page is mostly about.
//
// The button manager reports pressed, focused and disabled in the draw item, but never "the pointer
// is over this one". The tiles in the canvas get their hover ring from the window's own WM_MOUSEMOVE;
// a real control receives that message itself instead, so each of these controls is watched from a
// subclass. The state lives in this table rather than in the window: the classic GWLP_WNDPROC swap
// also has to keep the previous procedure somewhere, and one array keeps the pair together and says
// what runs out. Six controls take it today - three buttons and the check box on the link page, two
// buttons on the virtual displays page.

struct FlatCtrl
{
    float   hotA;   // 0..1: how far the hover look has faded in (0.2.4)
    HWND    hwnd;
    WNDPROC prev;   // the BUTTON class procedure this one sits in front of
    int     hot;    // pointer over it
    int     down;   // mouse button held on it
    int     check;  // the tick: the class keeps none for BS_OWNERDRAW, see BM_SETCHECK below
};
static FlatCtrl gFlat[8];
static int gFlatN = 0;

static FlatCtrl* FlatOf(HWND c)
{
    for (int i = 0; i < gFlatN; i++) { if (gFlat[i].hwnd == c) { return &gFlat[i]; } }
    return nullptr;
}

// The two colours a filled control can carry its text in are the palette's ink and the window colour
// behind it; whichever reads better on that surface wins. On an accent-filled button that is off-white
// on a dark machine and near-black on a light one, with no second table of values to keep in step.
static COLORREF InkOn(COLORREF surface)
{
    return (Contrast(gPal.ink, surface) >= Contrast(gPal.bg, surface)) ? gPal.ink : gPal.bg;
}

// An owner-drawn control covers a rectangle and paints a rounded face inside it, so the four corners
// have to be put back in the colour the page drew there. The mapping has to follow the layout: a
// control that moves to another surface shows up as pale notches at its corners.
static COLORREF SurfaceBehind(int id)
{
    // The three action buttons on the link page sit inside the details card; everything else sits on
    // the window itself.
    return (id == IDC_BTN_LINK || id == IDC_BTN_UNLINK || id == IDC_BTN_UNLINKALL) ? gPal.panel
                                                                                  : gPal.bg;
}

static void PaintBehind(HDC dc, const RECT& r, int id)
{
    if (gFrame) { return; }    // BeginFrame already cleared the rectangle to this colour
    HBRUSH b = CreateSolidBrush(SurfaceBehind(id));
    FillRect(dc, &r, b);
    DeleteObject(b);
}

static void ToggleCheck(HWND c)
{
    Button_SetCheck(c, (Button_GetCheck(c) == BST_CHECKED) ? BST_UNCHECKED : BST_CHECKED);
}

static LRESULT CALLBACK FlatCtrlProc(HWND c, UINT m, WPARAM wp, LPARAM lp)
{
    FlatCtrl* f = FlatOf(c);
    WNDPROC prev = (f != nullptr) ? f->prev : DefWindowProcW;
    switch (m)
    {
    case WM_MOUSEMOVE:
        if (f != nullptr && !f->hot)
        {
            f->hot = 1;
            StartAnim();
            TRACKMOUSEEVENT tme = {};
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = c;
            TrackMouseEvent(&tme);
            InvalidateRect(c, nullptr, FALSE);
        }
        break;

    case WM_MOUSELEAVE:
        if (f != nullptr) { f->hot = 0; f->down = 0; StartAnim(); InvalidateRect(c, nullptr, FALSE); }
        break;

    case WM_LBUTTONDOWN:
        if (f != nullptr) { f->down = 1; InvalidateRect(c, nullptr, FALSE); }
        break;

    case WM_LBUTTONUP:
        if (f != nullptr) { f->down = 0; InvalidateRect(c, nullptr, FALSE); }
        // BS_OWNERDRAW lives in the same four bits of the style as BS_AUTOCHECKBOX, so taking over the
        // painting took the automatic tick with it: the class now only reports the click. It is flipped
        // here, before the class sends BN_CLICKED, which is the message the page reads the state from.
        if (GetDlgCtrlID(c) == IDC_CHK_AUTOSTART)
        {
            RECT rc;
            GetClientRect(c, &rc);
            POINT pt = { (short)LOWORD(lp), (short)HIWORD(lp) };
            if (PtInRect(&rc, pt)) { ToggleCheck(c); }
        }
        break;

    case WM_CANCELMODE:
        if (f != nullptr) { f->down = 0; InvalidateRect(c, nullptr, FALSE); }
        break;

    case WM_KEYDOWN:
        // Space is the keyboard's click, and the class does not tick for that either.
        if (wp == VK_SPACE && GetDlgCtrlID(c) == IDC_CHK_AUTOSTART) { ToggleCheck(c); }
        break;

    case WM_ERASEBKGND:
        // The face is painted whole in WM_DRAWITEM; letting the class erase first is what showed as a
        // white blink on every repaint of a dark window.
        return 1;

    case WM_ENABLE:
        // The face follows the state, and the button manager does not redraw an owner-drawn control
        // when it is enabled or disabled - the --view window greys every control out.
        InvalidateRect(c, nullptr, FALSE);
        break;

    case BM_SETCHECK:
    {
        // A check state belongs to the BS_CHECKBOX / BS_AUTOCHECKBOX styles, and BS_OWNERDRAW takes
        // the same four bits of the style, so the class has nowhere to put this tick: it stores
        // nothing and answers BM_GETCHECK "unchecked" forever. Measured on the --view window, where
        // the logon entry is in the registry and the box still drew empty. The state lives in the
        // slot instead. Layout() also sets the tick, and nothing asks an owner-drawn control to draw
        // again after that, so this case has to ask for the paint itself.
        if (f != nullptr) { f->check = (int)wp; }
        InvalidateRect(c, nullptr, FALSE);
        return 0;
    }

    case BM_GETCHECK:
        // Every reader goes through here: the page's own click handler, and the painting above.
        if (f == nullptr) { return CallWindowProcW(prev, c, m, wp, lp); }
        return f->check;

    case WM_NCDESTROY:
        // Drop the slot before the old procedure sees the message, so a window that is rebuilt does
        // not inherit a hover state and the table cannot fill up over the life of the process.
        if (f != nullptr)
        {
            int i = (int)(f - gFlat);
            for (int k = i; k + 1 < gFlatN; k++) { gFlat[k] = gFlat[k + 1]; }
            gFlatN--;
        }
        break;
    }
    return CallWindowProcW(prev, c, m, wp, lp);
}

static void MakeFlatButton(HWND c)
{
    if (c == nullptr) { return; }
    if (gFlatN >= (int)ARRAYSIZE(gFlat))
    {
        Log(L"flat controls: more than %d controls; this one keeps the classic face",
            (int)ARRAYSIZE(gFlat));
        return;
    }
    gFlat[gFlatN].hwnd = c;
    gFlat[gFlatN].prev = (WNDPROC)SetWindowLongPtrW(c, GWLP_WNDPROC, (LONG_PTR)FlatCtrlProc);
    gFlat[gFlatN].hot = 0;
    gFlat[gFlatN].hotA = 0.0f;
    gFlat[gFlatN].down = 0;
    gFlatN++;
}

static bool FlatPressed(const DRAWITEMSTRUCT* dis, const FlatCtrl* f)
{
    if ((dis->itemState & ODS_DISABLED) != 0) { return false; }
    // The button manager says ODS_SELECTED while its own capture runs; the subclass sees the same
    // press a message earlier, which is what makes the face move with the click.
    return ((dis->itemState & ODS_SELECTED) != 0) || (f != nullptr && f->down != 0);
}

// The face of a push button. Hover moves the fill a step towards the ink and pressing a step towards
// the window - the same move in both palettes, so a light machine gets a darker button and a dark
// machine a lighter one. The keyboard focus draws the hairline in the accent, which is how the tabs
// say the same thing.
static void DrawFlatButton(const DRAWITEMSTRUCT* dis)
{
    const FlatCtrl* f = FlatOf(dis->hwndItem);
    const bool disabled = (dis->itemState & ODS_DISABLED) != 0;
    const bool pressed = FlatPressed(dis, f);
    const bool hot = !disabled && !pressed && (f != nullptr && f->hot != 0);
    const float hotA = (disabled || pressed || f == nullptr) ? 0.0f : f->hotA;
    // The action of the page (turn LinkLock on, add a virtual display) wears the accent. Its opposite
    // stays a step above the card it sits on, so the two are not one shape in two colours.
    const bool primary = (dis->CtlID == IDC_BTN_LINK || dis->CtlID == IDC_ADD_VIRT);

    HDC dc = dis->hDC;
    PaintBehind(dc, dis->rcItem, dis->CtlID);
    COLORREF fill = primary ? Accent() : gPal.tile;
    COLORREF ink = primary ? InkOn(fill) : gPal.ink;
    (void)hot;
    if (hotA > 0.0f) { fill = Mix(fill, gPal.ink, (int)(hotA * (primary ? 14 : 9))); }
    if (pressed) { fill = Mix(fill, gPal.bg, primary ? 24 : 40); }
    COLORREF edge = primary ? Mix(fill, gPal.ink, 12) : Mix(gPal.panelEdge, gPal.edge, (int)(hotA * 60));
    if (disabled) { fill = Mix(fill, gPal.bg, 34); edge = gPal.panelEdge; ink = Mix(ink, fill, 50); }
    if (!disabled && (dis->itemState & ODS_FOCUS) != 0) { edge = Accent(); }
    Rounded(dc, dis->rcItem, S(gUi, 7), fill, edge, S(gUi, 1));

    HFONT font = (HFONT)SendMessageW(dis->hwndItem, WM_GETFONT, 0, 0);
    if (font == nullptr) { font = gFont; }
    wchar_t label[128] = L"";
    GetWindowTextW(dis->hwndItem, label, (int)ARRAYSIZE(label));
    int h = dis->rcItem.bottom - dis->rcItem.top;
    int pad = S(gUi, 6);
    Text(dc, dis->rcItem.left + pad, dis->rcItem.top + (h - TextHeight(dc, font)) / 2,
         dis->rcItem.right - dis->rcItem.left - 2 * pad, font, ink, DT_CENTER | DT_SINGLELINE, label);
}

// The check box. comctl32 answers with a white square and a black frame on a dark window; this is a
// rounded field of the window colour with one hairline, filled with the accent and carrying a check
// when it is on - the same shape as the chips elsewhere on the page, so "on" is one look everywhere.

static void DrawFlatCheck(const DRAWITEMSTRUCT* dis)
{
    const FlatCtrl* f = FlatOf(dis->hwndItem);
    const RECT& r = dis->rcItem;
    HDC dc = dis->hDC;
    PaintBehind(dc, r, dis->CtlID);
    const bool on = (SendMessageW(dis->hwndItem, BM_GETCHECK, 0, 0) == BST_CHECKED);
    const bool disabled = (dis->itemState & ODS_DISABLED) != 0;
    const bool pressed = FlatPressed(dis, f);
    const bool hot = !disabled && !pressed && (f != nullptr && f->hot != 0);

    int box = S(gUi, 18);
    int top = r.top + ((r.bottom - r.top) - box) / 2;
    RECT bx = { r.left, top, r.left + box, top + box };

    COLORREF fill = on ? Accent() : Mix(gPal.bg, gPal.ink, 5);
    // The mark sits on the fill and the word sits on the page, so they need two colours: one colour
    // for both paints the label in the tick's colour and the word reads as a tinted label.
    COLORREF tickInk = on ? InkOn(fill) : gPal.ink;
    COLORREF ink = gPal.ink;
    COLORREF edge = on ? Mix(fill, gPal.ink, 20) : gPal.edge;
    if (hot) { fill = Mix(fill, gPal.ink, on ? 16 : 12); }
    if (pressed) { fill = Mix(fill, gPal.bg, 24); }
    if (disabled)
    {
        fill = Mix(fill, gPal.bg, 34); edge = gPal.panelEdge;
        tickInk = Mix(tickInk, fill, 30); ink = Mix(ink, gPal.bg, 45);
    }
    if (!disabled && (dis->itemState & ODS_FOCUS) != 0) { edge = Accent(); }
    Rounded(dc, bx, S(gUi, 5), fill, edge, S(gUi, 1));

    if (on && gFrame)
    {
        D2D1_POINT_2F a = D2D1::Point2F(bx.left + box * 0.24f, bx.top + box * 0.53f);
        D2D1_POINT_2F b = D2D1::Point2F(bx.left + box * 0.43f, bx.top + box * 0.71f);
        D2D1_POINT_2F c2 = D2D1::Point2F(bx.left + box * 0.77f, bx.top + box * 0.31f);
        float wpx = (float)S(gUi, 2);
        gRT->DrawLine(a, b, Br(tickInk), wpx, gRoundCap);
        gRT->DrawLine(b, c2, Br(tickInk), wpx, gRoundCap);
    }
    else if (on)
    {
        // A check rather than a filled square: three points of the box, joined with round ends so the
        // corner of the tick does not spike at a small box or a small scale factor.
        POINT mark[3] = {
            { bx.left + box * 22 / 100, bx.top + box * 53 / 100 },
            { bx.left + box * 42 / 100, bx.top + box * 72 / 100 },
            { bx.left + box * 79 / 100, bx.top + box * 29 / 100 },
        };
        LOGBRUSH lb = {};
        lb.lbStyle = BS_SOLID;
        lb.lbColor = tickInk;
        // The end cap and the join belong in dwStyle; a pen with no dash pattern passes a zero style
        // block. A hand-written PENINFO here made ExtCreatePen fail, SelectObject(NULL) did nothing,
        // and the tick was drawn by the DC's default pen: 1 pixel wide, black on the accent fill.
        HPEN pen = ExtCreatePen(PS_GEOMETRIC | PS_SOLID | PS_ENDCAP_ROUND | PS_JOIN_ROUND,
                                S(gUi, 2), &lb, 0, nullptr);
        if (pen == nullptr) { pen = CreatePen(PS_SOLID, S(gUi, 2), tickInk); }
        HPEN old = (HPEN)SelectObject(dc, pen);
        Polyline(dc, mark, 3);
        SelectObject(dc, old);
        DeleteObject(pen);
    }

    HFONT font = (HFONT)SendMessageW(dis->hwndItem, WM_GETFONT, 0, 0);
    if (font == nullptr) { font = gFont; }
    wchar_t label[128] = L"";
    GetWindowTextW(dis->hwndItem, label, (int)ARRAYSIZE(label));
    int h = r.bottom - r.top;
    int lx = r.left + box + S(gUi, 8);
    Text(dc, lx, r.top + (h - TextHeight(dc, font)) / 2, r.right - lx, font, ink,
         DT_LEFT | DT_SINGLELINE, label);
}

// -------------------------------------------------------------- controls

static HWND MkButton(HWND parent, int id, const wchar_t* text)
{
    // BS_OWNERDRAW, not BS_PUSHBUTTON: the face is drawn above, from the palette. The button manager
    // still does the click, the keyboard and the notification - only the painting is ours.
    HWND c = CreateWindowExW(0, L"BUTTON", text, WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                             0, 0, 0, 0, parent, (HMENU)(INT_PTR)id, g_hInst, nullptr);
    MakeFlatButton(c);
    return c;
}

// A combobox that is not drawn by the theme engine: with visual styles on, the box paints itself in
// light colours and ignores the parent's WM_CTLCOLOR*. Off, it answers to those colours.
static void NoTheme(HWND c)
{
    HMODULE u = GetModuleHandleW(L"user32.dll");
    typedef HRESULT(WINAPI* SetThemeFn)(HWND, PCWCHAR, PCWCHAR);
    SetThemeFn fn = (SetThemeFn)GetProcAddress(u, "SetWindowTheme");
    if (fn != nullptr) { fn(c, L"", L""); }
}

static void MkCombo(HWND h, int id, DWORD style)
{
    HWND c = CreateWindowExW(0, L"COMBOBOX", L"", style, 0, 0, 0, 0, h, (HMENU)(INT_PTR)id,
                             g_hInst, nullptr);
    NoTheme(c);
    SendMessageW(c, WM_SETFONT, (WPARAM)gFont, TRUE);
}

static void CreateControls(HWND h)
{
    HINSTANCE hi = g_hInst;
    // Link page
    // Labels say what the click does to the display in front of the user, and use the one word the
    // rest of the window uses ("LinkLock", never "link lock" or "mirror").
    //
    // Two buttons for the selected display, never both at once: the one that would do nothing is
    // hidden rather than greyed out, so the card shows one action. "Fix display sizes" used to be here
    // as a third button; it re-applied the stored desktop rectangles, which the app now does by itself
    // after every change and whenever the watcher finds a size mismatch, so the button asked the user
    // to do something that already happens. The master switch ("Use LinkLock displays") is in the
    // notification-area menu, where the rest of the always-on behaviour lives, and not on this page.
    MkButton(h, IDC_BTN_LINK, L"Turn LinkLock on");
    MkButton(h, IDC_BTN_UNLINK, L"Turn LinkLock off");
    MkButton(h, IDC_BTN_UNLINKALL, L"Remove all virtual displays");
    // BS_OWNERDRAW with the checkbox style: the tick is kept by the subclass instead of the class,
    // and the box is drawn from the palette instead of the white square comctl32 answers with.
    HWND chk = CreateWindowExW(0, L"BUTTON", L"Start with Windows",
                               WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX | BS_OWNERDRAW,
                               0, 0, 0, 0, h, (HMENU)(INT_PTR)IDC_CHK_AUTOSTART, hi, nullptr);
    MakeFlatButton(chk);
    // Virtual displays page
    // CBS_OWNERDRAWFIXED: a combobox list is painted by the system in system colours, which in a dark
    // window means white rows with white text. Owner-drawn items come through WM_DRAWITEM and can use
    // the palette instead. There is still no way to darken the dropdown arrow itself (non-client,
    // drawn by the theme engine), so the box keeps the system's arrow.
    // CBS_HASSTRINGS is not optional next to CBS_OWNERDRAWFIXED: without it the combo stores each row
    // as an application value instead of the text the app passed, and CB_GETLBTEXT hands back
    // nonsense - which is what the "list in Chinese" of 2026-12-03 07:25 actually was.
    const DWORD comboStyle = WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED |
                             CBS_HASSTRINGS | WS_VSCROLL;
    CreateWindowExW(0, L"STATIC", L"Size", WS_CHILD | WS_VISIBLE, 0, 0, 0, 0, h,
                    (HMENU)(INT_PTR)IDC_LBL_RES, hi, nullptr);
    MkCombo(h, IDC_COMBO_RES, comboStyle);
    CreateWindowExW(0, L"STATIC", L"Scaling", WS_CHILD | WS_VISIBLE, 0, 0, 0, 0, h,
                    (HMENU)(INT_PTR)IDC_LBL_SCALE, hi, nullptr);
    MkCombo(h, IDC_COMBO_SCALE, comboStyle);
    CreateWindowExW(0, L"STATIC", L"Refresh", WS_CHILD | WS_VISIBLE, 0, 0, 0, 0, h,
                    (HMENU)(INT_PTR)IDC_LBL_HZ, hi, nullptr);
    MkCombo(h, IDC_COMBO_HZ, comboStyle);
    // No "how many" box. An exact count invites the question of what the number is for; one display
    // per click is the whole model, and the button says it.
    MkButton(h, IDC_ADD_VIRT, L"Add one virtual display");
    MkButton(h, IDC_DEL_VIRT, L"Remove selected display");
}

static void FillCombos(HWND h)
{
    HWND res = GetDlgItem(h, IDC_COMBO_RES);
    HWND scl = GetDlgItem(h, IDC_COMBO_SCALE);
    HWND hz = GetDlgItem(h, IDC_COMBO_HZ);
    if (SendMessageW(res, CB_GETCOUNT, 0, 0) == 0)
    {
        const wchar_t* sizes[] = { L"1280 x 720", L"1920 x 1080", L"2560 x 1440", L"3840 x 2160" };
        for (int i = 0; i < 4; i++) { SendMessageW(res, CB_ADDSTRING, 0, (LPARAM)sizes[i]); }
        SendMessageW(res, CB_SETCURSEL, 1, 0);
    }
    if (SendMessageW(scl, CB_GETCOUNT, 0, 0) == 0)
    {
        const wchar_t* scales[] = { L"100 %", L"125 %", L"150 %", L"175 %", L"200 %" };
        for (int i = 0; i < 5; i++) { SendMessageW(scl, CB_ADDSTRING, 0, (LPARAM)scales[i]); }
        SendMessageW(scl, CB_SETCURSEL, 0, 0);
    }
    if (SendMessageW(hz, CB_GETCOUNT, 0, 0) == 0)
    {
        const wchar_t* rates[] = { L"30 Hz", L"60 Hz" };
        for (int i = 0; i < 2; i++) { SendMessageW(hz, CB_ADDSTRING, 0, (LPARAM)rates[i]); }
        SendMessageW(hz, CB_SETCURSEL, 1, 0);
    }
}


// Layout owns the page geometry: it runs before the first paint, so the paint code may only read
// these rectangles, never compute them.
// Only what changed is touched: a MoveWindow to the same place still erases and repaints the control,
// and a refresh re-lays the page out, so moving everything every time made the buttons blink.
static void Place(HWND h, int id, int x, int y, int w, int hh, bool show)
{
    HWND c = GetDlgItem(h, id);
    if (c == nullptr) { return; }
    RECT now;
    GetWindowRect(c, &now);
    MapWindowPoints(nullptr, h, (POINT*)&now, 2);
    if (now.left != x || now.top != y || now.right - now.left != w || now.bottom - now.top != hh)
    {
        MoveWindow(c, x, y, w, hh, TRUE);
    }
    const bool vis = (GetWindowLongW(c, GWL_STYLE) & WS_VISIBLE) != 0;
    if (vis != show) { ShowWindow(c, show ? SW_SHOW : SW_HIDE); }
}

static void Layout(HWND h)
{
    if (gUi == nullptr) { return; }

    RECT cl;
    GetClientRect(h, &cl);
    int pad = S(h, 14);
    int tabW = S(h, kTabW), tabH = S(h, kTabH);
    for (int t = 0; t < 2; t++)
    {
        gTabRect[t].left = pad + t * (tabW + S(h, 6));
        gTabRect[t].top = pad;
        gTabRect[t].right = gTabRect[t].left + tabW;
        gTabRect[t].bottom = pad + tabH;
    }

    const int linkIds[] = { IDC_BTN_LINK, IDC_BTN_UNLINK, IDC_BTN_UNLINKALL, IDC_CHK_AUTOSTART };
    const int virtIds[] = { IDC_LBL_RES, IDC_COMBO_RES, IDC_LBL_SCALE, IDC_COMBO_SCALE,
                            IDC_LBL_HZ, IDC_COMBO_HZ, IDC_ADD_VIRT, IDC_DEL_VIRT };

    if (gTab == 0)
    {
        int detailW = S(h, 300);
        gDetails.left = cl.right - detailW - pad;
        gDetails.top = cl.top + pad;
        gDetails.right = cl.right - pad;
        gDetails.bottom = cl.bottom - pad;

        gOptions.left = cl.left + pad;
        gOptions.top = cl.bottom - pad - S(h, 44);
        gOptions.right = gDetails.left - S(h, 14);
        gOptions.bottom = cl.bottom - pad;

        gCanvas.left = cl.left + pad;
        gCanvas.top = gTabRect[1].bottom + S(h, 10);
        gCanvas.right = gDetails.left - S(h, 14);
        gCanvas.bottom = gOptions.top - S(h, 10);

        int bh = S(h, 32);
        int bx = gDetails.left + S(h, 12);
        int bw = (gDetails.right - gDetails.left) - 2 * S(h, 12);
        // The action button and its opposite share one place; the wider "remove everything" button
        // gets the row under it, a little away from the action so the two are not confused.
        int by = gDetails.bottom - (2 * bh + S(h, 10)) - S(h, 10);

        const Panel* p = Selected();
        bool physical = (p != nullptr) && !p->linklock;
        // The button follows the request AND what the driver can back it with: a panel whose stored
        // request has no display behind it shows 'Turn LinkLock on', because that is the truth about
        // the desktop and the click is the retry.
        bool linked = physical && LinkLockRequested(gSelId) &&
                      LinkLockLive(gPanels, gPanelCount, gSelId);
        Place(h, IDC_BTN_LINK, bx, by, bw, bh, physical && !linked);
        Place(h, IDC_BTN_UNLINK, bx, by, bw, bh, linked);
        Place(h, IDC_BTN_UNLINKALL, bx, by + bh + S(h, 10), bw, bh, true);

        int ow = S(h, 250);
        Place(h, IDC_CHK_AUTOSTART, gOptions.left, gOptions.top, ow, S(h, 22), true);
        Button_SetCheck(GetDlgItem(h, IDC_CHK_AUTOSTART), AutoStartGet() ? BST_CHECKED : BST_UNCHECKED);

        for (int i = 0; i < (int)ARRAYSIZE(virtIds); i++) { ShowWindow(GetDlgItem(h, virtIds[i]), SW_HIDE); }
    }
    else
    {
        gCanvas = cl;
        gDetails = {};
        gOptions = {};

        int x = cl.left + pad;
        int y = gTabRect[1].bottom + S(h, 16);
        int bh = S(h, 30);
        int lw = S(h, 74), fh = S(h, 24);
        const int pairs[][2] = { { IDC_LBL_RES, IDC_COMBO_RES }, { IDC_LBL_SCALE, IDC_COMBO_SCALE },
                                 { IDC_LBL_HZ, IDC_COMBO_HZ } };
        const int widths[] = { S(h, 150), S(h, 110), S(h, 90) };
        // One entry per item, plus room for the selected row. A CBS_DROPDOWNLIST whose window is only
        // one row tall opens and closes again on the same click, which is why Scaling and Refresh
        // looked unchooseable (measured 2026-12-03: only the Size box opened, because only it had
        // been given a dropped height).
        const int items[] = { 4, 5, 2 };
        const int rowH = S(h, 28);
        for (int i = 0; i < 3; i++)
        {
            // The label is drawn by the page (DrawVirtPage) so it gets the same text rendering as the
            // rest of the window; the STATIC stays as an accessible name, hidden, at the same place.
            gLblRect[i] = { x, y + S(h, 3), x + lw, y + S(h, 3) + S(h, 20) };
            Place(h, pairs[i][0], x, y + S(h, 3), lw, S(h, 20), false);
            int fh2 = fh + rowH * items[i];
            Place(h, pairs[i][1], x + lw, y, widths[i], fh2, true);
            // CBS_OWNERDRAWFIXED keeps ONE row height for the whole list, and that height is both what
            // the rows are drawn at and how tall the opened list ends up. Left alone the class answers
            // with 20 px rows - readable, but smaller than everything else on the page - and it belongs
            // in the layout because it has to move when the window lands on a monitor with other DPI.
            // Index 0, not -1: in a CBS_OWNERDRAWFIXED combo the height of item 0 IS the height of every
            // row (that is what "fixed" means), while -1 addresses the closed field.
            SendMessageW(GetDlgItem(h, pairs[i][1]), CB_SETITEMHEIGHT, (WPARAM)0, (LPARAM)rowH);
            x += lw + widths[i] + S(h, 16);
        }
        // The buttons get their own row. Four fields plus two wide buttons do not fit side by side at
        // a normal window width - the second label was being cut off at the window edge - and a form
        // with the action underneath reads better than one squeezed onto a single line.
        Place(h, IDC_ADD_VIRT, cl.left + pad, y + S(h, 42), S(h, 230), bh, true);
        Place(h, IDC_DEL_VIRT, cl.left + pad + S(h, 242), y + S(h, 42), S(h, 250), bh, true);

        const Panel* p = Selected();
        EnableWindow(GetDlgItem(h, IDC_DEL_VIRT), (p != nullptr) && p->linklock);

        for (int i = 0; i < 4; i++) { ShowWindow(GetDlgItem(h, linkIds[i]), SW_HIDE); }
    }

    EnumChildWindows(h, SetChildFont, (LPARAM)gFont);

    // A window started with --view came only to look. Every control that could reach the display set
    // is greyed out, so "this one is safe to open while somebody is working" is something the user
    // sees instead of something the manual promises.
    if (g_view)
    {
        for (int i = 0; i < 4; i++) { EnableWindow(GetDlgItem(h, linkIds[i]), FALSE); }
        for (int i = 0; i < (int)ARRAYSIZE(virtIds); i++) { EnableWindow(GetDlgItem(h, virtIds[i]), FALSE); }
    }
}

// -------------------------------------------------------------- commands

enum class Op { Link, Unlink, UnlinkAll, Release, AddVirtual };

static void RunOp(HWND h, Op op)
{
    const int ids[] = { IDC_BTN_LINK, IDC_BTN_UNLINK, IDC_BTN_UNLINKALL,
                        IDC_ADD_VIRT, IDC_DEL_VIRT };
    for (int i = 0; i < 5; i++) { EnableWindow(GetDlgItem(h, ids[i]), FALSE); }

    const Panel* p = Selected();
    // A copy, not a pointer into gPanels: Reload() below re-reads the panels, and the old pointer then
    // named whichever display took that place in the array (0.2.2 said "LinkLock is on for Beyond TV").
    wchar_t who[64];
    StringCchCopyW(who, ARRAYSIZE(who), (p != nullptr && p->name[0]) ? p->name : L"display");
    UINT picked = (p != nullptr) ? p->id : 0;
    UINT pickedW = (p != nullptr) ? p->w : 0, pickedH = (p != nullptr) ? p->h : 0;

    if (op == Op::UnlinkAll)
    {
        // The one action here that can move windows the user did not mean to move: every guarded
        // desktop area goes at once. Worth a sentence before it happens - and the sentence has to say
        // that the requests go too, because that is what keeps them from coming back on their own.
        if (MessageBoxW(h, L"Remove every virtual display?\n\n"
                           L"Guarded desktop areas are released and their windows move to the "
                           L"screens that remain. LinkLock is also switched off for every display, so "
                           L"nothing is rebuilt afterwards; 'Turn LinkLock on' starts one again.",
                        L"LinkLock", MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) != IDOK)
        {
            for (int i = 0; i < 5; i++) { EnableWindow(GetDlgItem(h, ids[i]), TRUE); }
            return;
        }
    }

    // These calls take seconds (the driver is asked to re-model the desktop), so say so and paint it
    // before blocking the window procedure.
    SetStatus(L"Working...");
    InvalidateRect(h, nullptr, TRUE);
    UpdateWindow(h);

    bool ok = true;
    switch (op)
    {
    case Op::Link:
        if (p != nullptr) { LinkLockPanel(*p); }
        break;
    case Op::Unlink:
        if (p != nullptr) { UnlinkPanel(p->id); }
        break;
    case Op::UnlinkAll:
        RestoreEverything();
        break;
    case Op::Release:
        if (p != nullptr && p->linklock) { ReleaseDisplay(p->id); Rebaseline(); }
        break;
    case Op::AddVirtual:
    {
        int res = (int)SendMessageW(GetDlgItem(h, IDC_COMBO_RES), CB_GETCURSEL, 0, 0);
        int scl = (int)SendMessageW(GetDlgItem(h, IDC_COMBO_SCALE), CB_GETCURSEL, 0, 0);
        int hz = (int)SendMessageW(GetDlgItem(h, IDC_COMBO_HZ), CB_GETCURSEL, 0, 0);
        const UINT widths[] = { 1280, 1920, 2560, 3840 };
        const UINT heights[] = { 720, 1080, 1440, 2160 };
        const int scales[] = { 100, 125, 150, 175, 200 };
        const UINT rates[] = { 30, 60 };
        if (res < 0 || res > 3) { res = 1; }
        if (scl < 0 || scl > 4) { scl = 0; }
        if (hz < 0 || hz > 1) { hz = 1; }

        wchar_t note[256] = L"";
        ok = CreateVirtualDisplays(1, widths[res], heights[res], rates[hz], scales[scl],
                                   note, ARRAYSIZE(note));
        // The reason goes to the log; the status line under the canvas is what the user reads, and it
        // is written from the desktop a few lines below. No modal box: it would sit on the agent's
        // thread and stop the tray icon and the guard until somebody clicks OK.
        if (!ok && note[0]) { Log(L"virtual display: %s", note); }
        Rebaseline();
        break;
    }
    }

    Reload();
    Layout(h);

    // One sentence about what actually happened, read back from the desktop rather than assumed: the
    // caller asked for something, and this says whether the desktop now looks like that.
    wchar_t status[256];
    switch (op)
    {
    case Op::Link:
    {
        // Read back what the desktop really did: is LinkLock asked for on this panel AND is a
        // LinkLock display riding this panel's rectangle now? "A display of that size exists
        // somewhere" is not the promise - a parked one is the second canvas the user complained about.
        bool on = LinkLockRequested(picked);
        bool have = LinkLockLive(gPanels, gPanelCount, picked);
        if (on && have)
        {
            StringCchPrintfW(status, ARRAYSIZE(status),
                             L"LinkLock is on for %s - a LinkLock display of %ux%u is mirrored with "
                             L"it, so this area keeps its windows when the screen drops out.",
                             who, pickedW, pickedH);
        }
        else if (on && LinkLockDriverDown())
        {
            StringCchPrintfW(status, ARRAYSIZE(status),
                             L"The LinkLock driver is restarting - %s is linked as soon as it is back.", who);
        }
        else
        {
            StringCchPrintfW(status, ARRAYSIZE(status),
                             L"LinkLock could not be turned on for %s - see lktray.log.", who);
        }
        break;
    }
    case Op::Unlink:
        StringCchPrintfW(status, ARRAYSIZE(status), L"LinkLock off for %s.", who);
        break;
    case Op::UnlinkAll:
        StringCchPrintfW(status, ARRAYSIZE(status),
                         L"Every virtual display was removed, and LinkLock is off for every display - "
                         L"'Turn LinkLock on' starts one again.");
        break;
    case Op::Release:
        StringCchPrintfW(status, ARRAYSIZE(status), L"Virtual display t=%u was removed.", picked);
        break;
    case Op::AddVirtual:
        StringCchPrintfW(status, ARRAYSIZE(status),
                         ok ? L"Virtual display added - %u are on the desktop now."
                            : L"No virtual display was added - see lktray.log.",
                         CountLinklockDisplays());
        break;
    default:
        status[0] = L'\0';
        break;
    }
    SetStatus(status);

    InvalidateRect(h, nullptr, TRUE);
    for (int i = 0; i < 5; i++) { EnableWindow(GetDlgItem(h, ids[i]), TRUE); }
}

// -------------------------------------------------------------- window procedure

// One row of a combobox - either a row in the opened list, or (itemID -1) the closed box showing the
// selected row. The system draws these with system colours, which in a dark window means pale rows and
// text that disappears into them, so the row is filled and written from the palette instead.
static void DrawComboRow(const DRAWITEMSTRUCT* dis)
{
    HDC dc = dis->hDC;
    const RECT rc = dis->rcItem;
    int idx = dis->itemID;
    if (idx < 0) { idx = (int)SendMessageW(dis->hwndItem, CB_GETCURSEL, 0, 0); }

    wchar_t text[96] = L"";
    int len = (int)SendMessageW(dis->hwndItem, CB_GETLBTEXTLEN, idx, 0);
    if (len > 0 && len < (int)ARRAYSIZE(text))
    {
        SendMessageW(dis->hwndItem, CB_GETLBTEXT, idx, (LPARAM)text);
    }

    const bool closed = (dis->itemID < 0);
    const bool hot = (dis->itemState & ODS_SELECTED) != 0;
    COLORREF face = gPal.dark ? gPal.panel : RGB(255, 255, 255);
    COLORREF ink = gPal.ink;
    if (hot) { face = gPal.accentText; ink = RGB(255, 255, 255); }

    HBRUSH brush = CreateSolidBrush(face);
    FillRect(dc, &rc, brush);
    DeleteObject(brush);

    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, ink);
    HFONT f = gFont ? gFont : (HFONT)SendMessageW(dis->hwndItem, WM_GETFONT, 0, 0);
    HFONT oldf = f ? (HFONT)SelectObject(dc, f) : nullptr;
    RECT t = rc;
    t.left += S(dis->hwndItem, 8);
    t.right -= S(dis->hwndItem, 24);       // the arrow at the right end is still the system's
    DrawTextW(dc, text, -1, &t, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    if (oldf) { SelectObject(dc, oldf); }

    if (closed)
    {
        HPEN pen = CreatePen(PS_SOLID, 1, gPal.edge);
        HPEN oldpen = (HPEN)SelectObject(dc, pen);
        HBRUSH oldbr = (HBRUSH)SelectObject(dc, GetStockObject(NULL_BRUSH));
        Rectangle(dc, rc.left, rc.top, rc.right, rc.bottom);
        SelectObject(dc, oldpen);
        SelectObject(dc, oldbr);
        DeleteObject(pen);
    }
}

// -------------------------------------------------------------- animation
//
// Hover and the tab pill ease towards where they should be over about 150 ms instead of jumping. One
// timer drives all of it and stops as soon as nothing is moving, so an idle window costs nothing.

static void StartAnim(void)
{
    if (gAnimOn || gUi == nullptr) { return; }
    gAnimOn = (SetTimer(gUi, kAnimTimer, 15, nullptr) != 0);
    gAnimLast = GetTickCount64();
}

static bool Approach(float* v, float target, float step)
{
    if (*v == target) { return false; }
    if (*v < target) { *v = (*v + step > target) ? target : *v + step; }
    else { *v = (*v - step < target) ? target : *v - step; }
    return true;
}

static void StepAnim(HWND h)
{
    ULONGLONG now = GetTickCount64();
    float dt = (float)(now - gAnimLast);
    gAnimLast = now;
    if (dt <= 0.0f) { dt = 15.0f; }
    if (dt > 60.0f) { dt = 60.0f; }
    float step = dt / 150.0f;
    bool canvas = false, header = false, any = false;
    for (int i = 0; i < 24; i++)
    {
        if (Approach(&gTileAnim[i], (i == gHoverTile) ? 1.0f : 0.0f, step)) { canvas = true; }
    }
    // The pill eases out: fast at first, settling into place.
    float target = (float)gTab;
    if (gTabPos != target)
    {
        float d = target - gTabPos;
        float move = d * (step * 3.0f > 1.0f ? 1.0f : step * 3.0f);
        if (fabsf(d) < 0.01f || fabsf(move) >= fabsf(d)) { gTabPos = target; }
        else { gTabPos += move; }
        header = true;
    }
    for (int i = 0; i < gFlatN; i++)
    {
        if (Approach(&gFlat[i].hotA, gFlat[i].hot ? 1.0f : 0.0f, step))
        {
            InvalidateRect(gFlat[i].hwnd, nullptr, FALSE);
            any = true;
        }
    }
    if (canvas || header) { InvalidateRect(h, nullptr, FALSE); }
    if (!canvas && !header && !any)
    {
        KillTimer(h, kAnimTimer);
        gAnimOn = false;
    }
}

static LRESULT CALLBACK UiProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_CTLCOLORLISTBOX:
        // The list part of a dropdown: its scroll bar and the strip behind the owner-drawn rows come
        // from here, so an unhandled white frame does not sit around the dark rows.
        SetTextColor((HDC)wp, gPal.ink);
        SetBkColor((HDC)wp, gPal.dark ? gPal.panel : RGB(255, 255, 255));
        return (LRESULT)BgBrush();

    case WM_CTLCOLORSTATIC:
        // A STATIC control answers for its own colours; left alone it draws its label in dark ink on
        // a white card in the middle of a dark window.
        SetTextColor((HDC)wp, gPal.ink);
        SetBkColor((HDC)wp, gPal.bg);
        return (LRESULT)BgBrush();

    case WM_SETTINGCHANGE:
        // "ImmersiveColorset" is what the colors page broadcasts; "Themes" and "ThemeChanged" catch
        // the same switch going through the settings page and the older applet.
        if (lp != 0 &&
            (_wcsicmp((const wchar_t*)lp, L"ImmersiveColorset") == 0 ||
             _wcsicmp((const wchar_t*)lp, L"Themes") == 0 ||
             _wcsicmp((const wchar_t*)lp, L"ThemeChanged") == 0))
        {
            ReskinWindow(h);
        }
        return 0;

    case WM_DRAWITEM:
    {
        // Every button in the window is owner-drawn, so this is where the two faces are chosen. The
        // check box is named by id because the style's type bits went to BS_OWNERDRAW and no longer
        // say what kind of control it is.
        const DRAWITEMSTRUCT* dis = (const DRAWITEMSTRUCT*)lp;
        if (dis->CtlType == ODT_COMBOBOX) { DrawComboRow(dis); return TRUE; }
        if (dis->CtlType == ODT_BUTTON)
        {
            bool framed = BeginFrame(dis->hDC, dis->rcItem, SurfaceBehind((int)dis->CtlID));
            if (dis->CtlID == IDC_CHK_AUTOSTART) { DrawFlatCheck(dis); }
            else { DrawFlatButton(dis); }
            if (framed) { EndFrame(); }
            return TRUE;
        }
        break;
    }

    case WM_TIMER:
        if (wp == kAnimTimer) { StepAnim(h); return 0; }
        break;

    case WM_CREATE:
        gUi = h;
        gTabPos = (float)gTab;
        MakeFonts(h);
        MakeMark(h);        // title bar, taskbar and the header row all take the logo from here
        CreateControls(h);
        FillCombos(h);      // an empty dropdown cannot be chosen from; the page looks alive but is not
        Reload();
        Layout(h);
        return 0;

    case WM_SIZE:
        Layout(h);
        InvalidateRect(h, nullptr, TRUE);
        return 0;

    case WM_DPICHANGED:
    {
        const RECT* sug = (const RECT*)lp;
        SetWindowPos(h, nullptr, sug->left, sug->top,
                     sug->right - sug->left, sug->bottom - sug->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        MakeFonts(h);
        MakeMark(h);
        Layout(h);
        InvalidateRect(h, nullptr, TRUE);
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;          // the whole client area is painted below: erasing would flicker

    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT cl;
        GetClientRect(h, &cl);

        HDC mem = CreateCompatibleDC(dc);
        HBITMAP bmp = CreateCompatibleBitmap(dc, cl.right, cl.bottom);
        HBITMAP oldb = (HBITMAP)SelectObject(mem, bmp);

        bool framed = BeginFrame(mem, cl, gPal.bg);
        if (!framed)
        {
            HBRUSH bg = CreateSolidBrush(gPal.bg);
            FillRect(mem, &cl, bg);
            DeleteObject(bg);
        }

        // The panel list comes from the last Reload: opening the window, finishing an action and
        // WM_DISPLAYCHANGE each do one. Re-reading it here would start `lkctl display panels` on
        // every repaint, which is what made the window labour while a dropdown was opening.
        DrawTabs(mem);
        // One hairline under the header row. It separates the pages from the tabs without drawing a
        // box around the window, which is what makes the top of the window read as a header.
        Hair(mem, gPal.panelEdge, cl.left, gTabRect[0].bottom + S(h, 8), cl.right,
             gTabRect[0].bottom + S(h, 8));
        if (gTab == 0) { DrawLinkPage(mem); } else { DrawVirtPage(mem); }
        DrawBrand(mem, cl);   // after the page: the details column starts in the same band

        if (g_view)
        {
            // The band to the right of the tab buttons belongs to the page, so the note stops at the
            // canvas edge instead of running under the detail column's heading - and keeps a little
            // air on the Virtual displays page, where the canvas is the whole window. There it also
            // stops short of the brand at the right end of the header row.
            int bx = gTabRect[1].right + S(h, 14);
            int right = gCanvas.right;
            if (gBrandLeft > bx && gBrandLeft - S(h, 12) < right) { right = gBrandLeft - S(h, 12); }
            Text(mem, bx, gTabRect[0].top + S(h, 4), right - bx - S(h, 10), gFontSmall,
                 gPal.muted,
                 DT_RIGHT | DT_WORDBREAK,
                 L"Read-only view - this window changes nothing. "
                 L"Use LinkLock in the notification area to change settings.");
        }

        if (framed)
        {
            EndFrame();
            // The mark is an icon, which GDI draws best; it goes on top once the frame is closed.
            if (gMark != nullptr && gMarkPx > 0)
            {
                DrawIconEx(mem, gMarkX, gMarkY, gMark, gMarkPx, gMarkPx, 0, nullptr, DI_NORMAL);
            }
        }
        BitBlt(dc, 0, 0, cl.right, cl.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, oldb);
        DeleteObject(bmp);
        DeleteDC(mem);
        EndPaint(h, &ps);
        return 0;
    }

    case WM_MOUSEMOVE:
    {
        // The tiles are drawn, not controls, so the pointer is the only thing that can say "this one
        // is the one you would click". A ring on the tile and a hand cursor, and nothing else: a
        // tile that follows the mouse around the window with a glow is a toy.
        POINT pt = { (short)LOWORD(lp), (short)HIWORD(lp) };
        int hit = -1;
        if (gTab == 0) { hit = HitTile(pt); }
        else
        {
            for (int i = 0; i < gVirtRowN; i++)
            {
                if (PtInRect(&gVirtRowRect[i], pt)) { hit = i; break; }
            }
        }
        if (hit != gHoverTile)
        {
            gHoverTile = hit;
            StartAnim();
            InvalidateRect(h, nullptr, FALSE);
        }
        if (!gHoverTracked)
        {
            TRACKMOUSEEVENT tm = { sizeof(tm), TME_LEAVE, h, 0 };
            gHoverTracked = (TrackMouseEvent(&tm) != FALSE);
        }
        if (hit >= 0) { SetCursor(LoadCursorW(nullptr, IDC_HAND)); return TRUE; }
        return 0;
    }

    case WM_MOUSELEAVE:
        gHoverTracked = false;
        if (gHoverTile >= 0)
        {
            gHoverTile = -1;
            StartAnim();
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;

    case WM_LBUTTONDOWN:
    {
        POINT pt = { (short)LOWORD(lp), (short)HIWORD(lp) };
        for (int t = 0; t < 2; t++)
        {
            if (PtInRect(&gTabRect[t], pt))
            {
                gTab = t;
                StartAnim();
                Reload();
                Layout(h);
                InvalidateRect(h, nullptr, TRUE);
                return 0;
            }
        }
        if (gTab == 0)
        {
            // Back to front: tiles are painted in list order, so where two overlap the one drawn last
            // (and therefore the one the user sees under the pointer) is the one that must win. A
            // 1080p panel in front of a 4K panel is otherwise unreachable.
            {
                int i = HitTile(pt);
                if (i >= 0)
                {
                    gSelId = gPanels[gTileHit[i]].id;
                    RecomputeSelMirror();
                    Layout(h);
                    InvalidateRect(h, nullptr, TRUE);
                    return 0;
                }
            }
        }
        else
        {
            for (int i = 0; i < gVirtRowN; i++)
            {
                if (PtInRect(&gVirtRowRect[i], pt))
                {
                    int idx = -1;
                    for (UINT k = 0, r = 0; k < gPanelCount; k++)
                    {
                        if (!gPanels[k].linklock) { continue; }
                        if (r == (UINT)i) { idx = (int)k; break; }
                        r++;
                    }
                    if (idx >= 0)
                    {
                        gSelId = gPanels[idx].id;
                        RecomputeSelMirror();
                        Layout(h);
                        InvalidateRect(h, nullptr, TRUE);
                    }
                    return 0;
                }
            }
        }
        return 0;
    }

    // Tiles are drawn, not controls, so keyboard access has to be wired by hand. Arrow keys walk the
    // same tile list the pointer uses; Ctrl+Tab switches page.
    case WM_KEYDOWN:
    {
        if (wp == VK_TAB && (GetKeyState(VK_CONTROL) & 0x8000) != 0)
        {
            gTab = (gTab == 0) ? 1 : 0;
            Reload();
            Layout(h);
            InvalidateRect(h, nullptr, TRUE);
            return 0;
        }
        if (gTab != 0 || gTileN == 0) { return 0; }
        int dir = 0;
        if (wp == VK_RIGHT || wp == VK_DOWN) { dir = 1; }
        else if (wp == VK_LEFT || wp == VK_UP) { dir = -1; }
        if (dir == 0) { return 0; }

        int at = -1;
        for (int i = 0; i < gTileN; i++) { if (gPanels[gTileHit[i]].id == gSelId) { at = i; break; } }
        at = (at < 0) ? 0 : (at + dir + gTileN) % gTileN;
        gSelId = gPanels[gTileHit[at]].id;
        Reload();
        Layout(h);
        InvalidateRect(h, nullptr, TRUE);
        return 0;
    }

    case WM_COMMAND:
        switch (LOWORD(wp))
        {
        case IDC_BTN_LINK:      RunOp(h, Op::Link);      return 0;
        case IDC_BTN_UNLINK:    RunOp(h, Op::Unlink);    return 0;
        case IDC_BTN_UNLINKALL: RunOp(h, Op::UnlinkAll); return 0;
        case IDC_ADD_VIRT:      RunOp(h, Op::AddVirtual); return 0;
        case IDC_DEL_VIRT:      RunOp(h, Op::Release);   return 0;

        case IDC_CHK_AUTOSTART:
        {
            bool on = (Button_GetCheck(GetDlgItem(h, IDC_CHK_AUTOSTART)) == BST_CHECKED);
            AutoStartSet(on);
            Button_SetCheck(GetDlgItem(h, IDC_CHK_AUTOSTART),
                            AutoStartGet() ? BST_CHECKED : BST_UNCHECKED);
            return 0;
        }
        }
        return 0;

    case WM_CLOSE:
        DestroyWindow(h);
        // A --view process has no tray icon to fall back to, so closing this window is the end of it.
        if (g_view) { PostQuitMessage(0); }
        return 0;

    case WM_DESTROY:
        gUi = nullptr;
        if (gFont != nullptr) { DeleteObject(gFont); gFont = nullptr; }
        if (gFontSmall != nullptr) { DeleteObject(gFontSmall); gFontSmall = nullptr; }
        if (gFontBig != nullptr) { DeleteObject(gFontBig); gFontBig = nullptr; }
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

// -------------------------------------------------------------- entry points the tray uses

void UiShow(void)
{
    if (gUi == nullptr)
    {
        // The uxtheme app mode goes first, before comctl32 is initialised and before the palette is
        // read for the controls: comctl32 remembers the mode it was started with.
        MakePalette();
        EnableDarkControls(gPal.dark);
        EnsureCommonControls();

        WNDCLASSEXW wc = {};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = UiProc;
        wc.hInstance = g_hInst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kUiClass;
        RegisterClassExW(&wc);

        UINT dpi = GetDpiForSystem();
        gUi = CreateWindowExW(0, kUiClass,
                              g_view ? L"LinkLock " LK_VERSION_LABEL_W L" - read-only"
                                     : L"LinkLock " LK_VERSION_LABEL_W,
                              WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                              CW_USEDEFAULT, CW_USEDEFAULT,
                              MulDiv(1060, (int)dpi, 96), MulDiv(700, (int)dpi, 96),
                              nullptr, nullptr, g_hInst, nullptr);
        if (gUi == nullptr)
        {
            Log(L"the LinkLock window could not be created (%lu)", (DWORD)GetLastError());
            return;
        }

        // A dark window wants a dark frame; the DWM does not infer that for a plain Win32 window.
        ApplyFrameTheme(gUi);
        AllowDarkFrame(gUi, gPal.dark);
    }

    ShowWindow(gUi, SW_SHOW);
    SetForegroundWindow(gUi);
    Reload();
    Layout(gUi);
    InvalidateRect(gUi, nullptr, TRUE);
}

bool UiIsOpen(void) { return (gUi != nullptr) && IsWindowVisible(gUi); }

void UiRefresh(void)
{
    if (gUi == nullptr || !IsWindowVisible(gUi)) { return; }
    // The status line reports the last click. Once the set of displays changes (a cable pulled, a
    // LinkLock display removed) it describes a desktop that is gone, so it is cleared.
    UINT32 before = 0, after = 0;
    for (UINT i = 0; i < gPanelCount; i++) { before = before * 31u + gPanels[i].id; }
    Reload();
    for (UINT i = 0; i < gPanelCount; i++) { after = after * 31u + gPanels[i].id; }
    if (before != after) { gStatus[0] = L'\0'; }
    Layout(gUi);
    InvalidateRect(gUi, nullptr, FALSE);     // the page paints every pixel; no erase, no blink
}

void UiClose(void)
{
    if (gUi != nullptr) { DestroyWindow(gUi); }
    gUi = nullptr;
}
