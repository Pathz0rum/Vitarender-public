#include "vren_internal.h"

#include <string.h>
#include <psp2/ctrl.h>
#include <psp2/touch.h>

/*
 * VitaRender Input State & Real-Pad Abstraction.
 *
 * When a port calls vren_enable_input_intercept(<target>) in CMake,
 * vren_input_wrap.c hooks sceCtrl* and sceTouch* via -Wl,--wrap and registers
 * __real_sceCtrlPeekBufferPositive here before main(). While VitaRender's
 * in-game menu is open (or during the post-close grace window), all buttons,
 * analog sticks, and touch events returned to the game are cleanly zeroed.
 */

static volatile int g_vren_menu_open   = 0;
static volatile int g_vren_input_grace = 0;
static volatile int g_vren_touch_eat   = 0;
static bool         g_vren_touch_init  = false;

typedef int (*VrenCtrlPeekFn)(int port, SceCtrlData *pad_data, int count);
typedef int (*VrenTouchPeekFn)(SceUInt32 port, SceTouchData *pData, SceUInt32 nBufs);
static VrenCtrlPeekFn  g_real_ctrl_peek  = sceCtrlPeekBufferPositive;
static VrenTouchPeekFn g_real_touch_peek = sceTouchPeek;

void vrenInputSetRealCtrlPeek(int (*fn)(int, SceCtrlData *, int)) {
    if (fn) g_real_ctrl_peek = fn;
}

void vrenInputSetRealTouchPeek(int (*fn)(SceUInt32, SceTouchData *, SceUInt32)) {
    if (fn) g_real_touch_peek = fn;
}

void vrenInputConsumeTouch(int frames) {
    if (frames > g_vren_touch_eat) g_vren_touch_eat = frames;
}

bool vrenIsTouchBlocked(void) {
    return (g_vren_menu_open != 0) || (g_vren_input_grace > 0) || (g_vren_touch_eat > 0);
}

void vrenInputSetMenuOpen(bool open) {
    if (open) {
        g_vren_menu_open   = 1;
        g_vren_input_grace = 0;
    } else {
        if (g_vren_menu_open) {
            g_vren_input_grace = 14; /* ~230ms debounce so closing never leaks presses to game */
        }
        g_vren_menu_open = 0;
    }
}

void vrenInputTickGrace(void) {
    if (!g_vren_menu_open && g_vren_input_grace > 0) {
        g_vren_input_grace--;
    }
    if (g_vren_touch_eat > 0) {
        g_vren_touch_eat--;
    }
}

int vrenInputPollReal(SceCtrlData *out) {
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    return g_real_ctrl_peek(0, out, 1);
}

int vrenInputPollTouchFront(SceTouchData *out) {
    if (!out) return -1;
    if (!g_vren_touch_init) {
        sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
        g_vren_touch_init = true;
    }
    memset(out, 0, sizeof(*out));
    return g_real_touch_peek(SCE_TOUCH_PORT_FRONT, out, 1);
}

bool vrenIsMenuOpen(void) {
    return g_vren_menu_open != 0;
}

bool vrenIsInputBlocked(void) {
    return (g_vren_menu_open != 0) || (g_vren_input_grace > 0);
}
