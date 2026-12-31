// Steam Link (SteamVR driver "vrlink"): while the headset confirms that it gets the
// stream over the USB cable, do not send a second copy over Wi-Fi.
//
// Valve's driver sends every packet over every link it has. This file is loaded in its
// place, loads the original (driver_vrlink_valve.so, next to it), and replaces one entry
// in its table of functions: "queue a packet on this link". Nothing in Valve's file is
// changed. A version it does not know is left exactly as it is.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

typedef void *(*factory_t)(const char *, int *);
typedef int (*send_t)(void *link, const void *data, int len, uint64_t when);

enum { VTABLE = 0x2b0dd0, SLOT = 5, SEND = 0xbfd50 };   // SteamVR 2.19.7
enum { QUIET_MS = 500, KEEP_ONE_IN = 256 };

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

// The headset's end of the cable: Valve's fixed 10.86.13.37, or an IPv6 link-local one.
static int is_cable(const uint8_t *link) {
    uint16_t family;
    memcpy(&family, link + 0xc0, 2);
    if (family == 2) return !memcmp(link + 0xc4, "\x0a\x56\x0d\x25", 4);
    if (family == 10) return link[0xc8] == 0xfe && (link[0xc9] & 0xc0) == 0x80;
    return 0;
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
        say(alive ? "video over the cable only" : "cable went quiet, sending over every link again (%u packets were kept off Wi-Fi so far)", atomic_load(&held));
    if (alive && atomic_fetch_add(&held, 1) % KEEP_ONE_IN) return 1;
    return send_original(link, data, len, when);
}

static void patch(void) {
    Dl_info i;
    if (!dladdr((void *)factory, &i)) return;
    uint8_t *base = i.dli_fbase;
    if ((uint8_t *)factory - base != 0x117d50) { say("unknown SteamVR version, nothing changed"); return; }
    for (unsigned k = 0; k < sizeof known / sizeof *known; k++)
        if (memcmp(base + known[k].at, known[k].is, known[k].n)) { say("unknown SteamVR version (%u), nothing changed", k); return; }
    void **slot = (void **)(base + VTABLE) + SLOT;
    if (*slot != base + SEND) { say("unknown SteamVR version (table), nothing changed"); return; }
    long page = sysconf(_SC_PAGESIZE);
    void *p = (void *)((uintptr_t)slot & -page);
    if (mprotect(p, page, PROT_READ | PROT_WRITE)) { say("could not change the table"); return; }
    send_original = (send_t)*slot;
    *slot = (void *)send_hook;
    mprotect(p, page, PROT_READ);
    say("ready: cable first");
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
    if (original) dlclose(original);    // the same moment Valve's driver would be unloaded
    if (log_fd >= 0) close(log_fd);
}

__attribute__((visibility("default"))) void *HmdDriverFactory(const char *name, int *err) {
    if (factory) return factory(name, err);
    if (err) *err = 103;                // VRInitError_Init_FileNotFound
    return 0;
}
