// Loaded into ffmpeg (LD_PRELOAD): makes its Vulkan encoder work the way Steam Link does,
// settings sent with every frame and a reset before each full one. PATCH=1 puts the patch under it.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../encoder.c"

static void *(*gi)(void *, const char *), *(*gd)(void *, const char *);
static void (*ctl)(void *, const control *), (*enc)(void *, const any *);
static rate R0; static layer L0; static h265_layer H0; static h265_rate Q0; static int have, frames;

static void log_(const char *f, ...) { va_list a; va_start(a, f); fprintf(stderr, "patch: "); vfprintf(stderr, f, a); fputc(10, stderr); va_end(a); }
static void *under(const char *n, void *p) { return getenv("PATCH") ? encoder_function(n, p, log_) : p; }

static void my_control(void *cmd, const control *c) {
    const rate *r = (const rate *)find(c->h.next, S_RATE);
    if (r) {
        R0 = *r; L0 = *r->layer;
        const any *h = find(L0.h.next, S_H265_LAYER), *q = find(R0.h.next, S_H265_RATE);
        if (h) memcpy(&H0, h, sizeof H0);
        if (q) memcpy(&Q0, q, sizeof Q0);
        H0.h.next = Q0.h.next = 0; L0.h.next = h ? &H0.h : 0; R0.h.next = q ? &Q0.h : 0; R0.layer = &L0;
        if (getenv("BUFFER")) { R0.buffer_ms = atoi(getenv("BUFFER")); R0.start_ms = 0; }
        have = 1;
    }
    ctl(cmd, c);
}
static void my_encode(void *cmd, const any *e) {
    const h265_picture *p = (const h265_picture *)find(e->next, S_H265_PICTURE);
    if (have && p && frames++) {
        control c = {{S_CONTROL, &R0.h}, RATE_CONTROL | (p->picture->kind == IDR ? 1 : 0)};
        ctl(cmd, &c);
    }
    enc(cmd, e);
}
static void *mine(const char *n, void *p);
static void *my_gd(void *d, const char *n) { return mine(n, gd(d, n)); }
static void *my_gi(void *d, const char *n) { return mine(n, gi(d, n)); }
static void *mine(const char *n, void *p) {
    if (!p) return p;
    if (!strcmp(n, "vkGetDeviceProcAddr")) { gd = p; return my_gd; }
    if (!strcmp(n, "vkCmdControlVideoCodingKHR")) { ctl = p; return my_control; }
    if (!strcmp(n, "vkCmdEncodeVideoKHR")) { enc = p; return my_encode; }
    return p;
}
void *dlsym(void *h, const char *n) {
    static void *(*real)(void *, const char *);
    if (!real) real = dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.34");
    void *p = real(h, n);
    if (p && !strcmp(n, "vkGetInstanceProcAddr")) { gi = under(n, p); return my_gi; }
    return p;
}
