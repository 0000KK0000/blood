// Native test for pkg/ui/desktop/win/desktop_win.c against a real pkg/ui window (shell_win.c).
// The taskbar is replaced by a recorder, so nothing reaches the user's desktop but a short-lived window.
// Argument `live` calls the real taskbar instead and shows a badge for a few seconds.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef COBJMACROS
#define COBJMACROS
#endif
#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include "ui_win.h"

static bool g_live = false;

// ---- Recording ITaskbarList3 ----
typedef struct {
    uint32_t calls;
    uint32_t clears;
    HWND     hwnd;
    wchar_t  desc[64];
    int      size;
    uint32_t corner;  // Top-left pixel (must be 0x00000000 premultiplied transparent)
    uint32_t edge;    // Topmost pixel of the disc's middle column
    uint32_t center;  // Center pixel
    uint32_t light;   // Near-white opaque pixels, i.e. glyph ink
} TaskbarLog;
static TaskbarLog g_bar;

static HRESULT STDMETHODCALLTYPE bar_query(ITaskbarList3 *t, REFIID iid, void **out) {
    (void)iid;
    *out = t;
    return S_OK;
}
static ULONG STDMETHODCALLTYPE bar_ref(ITaskbarList3 *t) { (void)t; return 1u; }
static HRESULT STDMETHODCALLTYPE bar_init(ITaskbarList3 *t) { (void)t; return S_OK; }
static HRESULT STDMETHODCALLTYPE bar_overlay(ITaskbarList3 *t, HWND hwnd, HICON icon, LPCWSTR desc) {
    (void)t;
    g_bar.calls++;
    g_bar.hwnd = hwnd;
    if (icon == NULL) {
        g_bar.clears++;
        return S_OK;
    }
    (void)wcsncpy_s(g_bar.desc, ARRAYSIZE(g_bar.desc), desc ? desc : L"", _TRUNCATE);
    ICONINFO ii = { 0 };
    if (!GetIconInfo(icon, &ii)) return E_FAIL;
    BITMAP bm = { 0 };
    static uint32_t px[256 * 256];
    if (GetObjectW(ii.hbmColor, sizeof(bm), &bm) != 0 && bm.bmWidth > 0 && bm.bmWidth <= 256) {
        int n = bm.bmWidth;
        BITMAPINFO bi = { .bmiHeader = {
            .biSize = sizeof(BITMAPINFOHEADER), .biWidth = n, .biHeight = -n, .biPlanes = 1, .biBitCount = 32,
        } };
        HDC dc = GetDC(NULL);
        (void)GetDIBits(dc, ii.hbmColor, 0u, (UINT)n, px, &bi, DIB_RGB_COLORS);
        (void)ReleaseDC(NULL, dc);
        g_bar.size = n;
        g_bar.corner = px[0];
        g_bar.edge = px[n / 2];
        g_bar.center = px[(n / 2) * n + (n / 2)];
        g_bar.light = 0u;
        for (int i = 0; i < n * n; i++) {
            if ((px[i] >> 24) == 255u && ((px[i] >> 8) & 255u) > 180u && (px[i] & 255u) > 180u) g_bar.light++;
        }
    }
    (void)DeleteObject(ii.hbmColor);
    (void)DeleteObject(ii.hbmMask);
    return S_OK;
}
static ITaskbarList3Vtbl g_bar_vtbl = {
    .QueryInterface = bar_query, .AddRef = bar_ref, .Release = bar_ref,
    .HrInit = bar_init, .SetOverlayIcon = bar_overlay,
};
static ITaskbarList3 g_bar_obj = { &g_bar_vtbl };

static HRESULT smoke_co_create(REFCLSID cls, IUnknown *outer, DWORD ctx, REFIID iid, void **out) {
    if (!g_live && IsEqualCLSID(cls, &CLSID_TaskbarList)) {
        *out = &g_bar_obj;
        return S_OK;
    }
    return CoCreateInstance(cls, outer, ctx, iid, out);
}

#define CoCreateInstance smoke_co_create
#include "desktop_win.c"
#undef CoCreateInstance

static int32_t set_badge(const char *s) {
    return blood_ui_desktop_set_dock_badge(s != NULL, (const uint8_t *)s, s != NULL ? strlen(s) : 0u);
}

static uint64_t open_window(uint64_t flags) {
    static const uint8_t title[] = "Blood desktop smoke";
    return blood_ui_open(320uLL, 200uLL, title, sizeof(title) - 1u, UI_WINDOW_STANDARD | flags);
}

static void pump(uint64_t host, DWORD ms) {
    HostEvent evs[8];
    ULONGLONG end = GetTickCount64() + ms;
    while (GetTickCount64() < end) (void)blood_ui_poll(host, 20uLL, evs, 8uLL);
}

