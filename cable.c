// Steam Link (SteamVR driver "vrlink") over a USB cable. Three changes:
//  1. Video leaves for the cable at an even pace. Valve's driver hands a whole frame to the
//     network in about 0.1 ms, and a Quest 3 loses part of such a burst on its USB side.
//  2. While the headset confirms that it gets the stream over the cable, no second copy is
//     sent over Wi-Fi. Valve's driver sends every packet over every link it has.
//  3. Video frames come out in an even size, full ones too (encoder.c).
//
// This file is loaded in place of Valve's driver, loads the original (driver_vrlink_valve.so,
// next to it), and replaces three pointers in memory: "queue a packet on this link",
// sendto() and dlsym(). Valve's file is not changed. A version it does not know is left as it is.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include "encoder.h"

typedef void *(*factory_t)(const char *, int *);
typedef int (*send_t)(void *link, const void *data, int len, uint64_t when);
typedef ssize_t (*sendto_t)(int, const void *, size_t, int, const struct sockaddr *, socklen_t);

enum { VTABLE = 0x2b0dd0, SLOT = 5, SEND = 0xbfd50, SENDTO = 0x2be450, DLSYM = 0x2be410 };   // SteamVR 2.19.7
enum { QUIET_MS = 500, KEEP_ONE_IN = 256 };
// At most FULL bytes (10 ms) wait here. The rest stays in the driver's own queue, which
// throws old packets away when the stream restarts.
enum { PACE_MBIT = 600, FULL = 750000, CHUNK = 16, SLOTS = 4096, ROOM = 3900 };

// The code whose data layout is relied on. Any difference: another version, hands off.
static const struct { uint32_t at; uint8_t n; const char *is; } known[] = {
    // the loop over the links: [link+0x40] paused, slot 0x90 has a peer, slot 0x28 send
    {0xc1e48, 35, "\x41\x80\x7c\x24\x40\x00\x75\x30\x49\x8b\x04\x24\x4c\x89\xe7\xff\x90\x90\x00\x00\x00\x84\xc0\x74\x1f\x49\x8b\x04\x24\x4c\x89\xf9\x4c\x89\xe7"},
    // has a peer: address family at [link+0xc0]
    {0xbfc40, 8, "\x66\x83\xbf\xc0\x00\x00\x00\x00"},
    // the headset's report: bit set for the link that delivered -> [link+0x10] += 1
    {0xc2148, 9, "\x0f\xa3\xc1\x73\xd3\x83\x42\x10\x01"},
};

static void *original;
static factory_t factory;
static send_t send_original;
static sendto_t sendto_original;
static int log_fd = -1, log_lines;

static _Atomic uint32_t confirmed;      // last seen [cable+0x10]
static _Atomic int64_t confirmed_at;    // when it last grew, ms
static _Atomic uint32_t held;           // packets not sent over Wi-Fi
static _Atomic int only_cable;

static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

static void say(const char *fmt, ...) {
    if (log_fd < 0 || log_lines++ > 2000) return;
    char s[400];
    time_t t = time(0);
    struct tm tm;
    localtime_r(&t, &tm);
    int n = strftime(s, sizeof s, "%F %T ", &tm);
    va_list a;
    va_start(a, fmt);
    n += vsnprintf(s + n, sizeof s - n - 1, fmt, a);
    va_end(a);
    if (n > (int)sizeof s - 2) n = sizeof s - 2;
    s[n++] = '\n';
    if (write(log_fd, s, n) < 0) {}
}

// ---- even pace -------------------------------------------------------------------------

typedef struct { int fd, flags; uint32_t len; socklen_t alen; struct sockaddr_storage to; uint8_t data[ROOM]; } packet;
static packet *ring;
static uint32_t head, tail;             // written by the driver, sent by the pacer
static size_t waiting, most_waiting;    // bytes
static int failed, stop, running;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t more = PTHREAD_COND_INITIALIZER;
static pthread_t pacer;

static int64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000LL + t.tv_nsec;
}

