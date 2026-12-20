#include "vren_internal.h"


#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>

static SceUID g_log_fd = -1;

static void vrenMakeDirRecursive(const char *filepath) {
    char tmp[256];
    size_t len = strlen(filepath);
    if (len >= sizeof(tmp)) return;
    memcpy(tmp, filepath, len + 1);

    for (size_t i = 0; i < len; ++i) {
        if (tmp[i] == '/') {
            if (i > 0 && tmp[i - 1] != ':') {
                tmp[i] = '\0';
                sceIoMkdir(tmp, 0777);
                tmp[i] = '/';
            }
        }
    }
}

void vrenLogInit(const char *path) {
    if (path && path[0] == '\0') {
        g_log_fd = -1;
        return;
    }
    const char *target = path ? path : "ux0:data/vitarender/log.txt";
    vrenMakeDirRecursive(target);
    sceIoRemove(target);
    g_log_fd = sceIoOpen(target, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
}

void vrenLogShutdown(void) {
    if (g_log_fd >= 0) {
        sceIoClose(g_log_fd);
        g_log_fd = -1;
    }
}

void vrenLog(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (n > (int)(sizeof(buf) - 2)) n = (int)(sizeof(buf) - 2);
    if (buf[n - 1] != '\n') {
        buf[n++] = '\n';
        buf[n]   = '\0';
    }

    sceClibPrintf("[VitaRender] %s", buf);
    if (g_log_fd >= 0) {
        sceIoWrite(g_log_fd, buf, (SceSize)n);
    }
}

