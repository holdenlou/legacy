#ifndef DAVM_X86LINUX_DISPLAY_H
#define DAVM_X86LINUX_DISPLAY_H

#include <stdint.h>

/* The host display service of the x86linux platform: PIXEL (msg 1) and
 * PIXEL_FLUSH (msg 9), the same two services the ATmega328 port answers with its
 * SSD1306. All three calls are safe from any thread and never block on the
 * window system: the dots are queued and a separate thread owns the window. */
#ifdef __cplusplus
extern "C" {
#endif

/* Queue one dot of a 128x64 canvas; colour is RGB565 (0 = erase). The first
 * call opens the shared window. */
void davm_display_pixel(uint16_t x, uint16_t y, uint16_t color);

/* PIXEL_FLUSH: put the dots queued so far on the window now. */
void davm_display_present(void);

/* DISPLAY (msg 13) SETMODE: resize the shared canvas (default 128x64, 1..1024
 * per side). Clears it; an open window re-opens at the new size on the next
 * tick, and a SETMODE that arrives before the first PIXEL just sets the size
 * the window will open with. */
void davm_display_setmode(uint16_t w, uint16_t h);

/* Close the window and stop the drawing thread (registered atexit, and safe to
 * call directly). */
void davm_display_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif /* DAVM_X86LINUX_DISPLAY_H */