static void *pace(void *unused) {
    (void)unused;
    prctl(PR_SET_TIMERSLACK, 1000);
    pthread_setname_np(pthread_self(), "cable pacer");
    int64_t free_at = 0;
    pthread_mutex_lock(&lock);
    while (!stop) {
        if (head == tail) { pthread_cond_wait(&more, &lock); continue; }
        uint32_t n = head - tail, at = tail;
        size_t bytes = 0;
        if (n > CHUNK) n = CHUNK;
        pthread_mutex_unlock(&lock);
        int64_t t = now_ns();
        if (free_at > t) {
            struct timespec d = {free_at / 1000000000, free_at % 1000000000};
            clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &d, 0);
        } else free_at = t;
        int bad = 0;
        for (uint32_t i = 0; i < n; i++) {
            packet *p = &ring[(at + i) % SLOTS];
            if (sendto_original(p->fd, p->data, p->len, p->flags, (struct sockaddr *)&p->to, p->alen) < 0 && errno != EAGAIN) bad = errno;
            bytes += p->len;
        }
        free_at += (int64_t)bytes * 8000 / PACE_MBIT;
        pthread_mutex_lock(&lock);
        tail += n;
        waiting -= bytes;
        if (bad) failed = bad;
    }
    pthread_mutex_unlock(&lock);
    return 0;
}

static int cable_address(uint16_t family, const uint8_t *v4, const uint8_t *v6) {
    if (family == AF_INET) return !memcmp(v4, "\x0a\x56\x0d\x25", 4);
    return family == AF_INET6 && v6[0] == 0xfe && (v6[1] & 0xc0) == 0x80;
}

static ssize_t sendto_hook(int fd, const void *data, size_t len, int flags, const struct sockaddr *to, socklen_t alen) {
    const uint8_t *a = (const uint8_t *)to;
    if (!to || alen < 16 || alen > sizeof ring->to || len > ROOM || !cable_address(to->sa_family, a + 4, a + 8))
        return sendto_original(fd, data, len, flags, to, alen);
    pthread_mutex_lock(&lock);
    if (!running && !stop) {
        ring = malloc(sizeof *ring * SLOTS);
        running = ring && !pthread_create(&pacer, 0, pace, 0) ? 1 : -1;
    }
    if (running < 0 || stop) { pthread_mutex_unlock(&lock); return sendto_original(fd, data, len, flags, to, alen); }
    ssize_t r = len;
    if (failed) { errno = failed; failed = 0; r = -1; }             // as if this send had failed
    else if (head - tail == SLOTS || waiting >= FULL) { errno = EAGAIN; r = -1; }   // the driver tries again
    else {
        packet *p = &ring[head % SLOTS];
        p->fd = fd; p->flags = flags; p->len = len; p->alen = alen;
        memcpy(&p->to, to, alen);
        memcpy(p->data, data, len);
        if (head++ == tail) pthread_cond_signal(&more);
        waiting += len;
        if (waiting > most_waiting) most_waiting = waiting;
    }
    int e = errno;
    pthread_mutex_unlock(&lock);
    if (r < 0 && e == EAGAIN) {                                     // it asks again at once: slow it down
        struct timespec d = {0, 200000};
        nanosleep(&d, 0);
    }
    errno = e;
    return r;
}

// ---- cable first -----------------------------------------------------------------------

// The headset's end of the cable: Valve's fixed 10.86.13.37, or an IPv6 link-local one.
static int is_cable(const uint8_t *link) {
    uint16_t family;
    memcpy(&family, link + 0xc0, 2);
    return cable_address(family, link + 0xc4, link + 0xc8);
}

