#include "vitarender.h"

#include <string.h>
#include <psp2/ctrl.h>
#include <psp2/touch.h>

/*
 * Universal PS Vita input blocker for VitaRender's L+R+SELECT in-game menu.
 * Linked via vren_enable_input_intercept(<target>) with -Wl,--wrap=... flags.
 *
 * When VitaRender's menu is closed: zero-overhead direct pass-through.
 * When VitaRender's menu is open (or in close-grace): zeroes all buttons,
 * centers analog sticks (128,128), and hides front/rear touch from the game.
 */

extern int __real_sceCtrlPeekBufferPositive(int port, SceCtrlData *pad_data, int count);
extern int __real_sceCtrlPeekBufferPositive2(int port, SceCtrlData *pad_data, int count);
extern int __real_sceCtrlReadBufferPositive(int port, SceCtrlData *pad_data, int count);
extern int __real_sceCtrlReadBufferPositive2(int port, SceCtrlData *pad_data, int count);
extern int __real_sceTouchPeek(SceUInt32 port, SceTouchData *pData, SceUInt32 nBufs);
extern int __real_sceTouchRead(SceUInt32 port, SceTouchData *pData, SceUInt32 nBufs);

extern void vrenInputSetRealCtrlPeek(int (*fn)(int, SceCtrlData *, int));
extern void vrenInputSetRealTouchPeek(int (*fn)(SceUInt32, SceTouchData *, SceUInt32));
extern bool vrenIsTouchBlocked(void);

__attribute__((constructor))
static void vrenInputWrapRegister(void) {
    vrenInputSetRealCtrlPeek(__real_sceCtrlPeekBufferPositive);
    vrenInputSetRealTouchPeek(__real_sceTouchPeek);
}

static void sanitizeCtrl(SceCtrlData *pad_data, int count) {
    if (!pad_data || count <= 0) return;
    for (int i = 0; i < count; ++i) {
        pad_data[i].buttons = 0u;
        pad_data[i].lx      = 128u;
        pad_data[i].ly      = 128u;
        pad_data[i].rx      = 128u;
        pad_data[i].ry      = 128u;
        pad_data[i].lt      = 0u;
        pad_data[i].rt      = 0u;
    }
}

static void sanitizeTouch(SceTouchData *pData, SceUInt32 nBufs) {
    if (!pData || nBufs == 0u) return;
    for (SceUInt32 i = 0; i < nBufs; ++i) {
        pData[i].reportNum = 0u;
    }
}

int __wrap_sceCtrlPeekBufferPositive(int port, SceCtrlData *pad_data, int count) {
    int r = __real_sceCtrlPeekBufferPositive(port, pad_data, count);
    if (r >= 0 && vrenIsInputBlocked()) sanitizeCtrl(pad_data, count);
    return r;
}

int __wrap_sceCtrlPeekBufferPositive2(int port, SceCtrlData *pad_data, int count) {
    int r = __real_sceCtrlPeekBufferPositive2(port, pad_data, count);
    if (r >= 0 && vrenIsInputBlocked()) sanitizeCtrl(pad_data, count);
    return r;
}

int __wrap_sceCtrlReadBufferPositive(int port, SceCtrlData *pad_data, int count) {
    int r = __real_sceCtrlReadBufferPositive(port, pad_data, count);
    if (r >= 0 && vrenIsInputBlocked()) sanitizeCtrl(pad_data, count);
    return r;
}

int __wrap_sceCtrlReadBufferPositive2(int port, SceCtrlData *pad_data, int count) {
    int r = __real_sceCtrlReadBufferPositive2(port, pad_data, count);
    if (r >= 0 && vrenIsInputBlocked()) sanitizeCtrl(pad_data, count);
    return r;
}

int __wrap_sceTouchPeek(SceUInt32 port, SceTouchData *pData, SceUInt32 nBufs) {
    int r = __real_sceTouchPeek(port, pData, nBufs);
    if (r >= 0 && vrenIsTouchBlocked()) sanitizeTouch(pData, nBufs);
    return r;
}

int __wrap_sceTouchRead(SceUInt32 port, SceTouchData *pData, SceUInt32 nBufs) {
    int r = __real_sceTouchRead(port, pData, nBufs);
    if (r >= 0 && vrenIsTouchBlocked()) sanitizeTouch(pData, nBufs);
    return r;
}
