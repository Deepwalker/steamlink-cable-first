// A stream through Valve's own code (messages, packets, the sending thread, repeats, the
// receiver's window), and a stand-in for the headset that asks for missing pieces 4 ms after a
// frame began, every 3 ms, for the last 16 frames, as the real one was seen to do. Needs no headset and no SteamVR.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <link.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
static uint8_t *B, *U, *L[2], *H;
static int seconds, loss, big, stall, run = 1;
static uint64_t (*clock_us)(void);
static int (*message)(void *, void *, int, int);
static int (*take)(void *, void *, int, int, int, void *, uint64_t, uint64_t, uint64_t);
typedef struct { void *obj[2]; void *manager, *call; } fn;
enum { FRAMES = 4096, N = 1600 };
typedef struct { uint64_t began, done, asked; uint8_t *tx, got[N]; int need, have, number; } frame;
static frame F[FRAMES]; static int last_frame = -1;
static struct { uint8_t on; int ts; uint64_t at; } state[2];
static pthread_mutex_t rx = PTHREAD_MUTEX_INITIALIZER, tx = PTHREAD_MUTEX_INITIALIZER;
static long bytes[2], twice, lost_n; static float sound[100000]; static int sounds; static uint64_t sound_at[65536]; static uint8_t sound_got[65536];
static uint16_t u16(const void *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static int nop(void) { return 0; }
static int manager(void *a, void *b, int op) { return 0; }
static void report(void *f, void *r) { }
static void deliver(void *f, void *a, void *b, void *c) { }
static void parse(const uint8_t *d, int len) {
    uint64_t now = clock_us();
    for (int at = 4; at + 8 <= len; at += 8 + u16(d + at + 4)) {
        int k = u16(d + at + 2), i = u16(d + at + 6);
        if (d[at] == 3) { if (!sound_got[k]) { sound_got[k] = 1; sound[sounds++] = (now - sound_at[k]) / 1e3; } continue; }
        frame *f = &F[k % FRAMES]; if (d[at + 1] != 3) continue;
        if (!f->began) f->began = now;
        if (f->got[i]) twice++; else { f->got[i] = 1; if (++f->have == f->need) f->done = now; }
    }
}
// Stands in for the network: everything the driver or the patch sends comes here.
ssize_t sendto(int fd, const void *data, size_t len, int flags, const struct sockaddr *to, socklen_t alen) {
    static int gap, stood; int l = to->sa_family == AF_INET6;
    if (l && stall && last_frame > 90 && !stood) { stood = 1; usleep(stall * 1000); }      // the cable stands still once
    pthread_mutex_lock(&rx); bytes[l] += len + 62;
    if (l && loss && !gap && rand() % 20000 < loss) gap = 16;             // a burst is lost whole
    if (l && gap) { gap--; lost_n++; } else {
        uint64_t t = clock_us(); int before = *(int *)(H + 0x64); (void)before;
        if (take(H, (void *)data, len, u16(data), l, &state[l], 1, (uint32_t)t, t)) parse(data, len);
    }
    pthread_mutex_unlock(&rx); return len;
}
static void *sender(void *l) { void (*empty)(void *) = (void *)(B + 0xc0940); prctl(PR_SET_TIMERSLACK, 1000); while (run) { if (*(int *)((uint8_t *)l + 0x278) != *(volatile int *)((uint8_t *)l + 0x27c)) empty(l); else usleep(50); } return 0; }
static void *headset(void *x) { long (**table)(void *, void *) = (void *)(B + 0x2b11c8); static uint8_t m[8 + 1024];
    while (run) { usleep(300); uint64_t now = clock_us(); int e = last_frame;
        for (int k = e < 15 ? 0 : e - 15; k <= e; k++) { frame *f = &F[k % FRAMES]; pthread_mutex_lock(&rx); int n = 0;
            if (!f->began && k < e - 1 && F[(k + 1) % FRAMES].began) f->began = F[(k + 1) % FRAMES].began;
            if (f->began && !f->done && now - f->began > 4000 && now - f->began < 180000 && now - f->asked > 3000) { f->asked = now; for (int i = 0; i < f->need && n < 500; i++) if (!f->got[i]) { uint16_t p = i; memcpy(m + 8 + 2 * n++, &p, 2); } }
            pthread_mutex_unlock(&rx); if (!n) continue; m[0] = 5; m[1] = 5; uint16_t q = k, b = 2 * n; memcpy(m + 2, &q, 2); memcpy(m + 4, &b, 2); table[3](f->tx, m); } } return 0; }
static void *talk(void *x) { static uint8_t m[8 + 300]; for (int k = 0; run && k < 65536; k++) { m[0] = 3; m[1] = 1; uint16_t q = k, b = 300; memcpy(m + 2, &q, 2); memcpy(m + 4, &b, 2); sound_at[k] = clock_us(); message(U, m, 0, 1); usleep(5000); } return 0; }
static uint8_t *mk(int fam, const void *a, int n) { uint8_t *l = calloc(1, 0x400); *(void **)l = B + 0x2b0dd0; *(uint16_t *)(l + 0xc0) = fam; memcpy(l + (fam == 2 ? 0xc4 : 0xc8), a, n); *(int *)(l + 0x254) = n; *(int *)(l + 0x258) = -1; *(int *)(l + 0x98) = 9; *(void **)(l + 0x260) = malloc(0x1900000); return l; }
static int cmp(const void *a, const void *b) { float x = *(float *)a, y = *(float *)b; return (x > y) - (x < y); }
int main(int c, char **v) {
    seconds = atoi(v[3]); loss = atoi(v[4]); big = atoi(v[5]); stall = c > 6 ? atoi(v[6]) : 0;
    void *h = dlopen(v[1], RTLD_NOW | RTLD_LOCAL); if (!h) { puts(dlerror()); return 1; } void *o = dlopen(v[2], RTLD_NOW | RTLD_NOLOAD); struct link_map *m; dlinfo(o, RTLD_DI_LINKMAP, &m); B = (uint8_t *)m->l_addr;
    clock_us = (void *)(B + 0xb4ab0); message = (void *)(B + 0xc1f90); take = (void *)(B + 0xdbfe0);
    // the driver's own graphs need the whole driver object: leave them out
    uint8_t *graph = B + 0xe1ae0; mprotect((void *)((uintptr_t)graph & -4096), 4096, PROT_READ | PROT_WRITE | PROT_EXEC); *graph = 0xc3;
    H = calloc(1, 0x100); fn a = {{0}, manager, deliver}, b = {{0}, manager, report}; ((void (*)(void *, fn *, fn *, int, uint64_t))(B + 0xdc370))(H, &a, &b, 0xc70, 100000);
    U = calloc(1, 0x80600); uint8_t *ob = calloc(1, 0x700000), *fec = calloc(1, 0x400); void **vt = calloc(64, 8); for (int i = 0; i < 64; i++) vt[i] = nop; vt[20] = B + 0xbcaa0;
    *(void **)ob = vt; *(void **)(ob + 0x1f0) = calloc(1, 0x4000); *(void **)(ob + 0x188) = U; *(void **)(fec + 0x188) = ob;
    *(void **)U = B + 0x2b0f08; *(void **)(U + 0x58) = ob; *(void **)(U + 0x490) = calloc(1, 0x10000); *(int *)(U + 0x498) = 1400; *(int *)(U + 0x4a0) = 4; *(int *)(U + 0x49c) = 4;
    L[0] = mk(AF_INET, "\xc0\xa8\x00\x02", 4); L[1] = mk(AF_INET6, "\xfe\x80\0\0\0\0\0\0\0\0\0\0\0\0\0\x01", 16); *(void **)(U + 0x3b8) = L[0]; *(void **)(U + 0x3c0) = L[1];
    pthread_t t; pthread_create(&t, 0, sender, L[0]); pthread_create(&t, 0, sender, L[1]); pthread_create(&t, 0, headset, 0); pthread_create(&t, 0, talk, 0);
    void (*tell)(void *, void *) = (void *)(B + 0xc2110); uint64_t t0 = clock_us(); int total = seconds * 90; prctl(PR_SET_TIMERSLACK, 1000);
    for (int k = 0; k < total; k++) {
        while (clock_us() < t0 + k * 11111ull) usleep(100);
        int heavy = big && k >= 90 && k < 90 + big, n = (heavy ? 750 : 486) * 1000 / 1024 + 1, parity = n / 4; frame *f = &F[k % FRAMES];
        uint8_t *x = calloc(1, 0x4498); *(void **)x = B + 0x2b11c8; *(uint16_t *)(x + 8) = k; *(uint64_t *)(x + 0x10) = clock_us(); *(uint16_t *)(x + 0x18) = n; *(uint16_t *)(x + 0x1c) = parity; *(void **)(x + 0x4440) = fec; uint8_t *p = calloc(n + parity, 0x408); *(void **)(x + 0x28) = p; *(void **)(x + 0x30) = p + n * 0x408;
        f->tx = x; f->need = n; f->number = k; last_frame = k;
        if (k % 2 == 0) { struct { int a; uint16_t mask, x; int first; } r = {0, 3, 0, 1}; tell(U, &r); }
        for (int i = 0; i < n + parity; i++) { uint8_t *q = p + i * 0x408; int id = i < n ? i : 0x800 + i - n; q[0] = 5; q[1] = i < n ? 3 : 4; *(uint16_t *)(q + 2) = k; *(uint16_t *)(q + 4) = 1024; *(uint16_t *)(q + 6) = i < n ? i : i - n; *(uint32_t *)(x + 0x438 + 4 * id) = clock_us(); message(U, q, 0, i == n + parity - 1); }
    }
    usleep(60000); run = 0; usleep(20000);
    static float d[FRAMES]; int n = 0, bad = 0, late = 0, tail = 0; for (int k = 5; k < total; k++) { frame *f = &F[k]; float q = f->done ? (f->done - (t0 + k * 11111ull)) / 1e3 : 999; if (q > 30) { bad++; tail = k; } else if (q > 11.1) late++; if (f->done) d[n++] = q; } qsort(d, n, 4, cmp); qsort(sound, sounds, 4, cmp);
    double s = total / 90.; printf("frames: half in %.1f ms, 95%% in %.1f, later than 11 ms %d, later than 30 ms or never %d of %d", n ? d[n / 2] : 0, n ? d[(int)(n * .95)] : 0, late, bad, total); if (big) printf(" (the last one %.2f s after the heavy part)", tail > 90 + big ? (tail - 90 - big) / 90. : 0.); if (stall) printf(" (the last one %.2f s after the stop began)", tail > 91 ? (tail - 91) / 90. : 0.);
    printf("\nsound: half in %.1f ms, 99%% in %.1f\ncable %.0f Mbit/s, Wi-Fi %.1f; pieces that came twice %ld, packets lost on the way %ld\n", sounds ? sound[sounds / 2] : 0, sounds ? sound[(int)(sounds * .99)] : 0, bytes[1] * 8 / s / 1e6, bytes[0] * 8 / s / 1e6, twice, lost_n);
    fflush(stdout); _exit(0);
}