static int send_hook(void *link, const void *data, int len, uint64_t when) {
    int64_t now = now_ms();
    if (is_cable(link)) {
        uint32_t c = __atomic_load_n((uint32_t *)((uint8_t *)link + 0x10), __ATOMIC_RELAXED);
        if (c != atomic_exchange(&confirmed, c) && c) atomic_store(&confirmed_at, now);
        return send_original(link, data, len, when);
    }
    int64_t at = atomic_load(&confirmed_at);
    int alive = at && now - at < QUIET_MS;
    if (alive != atomic_exchange(&only_cable, alive))
        {
        size_t most = __atomic_exchange_n(&most_waiting, 0, __ATOMIC_RELAXED);
        if (alive) say("video over the cable only");
        else say("cable went quiet, sending over every link again (%u packets kept off Wi-Fi so far, longest queue %.1f ms)", atomic_load(&held), most * 8.0 / PACE_MBIT / 1000);
    }
    if (alive && atomic_fetch_add(&held, 1) % KEEP_ONE_IN) return 1;
    return send_original(link, data, len, when);
}

static void *dlsym_hook(void *from, const char *name) { return encoder_function(name, dlsym(from, name), say); }

static void patch(void) {
    Dl_info i;
    if (!dladdr((void *)factory, &i)) return;
    uint8_t *base = i.dli_fbase;
    if ((uint8_t *)factory - base != 0x117d50) { say("unknown SteamVR version, nothing changed"); return; }
    for (unsigned k = 0; k < sizeof known / sizeof *known; k++)
        if (memcmp(base + known[k].at, known[k].is, known[k].n)) { say("unknown SteamVR version (%u), nothing changed", k); return; }
    void **slot = (void **)(base + VTABLE) + SLOT;
    if (*slot != base + SEND) { say("unknown SteamVR version (table), nothing changed"); return; }
    void **out = (void **)(base + SENDTO);
    if (*out != dlsym(RTLD_DEFAULT, "sendto")) { say("unknown SteamVR version (sendto), nothing changed"); return; }
    void **find = (void **)(base + DLSYM);
    if (*find != dlsym(RTLD_DEFAULT, "dlsym")) { say("unknown SteamVR version (dlsym), nothing changed"); return; }
    long page = sysconf(_SC_PAGESIZE);
    void *p = (void *)((uintptr_t)slot & -page);
    if (mprotect(p, page, PROT_READ | PROT_WRITE)) { say("could not change the table"); return; }
    send_original = (send_t)*slot;
    *slot = (void *)send_hook;
    mprotect(p, page, PROT_READ);
    sendto_original = (sendto_t)*out;
    *out = (void *)sendto_hook;                                     // this table stays writable
    *find = (void *)dlsym_hook;
    say("ready: cable first, %d Mbit/s pace, even frames", PACE_MBIT);
}

__attribute__((constructor)) static void load(void) {
    char p[4096];
    const char *home = getenv("HOME"), *log = getenv("VRLINK_CABLE_LOG");
    if (log) snprintf(p, sizeof p, "%s", log);
    else snprintf(p, sizeof p, "%s/.local/share/Steam/logs/vrlink_cable.txt", home ? home : "");
    log_fd = open(p, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    Dl_info i;
    if (!dladdr((void *)load, &i) || !i.dli_fname) return;
    snprintf(p, sizeof p, "%s", i.dli_fname);
    char *s = strrchr(p, '/');
    s = s ? s + 1 : p;
    snprintf(s, sizeof p - (s - p), "driver_vrlink_valve.so");
    original = dlopen(p, RTLD_NOW | RTLD_LOCAL);
    if (!original) { say("cannot load the original: %s", dlerror()); return; }
    factory = (factory_t)dlsym(original, "HmdDriverFactory");
    if (factory) patch();
}

__attribute__((destructor)) static void unload(void) {
    pthread_mutex_lock(&lock);
    stop = 1;
    pthread_cond_signal(&more);
    pthread_mutex_unlock(&lock);
    if (running > 0) pthread_join(pacer, 0);
    if (original) dlclose(original);    // the same moment Valve's driver would be unloaded
    if (log_fd >= 0) close(log_fd);
}

__attribute__((visibility("default"))) void *HmdDriverFactory(const char *name, int *err) {
    if (factory) return factory(name, err);
    if (err) *err = 103;                // VRInitError_Init_FileNotFound
    return 0;
}
