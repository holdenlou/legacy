/*
 * Display_win.cpp - the x86linux host display service (PIXEL msg 1,
 * PIXEL_FLUSH msg 9, DISPLAY msg 13 SETMODE) on Win32, without Qt.
 *
 * The guest's display is the panel the ATmega328 port drives: a bitmap where
 * every dot carries an RGB565 colour. Here that panel is one HWND:
 *
 *   - no window until the first PIXEL arrives, so a program that never draws
 *     never pays for one;
 *   - ONE window serves every VM of the process: the dots of all VMs land in one
 *     shared canvas, exactly like the board's single panel;
 *   - the window and its message loop live on this file's own thread, so
 *     davm_display_pixel() only stores the dot under a short mutex and returns -
 *     the host service, and with it the VM that sent the message, never touches
 *     the window thread.
 *
 * PIXEL_FLUSH is the ONLY moment the window changes: the dots go to a back
 * buffer (fb) and are copied into the displayed frame (shown) atomically when
 * the flush arrives, so a guest that erases the old picture dot by dot and then
 * draws the new one still shows whole frames.
 *
 * The canvas starts at the board's 128x64; SETMODE resizes it.
 */
#include "Display.h"

#include <pthread.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

extern "C" void davm_display_shutdown(void);

namespace {

const int kDefWidth  = 128;
const int kDefHeight = 64;
const int kMaxSide   = 1024;
const int kPumpMs    = 16;

struct Shared {
    pthread_mutex_t mtx;
    pthread_t       tid;
    bool            started;
    bool            stop;
    bool            present;
    bool            resized;
    int             w, h;
    uint32_t       *fb;
    uint32_t       *shown;
};

Shared        g;
pthread_once_t g_once = PTHREAD_ONCE_INIT;

/* DAVM_DISPLAY_DUMP=<file>: rewrite a binary PPM (P6) on every PIXEL_FLUSH, so
 * a headless run can be compared pixel by pixel with the board's frames. */
char g_dump[512];
bool g_no_window;

void ensure_buffers_locked(int w, int h)
{
    const size_t n = (size_t)w * (size_t)h;
    uint32_t *fb    = (uint32_t *)calloc(n, sizeof *fb);
    uint32_t *shown = (uint32_t *)calloc(n, sizeof *shown);
    if (!fb || !shown) {
        free(fb);
        free(shown);
        fprintf(stderr, "[display] out of memory for a %dx%d canvas\n", w, h);
        return;
    }
    free(g.fb);
    free(g.shown);
    g.fb    = fb;
    g.shown = shown;
    g.w     = w;
    g.h     = h;
}

void init_state(void)
{
    pthread_mutex_init(&g.mtx, nullptr);
    ensure_buffers_locked(kDefWidth, kDefHeight);
    const char *dump = getenv("DAVM_DISPLAY_DUMP");
    if (dump && dump[0]) snprintf(g_dump, sizeof g_dump, "%s", dump);
    const char *win = getenv("DAVM_DISPLAY_WINDOW");
    if (win && win[0] == 0x30 && win[1] == 0) g_no_window = true;
}

/* RGB565 -> 0xRRGGBB, the same expansion the board's driver does. */
uint32_t rgb565(uint16_t color)
{
    const uint32_t r  = ((color >> 11) & 0x1F) * 255u / 31u;
    const uint32_t g8 = ((color >> 5) & 0x3F) * 255u / 63u;
    const uint32_t b  = (color & 0x1F) * 255u / 31u;
    return (r << 16) | (g8 << 8) | b;
}

/* One dot on screen is `scale` pixels; a 128x64 panel at 6 is 768x384. */
int scale_for(int h)
{
    if (h <= 64)  return 6;
    if (h <= 128) return 4;
    if (h <= 256) return 2;
    return 1;
}

}  /* namespace */

/* ---- the window: created and used by display_thread only ------------------ */