static bool test_badge(void) {
    // Input validation runs before the no-window check.
    static const uint8_t bad_utf8[2] = { 0xFFu, 0xFEu };
    static const uint8_t nul_txt[3] = { 'a', 0u, 'b' };
    bool invalid_ok = blood_ui_desktop_set_dock_badge(0u, (const uint8_t *)"1", 1u) == BLOOD_DESKTOP_ERR_INVALID_ARG
                   && blood_ui_desktop_set_dock_badge(1u, bad_utf8, sizeof(bad_utf8)) == BLOOD_DESKTOP_ERR_INVALID_ARG
                   && blood_ui_desktop_set_dock_badge(1u, nul_txt, sizeof(nul_txt)) == BLOOD_DESKTOP_ERR_INVALID_ARG;

    bool no_app = set_badge("1") == BLOOD_DESKTOP_ERR_NO_APP
               && set_badge(NULL) == BLOOD_DESKTOP_ERR_NO_APP;
    uint64_t hidden = open_window(UI_WINDOW_START_HIDDEN);
    no_app = no_app && hidden != 0uLL && set_badge("1") == BLOOD_DESKTOP_ERR_NO_APP && g_bar.calls == 0u;
    (void)blood_ui_close(hidden);

    // WS_EX_NOACTIVATE (UI_WINDOW_NO_KEY) without WS_EX_APPWINDOW has no taskbar button.
    uint64_t nokey = open_window(UI_WINDOW_NO_KEY);
    no_app = no_app && nokey != 0uLL && set_badge("1") == BLOOD_DESKTOP_ERR_NO_APP && g_bar.calls == 0u;
    (void)blood_ui_close(nokey);

    uint64_t host = open_window(0uLL);
    if (host == 0uLL) {
        printf("smoke_desktop_win[badge]: blood_ui_open failed -> FAILED\n");
        return false;
    }
    HWND hwnd = (HWND)ui_win_hwnd_for_host(host);
    memset(&g_bar, 0, sizeof(g_bar));

    bool set = set_badge("7") == BLOOD_DESKTOP_OK && g_bar.calls == 1u && g_bar.hwnd == hwnd
            && wcscmp(g_bar.desc, L"7") == 0;
    UINT dpi = GetDpiForWindow(hwnd);
    if (dpi < 48u) dpi = 96u;
    bool size = g_bar.size == GetSystemMetricsForDpi(SM_CXSMICON, dpi);
    // Premultiplied transparent corner, antialiased red-dominant rim, and white glyph ink inside.
    bool disc = g_bar.corner == 0u && (g_bar.edge >> 24) > 128u
             && ((g_bar.edge >> 16) & 0xFFu) > ((g_bar.edge >> 8) & 0xFFu);
    bool ink = g_bar.light > 0u;
    bool three = set_badge("99+") == BLOOD_DESKTOP_OK && g_bar.light > 0u;
    bool wide = set_badge("a label far too long") == BLOOD_DESKTOP_OK && g_bar.light == 0u
             && g_bar.center == 0xFFC42B1Cu
             && wcscmp(g_bar.desc, L"a label far too long") == 0;
    // Label above DESKTOP_BADGE_MAX_DRAW_WCHARS skips GDI measurement and renders a plain dot.
    char huge[256];
    memset(huge, 'i', sizeof(huge) - 1u);
    huge[sizeof(huge) - 1u] = '\0';
    bool huge_ok = set_badge(huge) == BLOOD_DESKTOP_OK && g_bar.light == 0u && g_bar.center == 0xFFC42B1Cu;
    uint32_t before = g_bar.clears;
    bool clear = set_badge("") == BLOOD_DESKTOP_OK && set_badge(NULL) == BLOOD_DESKTOP_OK && g_bar.clears == before + 2u;

    DWORD gdi0 = GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS);
    DWORD user0 = GetGuiResources(GetCurrentProcess(), GR_USEROBJECTS);
    for (int i = 0; i < 200; i++) (void)set_badge((i & 1) != 0 ? "12" : "3");
    long gdi = (long)GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS) - (long)gdi0;
    long user = (long)GetGuiResources(GetCurrentProcess(), GR_USEROBJECTS) - (long)user0;
    (void)blood_ui_close(host);

    // Allows a few cached objects, far below the 200 icons drawn.
    bool ok = invalid_ok && no_app && set && size && disc && ink && three && wide && huge_ok && clear
           && gdi < 10 && user < 10;
    printf("smoke_desktop_win[badge]: invalid=%d no_app=%d set=%d size=%d disc=%d ink=%d three=%d wide=%d huge=%d clear=%d gdi=%ld user=%ld -> %s\n",
           invalid_ok, no_app, set, size, disc, ink, three, wide, huge_ok, clear, gdi, user, ok ? "ok" : "FAILED");
    return ok;
}

static bool run_live(void) {
    uint64_t host = open_window(0uLL);
    if (host == 0uLL) return false;
    pump(host, 1500u);
    int32_t badge = set_badge("7");
    printf("smoke_desktop_win[live]: badge=%d\n", badge);
    (void)fflush(stdout);
    pump(host, 5000u);
    int32_t cleared = set_badge(NULL);
    pump(host, 1000u);
    (void)blood_ui_close(host);
    printf("smoke_desktop_win[live]: cleared=%d\n", cleared);
    return badge == BLOOD_DESKTOP_OK && cleared == BLOOD_DESKTOP_OK;
}

int main(int argc, char **argv) {
    g_live = argc > 1 && strcmp(argv[1], "live") == 0;
    bool ok = g_live ? run_live() : test_badge();
    printf("smoke_desktop_win: overall -> %s\n", ok ? "ok" : "FAILED");
    return ok ? 0 : 1;
}