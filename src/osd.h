// osd.h - tiny on-screen text ("NR: centre only") shown for a few seconds.
//
// A topmost, click-through, no-activate layered popup window on its own thread,
// placed near the top of the game window's centre screen (the middle third of a
// triple-wide window). Nothing exists until the first OsdShow(); after that the
// thread sleeps in GetMessage and the window is hidden, so it costs nothing
// while not shown. While shown, DWM composes it over the borderless game window.
//
// Use: OsdShow(L"NR: centre only", gameHwnd, 2000);
// Define OSD_CLASS_NAME before including to give the window class its own name.
#pragma once
#include <windows.h>
#include <wchar.h>

#ifndef OSD_CLASS_NAME
#define OSD_CLASS_NAME L"evo_dlss_osd"
#endif

namespace osd
{
static const UINT WM_OSD_SHOW = WM_APP + 1;
static const UINT_PTR TIMER_HIDE = 1;

struct Request
{
    wchar_t text[96];
    RECT target;   // game window rect (screen coordinates)
    UINT ms;
};

static volatile LONG g_started = 0;
static volatile DWORD g_threadId = 0;
static HANDLE g_ready = nullptr;
static Request g_pending;            // guarded by g_lock
static CRITICAL_SECTION g_lock;
static wchar_t g_text[96] = L"";
static HFONT g_font = nullptr;

static LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc;
        GetClientRect(h, &rc);
        HBRUSH bg = CreateSolidBrush(RGB(16, 16, 16));
        FillRect(dc, &rc, bg);
        DeleteObject(bg);
        HGDIOBJ old = SelectObject(dc, g_font);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(240, 240, 240));
        DrawTextW(dc, g_text, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(dc, old);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_TIMER:
        if (wp == TIMER_HIDE)
        {
            KillTimer(h, TIMER_HIDE);
            ShowWindow(h, SW_HIDE);
        }
        return 0;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_NCHITTEST:
        return HTTRANSPARENT;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static DWORD WINAPI Thread(LPVOID)
{
    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc = {sizeof(wc)};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.lpszClassName = OSD_CLASS_NAME;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassExW(&wc);
    HWND h = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                             wc.lpszClassName, L"", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, inst, nullptr);
    if (h)
        SetLayeredWindowAttributes(h, 0, 215, LWA_ALPHA);
    MSG m;
    PeekMessageW(&m, nullptr, 0, 0, PM_NOREMOVE);   // make sure the queue exists before we say ready
    SetEvent(g_ready);
    while (GetMessageW(&m, nullptr, 0, 0) > 0)
    {
        if (m.message == WM_OSD_SHOW && h)
        {
            Request r;
            EnterCriticalSection(&g_lock);
            r = g_pending;
            LeaveCriticalSection(&g_lock);
            wcsncpy_s(g_text, r.text, _TRUNCATE);

            // Centre screen: middle third of a triple-wide window, else the whole window.
            int x0 = r.target.left, x1 = r.target.right, y0 = r.target.top, y1 = r.target.bottom;
            if (x1 - x0 <= 0 || y1 - y0 <= 0)
            {
                x0 = 0, y0 = 0, x1 = GetSystemMetrics(SM_CXSCREEN), y1 = GetSystemMetrics(SM_CYSCREEN);
            }
            int w = x1 - x0, hgt = y1 - y0;
            if (w >= hgt * 5 / 2)
            {
                x0 = x0 + w / 3;
                x1 = x0 + w / 3;
                w = x1 - x0;
            }
            int fontPx = hgt / 30;
            if (fontPx < 20)
                fontPx = 20;
            if (g_font)
                DeleteObject(g_font);
            g_font = CreateFontW(-fontPx, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                 CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
            HDC dc = GetDC(h);
            HGDIOBJ old = SelectObject(dc, g_font);
            SIZE sz = {0, 0};
            GetTextExtentPoint32W(dc, g_text, (int)wcslen(g_text), &sz);
            SelectObject(dc, old);
            ReleaseDC(h, dc);
            int bw = sz.cx + fontPx * 2, bh = sz.cy + fontPx;
            int bx = x0 + (w - bw) / 2, by = y0 + hgt / 8;
            SetWindowPos(h, HWND_TOPMOST, bx, by, bw, bh, SWP_NOACTIVATE | SWP_SHOWWINDOW);
            InvalidateRect(h, nullptr, TRUE);
            SetTimer(h, TIMER_HIDE, r.ms ? r.ms : 2000, nullptr);
            continue;
        }
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    return 0;
}

// Shows text for ms milliseconds on the centre screen of 'game' (may be null).
// Cheap to call from any thread; the first call starts the OSD thread.
static void OsdShow(const wchar_t *text, HWND game, UINT ms)
{
    if (InterlockedCompareExchange(&g_started, 1, 0) == 0)
    {
        InitializeCriticalSection(&g_lock);
        g_ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        DWORD tid = 0;
        HANDLE t = CreateThread(nullptr, 64 * 1024, Thread, nullptr, 0, &tid);
        if (t)
        {
            CloseHandle(t);
            WaitForSingleObject(g_ready, 1000);
            g_threadId = tid;
        }
    }
    if (!g_threadId)
        return;
    Request r = {};
    wcsncpy_s(r.text, text, _TRUNCATE);
    if (!game || !GetWindowRect(game, &r.target))
        SetRectEmpty(&r.target);
    r.ms = ms;
    EnterCriticalSection(&g_lock);
    g_pending = r;
    LeaveCriticalSection(&g_lock);
    PostThreadMessageW(g_threadId, WM_OSD_SHOW, 0, 0);
}
} // namespace osd