namespace {

const char *kClass = "DavmDisplayCanvas";

HWND     g_hwnd = nullptr;
int      g_w = 0, g_h = 0;         /* the canvas size the DIB below holds */
int      g_scale = 6;
uint32_t *g_pix = nullptr;         /* the frame on screen, 0xAARRGGBB */

void ensure_dib(int w, int h)
{
    if (g_pix != nullptr && g_w == w && g_h == h) return;
    free(g_pix);
    g_pix = (uint32_t *)calloc((size_t)w * (size_t)h, sizeof *g_pix);
    g_w = w;
    g_h = h;
}

/* Copy the presented frame into the on-screen buffer. Window thread only. */
void pump(bool first)
{
    if (g_hwnd == nullptr) return;

    int w, h;
    bool fresh, resized;

    pthread_mutex_lock(&g.mtx);
    w = g.w;
    h = g.h;
    const size_t n = (size_t)w * (size_t)h;       /* every canvas change reallocates */
    fresh = g.present;
    if (fresh) g.present = false;
    resized = g.resized;
    if (resized) g.resized = false;
    ensure_dib(w, h);
    if (g_pix && g.shown && (fresh || first || resized)) memcpy(g_pix, g.shown, n * sizeof *g_pix);
    pthread_mutex_unlock(&g.mtx);

    if (resized) {
        g_scale = scale_for(h);
        SetWindowPos(g_hwnd, nullptr, 0, 0, w * g_scale, h * g_scale,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
    if (!fresh && !first && !resized) return;
    if (g_pix != nullptr && g_hwnd != nullptr) InvalidateRect(g_hwnd, nullptr, FALSE);
}

LRESULT CALLBACK CanvasProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        if (g_pix != nullptr && g_w > 0 && g_h > 0) {
            RECT rc{};
            GetClientRect(hwnd, &rc);
            BITMAPINFO bi{};
            bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bi.bmiHeader.biWidth = g_w;
            bi.bmiHeader.biHeight = -g_h;          /* top-down */
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            bi.bmiHeader.biCompression = BI_RGB;
            SetStretchBltMode(dc, COLORONCOLOR);   /* hard pixel edges */
            StretchDIBits(dc, 0, 0, rc.right - rc.left, rc.bottom - rc.top, 0, 0, g_w, g_h,
                          g_pix, &bi, DIB_RGB_COLORS, SRCCOPY);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_TIMER:
        if (wp == 1) {
            pthread_mutex_lock(&g.mtx);
            const bool stop = g.stop;
            pthread_mutex_unlock(&g.mtx);
            if (stop) {
                PostQuitMessage(0);
                return 0;
            }
            pump(false);
        }
        return 0;
    case WM_CLOSE:
        /* The window is the host's, not the guest's: closing it ends the thread
         * the way shutdown does. */
        PostQuitMessage(0);
        return 0;
    default:
        break;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

void *display_thread(void *)
{
    WNDCLASSEXA wc{};
    wc.cbSize = sizeof wc;
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = CanvasProc;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = kClass;
    RegisterClassExA(&wc);

    /* A SETMODE that arrived before the first PIXEL already changed the size. */
    pthread_mutex_lock(&g.mtx);
    const int w = g.w, h = g.h;
    pthread_mutex_unlock(&g.mtx);

    g_scale = scale_for(h);
    g_hwnd = CreateWindowExA(0, kClass, "DAVM display", WS_OVERLAPPEDWINDOW & ~(WS_THICKFRAME | WS_MAXIMIZEBOX),
                             CW_USEDEFAULT, CW_USEDEFAULT, w * g_scale, h * g_scale,
                             nullptr, nullptr, GetModuleHandleA(nullptr), nullptr);
    if (g_hwnd != nullptr) {
        /* The canvas was built at the current size: a SETMODE that arrived before
         * the first PIXEL is already satisfied. */
        pthread_mutex_lock(&g.mtx);
        g.resized = false;
        pthread_mutex_unlock(&g.mtx);
        ShowWindow(g_hwnd, SW_SHOW);
        pump(true);                       /* the empty panel that opened this window */
        SetTimer(g_hwnd, 1, (UINT)kPumpMs, nullptr);
    }

    MSG msg;
    while (GetMessageA(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }

    if (g_hwnd != nullptr) {
        KillTimer(g_hwnd, 1);
        DestroyWindow(g_hwnd);
        g_hwnd = nullptr;
    }
    free(g_pix);
    g_pix = nullptr;
    g_w = g_h = 0;
    return nullptr;
}

void start_thread(void)
{
    if (g_no_window) return;
    pthread_mutex_lock(&g.mtx);
    if (!g.started) {
        if (pthread_create(&g.tid, nullptr, display_thread, nullptr) == 0) {
            g.started = true;
            atexit(davm_display_shutdown);
        } else {
            fprintf(stderr, "[display] cannot start the drawing thread\n");
        }
    }
    pthread_mutex_unlock(&g.mtx);
}

}  /* namespace */

extern "C" void davm_display_pixel(uint16_t px, uint16_t py, uint16_t color)
{
    pthread_once(&g_once, init_state);

    pthread_mutex_lock(&g.mtx);
    const bool inside = g.fb && px < g.w && py < g.h;   /* the panel clips, like the board */
    if (inside) g.fb[(size_t)py * g.w + px] = rgb565(color);
    pthread_mutex_unlock(&g.mtx);

    if (inside) start_thread();       /* no window for a dot the canvas would drop */
}

extern "C" void davm_display_setmode(uint16_t w, uint16_t h)
{
    pthread_once(&g_once, init_state);
    if (w == 0 || h == 0 || w > kMaxSide || h > kMaxSide) {
        fprintf(stderr, "[display] SETMODE %ux%u refused (1..%d)\n", w, h, kMaxSide);
        return;
    }

    pthread_mutex_lock(&g.mtx);
    if ((int)w != g.w || (int)h != g.h) {
        ensure_buffers_locked(w, h);
        if ((int)w == g.w && (int)h == g.h) {   /* the allocation succeeded */
            g.resized = true;
            g.present = true;
            fprintf(stderr, "[display] canvas %dx%d\n", w, h);
        }
    }
    pthread_mutex_unlock(&g.mtx);
}

/* Write the front buffer as a binary PPM. Rewritten through a temp file + rename
 * so a reader never sees a half-written frame. Caller holds g.mtx. */
static void write_dump_locked(void)
{
    if (g_dump[0] == '\0') return;
    char tmp[600];
    snprintf(tmp, sizeof tmp, "%s.tmp", g_dump);
    FILE *f = fopen(tmp, "wb");
    if (!f) {
        fprintf(stderr, "[display] cannot write %s\n", tmp);
        g_dump[0] = '\0';
        return;
    }
    fprintf(f, "P6\n%d %d\n255\n", g.w, g.h);
    for (int y = 0; y < g.h; y++)
        for (int x = 0; x < g.w; x++) {
            const uint32_t p = g.shown[(size_t)y * g.w + x];   /* 0xRRGGBB */
            const unsigned char rgb[3] = { (unsigned char)(p >> 16),
                                           (unsigned char)(p >> 8),
                                           (unsigned char)p };
            fwrite(rgb, 1, 3, f);
        }
    fclose(f);
    remove(g_dump);
    rename(tmp, g_dump);
}

extern "C" void davm_display_present(void)
{
    pthread_once(&g_once, init_state);
    pthread_mutex_lock(&g.mtx);
    /* The guest is stopped in this call, so fb is a finished frame: take it now,
     * under the lock, and let the window thread paint the copy. */
    if (g.shown && g.fb) memcpy(g.shown, g.fb, (size_t)g.w * g.h * sizeof *g.shown);
    g.present = true;
    write_dump_locked();
    pthread_mutex_unlock(&g.mtx);
}

extern "C" void davm_display_shutdown(void)
{
    pthread_once(&g_once, init_state);
    pthread_mutex_lock(&g.mtx);
    const bool started = g.started;
    g.stop = true;
    pthread_mutex_unlock(&g.mtx);

    if (started) {
        pthread_join(g.tid, nullptr);
        pthread_mutex_lock(&g.mtx);
        g.started = false;
        pthread_mutex_unlock(&g.mtx);
    }
}
