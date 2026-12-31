// Steam Link (SteamVR driver "vrlink") over a USB cable. What it changes:
//  1. Video leaves for the cable at an even pace. Valve's driver hands a whole frame to the
//     network in about 0.1 ms, and a Quest 3 loses part of such a burst on its USB side.
//  2. A piece of a frame the headset asks for again is sent again only if it has left at all.
//     The headset asks after about 4 ms, and at an even pace a frame takes up to 8.
//  3. Sound, control messages and repeated pieces do not wait behind video.
//  4. While the headset confirms that it gets the stream over the cable, video goes over the
//     cable only. Wi-Fi carries a second copy of what is small and urgent: number 3.
//     Valve's driver sends every packet over every link it has.
//  5. Video frames come out in an even size, full ones too (encoder.c).
//
// This file is loaded in place of Valve's driver, loads the original (driver_vrlink_valve.so,
// next to it), and replaces five pointers in memory: "queue a packet on this link", "forget
// packets older than", "send these pieces again", sendto() and dlsym(). Valve's file is not
// changed. A version it does not know is left as it is.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "encoder.h"

typedef void *(*factory_t)(const char *, int *);
typedef int (*send_t)(void *link, const void *data, int len, uint64_t when);
typedef void (*forget_t)(void *link, uint64_t when, int wake);
typedef long (*again_t)(void *frame, const uint8_t *request);
typedef ssize_t (*sendto_t)(int, const void *, size_t, int, const struct sockaddr *, socklen_t);

// SteamVR 2.19.7
enum { VTABLE = 0x2b0dd0, SEND_SLOT = 5, SEND = 0xbfd50, FORGET_SLOT = 6, FORGET = 0xbfcf0, FRAME = 0x2b11c8, AGAIN_SLOT = 3, AGAIN = 0xd9bc0, SENDTO = 0x2be450, DLSYM = 0x2be410, QUEUE_1 = 0xc0a21, QUEUE_2 = 0xc0bab };
enum { QUIET_MS = 2000, KEEP_ONE_IN = 256, WIFI_MBIT = 15, WIFI_BURST = 60000 };
// The receiver keeps the last 2048 packet numbers and throws away what is older. A Wi-Fi copy
// must not overtake the cable by that much, or all that is still on its way there is lost.
enum { AHEAD = 1000 };
// At most FULL bytes (10 ms) wait here, the rest in the driver's own queue. Video that has
// waited for OLD_US is of no use: then all but the last FRESH_US of it is dropped, so that a
// new full frame gets through.
enum { PACE_MBIT = 600, FULL = 750000, CHUNK = 16, SLOTS = 1024, ROOM = 3900, OLD_US = 35000, FRESH_US = 11000, AGAIN_US = 3000 };
// A frame that began this long ago is not worth repeating: the pieces would hold up new ones.
enum { TOO_LATE_US = 50000, STALL_MS = 60, SILENT_MS = 150 };
enum { VIDEO = 5 };                     // the first byte of a message says what it is

// The code whose data layout is relied on. Any difference: another version, hands off.
static const struct { uint32_t at; uint8_t n; const char *is; } known[] = {
    // the loop over the links: [link+0x40] paused, slot 0x90 has a peer, slot 0x28 send
    {0xc1e48, 35, "\x41\x80\x7c\x24\x40\x00\x75\x30\x49\x8b\x04\x24\x4c\x89\xe7\xff\x90\x90\x00\x00\x00\x84\xc0\x74\x1f\x49\x8b\x04\x24\x4c\x89\xf9\x4c\x89\xe7"},
    // has a peer: address family at [link+0xc0]
    {0xbfc40, 8, "\x66\x83\xbf\xc0\x00\x00\x00\x00"},
    // the headset's report: bit set for the link that delivered -> [link+0x10] += 1
    {0xc2148, 9, "\x0f\xa3\xc1\x73\xd3\x83\x42\x10\x01"},
    // not delivered by this link: [link+0x18] += 1; delivered by it first: [link+0x14] += 1
    {0xc2120, 4, "\x83\x42\x18\x01"}, {0xc2129, 4, "\x83\x42\x14\x01"},
    // when a frame began: [frame+0x10]
    {0xd86fc, 4, "\x49\x89\x45\x10"},
    // when a piece was last sent: [frame+0x438+4*piece], the head of the frame [frame+0x4438]
    {0xd9c47, 8, "\x49\x8d\x84\x94\x38\x04\x00\x00"}, {0xd9e53, 8, "\x41\x8b\x84\x24\x38\x44\x00\x00"},
    // not again within 3000 us
    {0xd9c56, 6, "\x81\xff\xb7\x0b\x00\x00"},
    // class 5 is video
    {0xc1d98, 3, "\x83\xfb\x05"},
    // the two calls of sendto() that empty a link's queue
    {0xc0a1c, 5, "\xe8\x1f\xf2\xfe\xff"}, {0xc0ba6, 5, "\xe8\x95\xf0\xfe\xff"},
    // the receiver's window: 2048 entries of 192 bytes
    {0xdc401, 5, "\xbf\x00\x00\x06\x00"},
};

static void *original;
static factory_t factory;
static send_t send_original;
static forget_t forget_original;
static again_t again_original;
static const void *queue_calls[2];
static sendto_t sendto_original;
static int log_fd = -1, log_lines;

static _Atomic uint32_t confirmed;      // last seen [cable+0x10]
static _Atomic int64_t confirmed_at;    // when it last grew, ms
static _Atomic uint32_t held;           // packets not sent over Wi-Fi
static _Atomic int only_cable;
static _Atomic uint32_t without;        // packets for other links since the last one for the cable
static __thread int repeating;          // this thread is sending pieces again

// What is known of a packet, by its number (the first two bytes).
static struct { uint64_t when, at; uint8_t urgent; } about[65536];     // the driver's clock, ours, us
static _Atomic uint16_t newest, left;   // last one for the cable; last one that left in turn

// For the log, once a minute.
static _Atomic uint32_t too_late, slow_wake, slow_send, silence, wifi_first;    // the slow ones in us, silence in ms
static _Atomic uint32_t cable_got, cable_lost;
static _Atomic int64_t clock_shift;     // our clock minus the driver's, us
static _Atomic uint32_t asked, early, wifi_bytes, urgent_n, old_n, forgets, most_behind;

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

static uint16_t u16(const void *p) { uint16_t v; memcpy(&v, p, 2); return v; }

// ---- even pace -------------------------------------------------------------------------

typedef struct { int fd, flags; uint32_t len; uint64_t when, at; int known; uint16_t number; socklen_t alen; struct sockaddr_storage to; uint8_t data[ROOM]; } packet;
typedef struct { packet *ring; uint32_t head, tail; } lane;             // written by the driver, sent by the pacer
static lane urgent, video;
static size_t waiting, most_waiting;    // bytes of video
static uint64_t forget_when, drop_at;   // older video is not sent (the driver's clock; ours)
static struct { uint32_t when; int64_t at; } gone[4096];                // what left, and when
static uint32_t gone_head, gone_tail;
static int failed, stop, running;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t more = PTHREAD_COND_INITIALIZER;
static pthread_t pacer;

static int64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000LL + t.tv_nsec;
}

static void longest(_Atomic uint32_t *most, int64_t v) { if (v > (int64_t)atomic_load(most)) atomic_store(most, (uint32_t)v); }

// SteamVR asks the system service rtkit to put its network threads ahead of others. Do the same
// for the pacer, or it would wait behind the game while they wait for it.
static void *go_ahead(void *thread) {
    extern char **environ;
    char pid[40], tid[40];
    snprintf(pid, sizeof pid, "uint64:%d", (int)getpid());
    snprintf(tid, sizeof tid, "uint64:%ld", (long)thread);
    char *a[] = {"dbus-send", "--system", "--print-reply", "--reply-timeout=3000", "--dest=org.freedesktop.RealtimeKit1", "/org/freedesktop/RealtimeKit1", "org.freedesktop.RealtimeKit1.MakeThreadHighPriorityWithPID", pid, tid, "int32:-11", 0};
    posix_spawn_file_actions_t f;
    posix_spawn_file_actions_init(&f);
    posix_spawn_file_actions_addopen(&f, 1, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&f, 2, "/dev/null", O_WRONLY, 0);
    pid_t child;
    int status = -1;
    if (!posix_spawnp(&child, a[0], &f, 0, a, environ)) while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    posix_spawn_file_actions_destroy(&f);
    int nice = getpriority(PRIO_PROCESS, (id_t)(long)thread);
    say(nice < 0 ? "the pacer runs at high priority (%d)" : "the pacer runs at normal priority (%d), the service rtkit is not there or said no", nice);
    return 0;
}

static int useless(const packet *p) {
    return p->known && (p->when < forget_when || p->at < drop_at);
}

// The next packet to send, urgent ones first. Called with the lock held.
static packet *next(uint32_t *u, uint32_t *v) {
    if (*u != urgent.head) return &urgent.ring[(*u)++ % SLOTS];
    while (*v != video.head) {
        packet *p = &video.ring[(*v)++ % SLOTS];
        uint64_t now = now_ns() / 1000;
        if (p->known && now > p->at + OLD_US) drop_at = now - FRESH_US;
        if (!useless(p)) return p;
        waiting -= p->len;
        p->len = 0;
        old_n++;
        atomic_store(&left, p->number);
    }
    return 0;
}

static void *pace(void *unused) {
    (void)unused;
    prctl(PR_SET_TIMERSLACK, 1000);
    pthread_setname_np(pthread_self(), "cable pacer");
    int64_t free_at = 0;
    pthread_t t1;
    int helper = !pthread_create(&t1, 0, go_ahead, (void *)syscall(SYS_gettid));
    pthread_mutex_lock(&lock);
    while (!stop) {
        if (urgent.head == urgent.tail && video.head == video.tail) { pthread_cond_wait(&more, &lock); continue; }
        int64_t t = now_ns();
        if (free_at > t) {
            pthread_mutex_unlock(&lock);
            struct timespec d = {free_at / 1000000000, free_at % 1000000000};
            clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &d, 0);
            int64_t late = now_ns() - free_at;
            longest(&slow_wake, late / 1000);
            if (late > STALL_MS * 1000000LL) say("the pacer was not given the processor for %d ms", (int)(late / 1000000));
            pthread_mutex_lock(&lock);
        } else free_at = t;
        uint32_t u = urgent.tail, v = video.tail;
        packet *now[CHUNK];
        int n = 0, bad = 0;
        while (n < CHUNK && (now[n] = next(&u, &v))) n++;
        pthread_mutex_unlock(&lock);
        size_t bytes = 0;
        t = now_ns();
        for (int i = 0; i < n; i++) {
            packet *p = now[i];
            if (sendto_original(p->fd, p->data, p->len, p->flags, (struct sockaddr *)&p->to, p->alen) < 0 && errno != EAGAIN) bad = errno;
            bytes += p->len;
        }
        t = now_ns() - t;
        longest(&slow_send, t / 1000);
        if (t > STALL_MS * 1000000LL) say("the system took %d ms to accept %d packets for the cable", (int)(t / 1000000), n);
        free_at += (int64_t)bytes * 8000 / PACE_MBIT;
        pthread_mutex_lock(&lock);
        for (; video.tail != v; video.tail++) {
            packet *p = &video.ring[video.tail % SLOTS];
            if (!p->len) continue;                                  // dropped above
            waiting -= p->len;
            if (!p->known) continue;
            atomic_store(&left, p->number);
            gone[gone_head % 4096].when = p->when;
            gone[gone_head++ % 4096].at = free_at;
            if (gone_head - gone_tail > 4096) gone_tail++;
        }
        for (; urgent.tail != u; urgent.tail++) {
            packet *p = &urgent.ring[urgent.tail % SLOTS];
            if (p->known && video.head == video.tail) atomic_store(&left, p->number);
        }
        if (bad) failed = bad;
    }
    pthread_mutex_unlock(&lock);
    if (helper) pthread_join(t1, 0);
    return 0;
}

static int cable_address(uint16_t family, const uint8_t *v4, const uint8_t *v6) {
    if (family == AF_INET) return !memcmp(v4, "\x0a\x56\x0d\x25", 4);
    return family == AF_INET6 && v6[0] == 0xfe && (v6[1] & 0xc0) == 0x80;
}

static ssize_t sendto_hook(int fd, const void *data, size_t len, int flags, const struct sockaddr *to, socklen_t alen) {
    const uint8_t *a = (const uint8_t *)to;
    const void *from = __builtin_return_address(0);
    if (!to || alen < 16 || alen > sizeof video.ring->to || len > ROOM || !len || !cable_address(to->sa_family, a + 4, a + 8))
        return sendto_original(fd, data, len, flags, to, alen);
    pthread_mutex_lock(&lock);
    if (!running && !stop) {
        video.ring = malloc(sizeof(packet) * SLOTS);
        urgent.ring = malloc(sizeof(packet) * SLOTS);
        running = video.ring && urgent.ring && !pthread_create(&pacer, 0, pace, 0) ? 1 : -1;
    }
    if (running < 0 || stop) { pthread_mutex_unlock(&lock); return sendto_original(fd, data, len, flags, to, alen); }
    ssize_t r = len;
    int known = len >= 4 && (from == queue_calls[0] || from == queue_calls[1]);     // anything else is a greeting
    uint16_t number = known ? u16(data) : 0;
    lane *l = known && !about[number].urgent ? &video : &urgent;
    if (failed) { errno = failed; failed = 0; r = -1; }             // as if this send had failed
    else if (l->head - l->tail == SLOTS || (l == &video && waiting >= FULL)) { errno = EAGAIN; r = -1; }   // the driver tries again
    else {
        packet *p = &l->ring[l->head % SLOTS];
        p->fd = fd; p->flags = flags; p->len = len; p->alen = alen;
        p->known = known; p->number = number; p->when = about[number].when; p->at = about[number].at;
        memcpy(&p->to, to, alen);
        memcpy(p->data, data, len);
        if (l == &video) {
            waiting += len;
            if (waiting > most_waiting) most_waiting = waiting;
        } else urgent_n++;
        l->head++;
        pthread_cond_signal(&more);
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

// Does this packet carry anything but video? It is a number, a header of 4 or 8 bytes with it,
// and messages one after another: class, type, number, length (16 bits at 4), 8 bytes in all.
static int not_video(const uint8_t *d, int len) {
    for (int h = 4; h <= 8; h += 4) {
        int at = h, seen = 0;
        while (at + 8 <= len) { seen |= d[at] == VIDEO ? 1 : 2; at += 8 + u16(d + at + 4); }
        if (at == len && seen) return seen >> 1;
    }
    return 0;                           // not understood: treat it as video
}

// Wi-Fi loses nothing up to about 20 Mbit/s here, and most of it at 100. Stay below.
static int room_on_wifi(int len, int64_t now) {
    static int64_t last;
    static double room;
    room += (now - last) * (WIFI_MBIT * 125.0);
    last = now;
    if (room > WIFI_BURST) room = WIFI_BURST;
    if (room < len) return 0;
    room -= len;
    return 1;
}

static void report(int64_t now) {
    static int64_t last;
    if (now - last < 60000) return;
    int first = !last;
    last = now;
    uint32_t got = atomic_exchange(&cable_got, 0), lost = atomic_exchange(&cable_lost, 0), wf = atomic_exchange(&wifi_first, 0), wake = atomic_exchange(&slow_wake, 0), snd = atomic_exchange(&slow_send, 0), quiet = atomic_exchange(&silence, 0), tl = atomic_exchange(&too_late, 0);
    uint32_t a = atomic_exchange(&asked, 0), e = atomic_exchange(&early, 0), w = atomic_exchange(&wifi_bytes, 0), u = atomic_exchange(&urgent_n, 0), o = atomic_exchange(&old_n, 0), f = atomic_exchange(&forgets, 0), b = atomic_exchange(&most_behind, 0);
    if (first) return;
    say("minute: the cable lost %.2f%% of %u packets, Wi-Fi was first with %u; the pacer woke up to %.1f ms late, sending took up to %.1f ms, the headset was silent for up to %u ms", got + lost ? 100. * lost / (got + lost) : 0., got + lost, wf, wake / 1e3, snd / 1e3, quiet);
    say("minute: %u pieces asked for again, %u of them had not left yet, %u were too late; %u urgent packets, %.2f Mbit/s of copies over Wi-Fi; %u old packets dropped, %u restarts, at most %u packets behind", a, e, tl, u, w * 8.0 / 60e6, o, f, b);
}

// The driver counts what the headset reports for each link, and starts from zero now and then.
static uint32_t grown(const void *link, int at, uint32_t *last) {
    uint32_t v = __atomic_load_n((const uint32_t *)((const uint8_t *)link + at), __ATOMIC_RELAXED), d = v >= *last ? v - *last : v;
    *last = v;
    return d;
}

static void count(const void *link, int64_t now) {
    static uint32_t a, b;
    static int64_t heard;
    uint32_t got = grown(link, 0x10, &a), lost = grown(link, 0x18, &b);
    atomic_fetch_add(&cable_got, got);
    atomic_fetch_add(&cable_lost, lost);
    if (!got && !lost) return;
    if (heard && now - heard < 10000) {
        longest(&silence, now - heard);
        static int times;
        if (now - heard > SILENT_MS && times++ < 200) say("nothing came from the headset for %d ms", (int)(now - heard));
    }
    heard = now;
}

// The driver calls this for each link in turn, one packet at a time.
static int send_hook(void *link, const void *data, int len, uint64_t when) {
    int64_t now = now_ms();
    int known = len >= 4;
    if (is_cable(link)) {
        atomic_store(&without, 0);
        if (known) {
            uint16_t n = u16(data);
            about[n].when = when;
            about[n].at = now_ns() / 1000;
            atomic_store(&clock_shift, (int64_t)(about[n].at - when));
            about[n].urgent = repeating || not_video(data, len);
            atomic_store(&newest, n);
            uint16_t behind = n - atomic_load(&left);
            if (behind > atomic_load(&most_behind) && behind < 0x8000) atomic_store(&most_behind, behind);
        }
        count(link, now);
        report(now);
        uint32_t c = __atomic_load_n((uint32_t *)((uint8_t *)link + 0x10), __ATOMIC_RELAXED);
        if (c != atomic_exchange(&confirmed, c) && c) atomic_store(&confirmed_at, now);
        return send_original(link, data, len, when);
    }
    static uint32_t first;
    atomic_fetch_add(&wifi_first, grown(link, 0x14, &first));
    int64_t at = atomic_load(&confirmed_at);
    int alive = at && now - at < QUIET_MS && atomic_fetch_add(&without, 1) < 32;   // 32 in a row: the cable is not in the list
    if (alive != atomic_exchange(&only_cable, alive)) {
        size_t most = __atomic_exchange_n(&most_waiting, 0, __ATOMIC_RELAXED);
        if (alive) say("video over the cable only");
        else say("cable went quiet, sending over every link again (%u packets kept off Wi-Fi so far, longest queue %.1f ms)", atomic_load(&held), most * 8.0 / PACE_MBIT / 1000);
    }
    if (alive) {
        uint16_t behind = atomic_load(&newest) - atomic_load(&left);
        int send = behind < AHEAD && (((repeating || (known && not_video(data, len))) && room_on_wifi(len, now)) || atomic_load(&held) % KEEP_ONE_IN == 0);
        atomic_fetch_add(&held, 1);
        if (!send) return 1;
        atomic_fetch_add(&wifi_bytes, len);
    }
    return send_original(link, data, len, when);
}

// The stream restarts: what was queued before "when" is not needed. The driver skips it in its
// own queue, this does the same here.
static void forget_hook(void *link, uint64_t when, int wake) {
    if (is_cable(link)) {
        pthread_mutex_lock(&lock);
        if (when > forget_when) { forget_when = when; atomic_fetch_add(&forgets, 1); }
        pthread_mutex_unlock(&lock);
    }
    forget_original(link, when, wake);
}

// ---- pieces the headset asks for again -------------------------------------------------

// The driver sends a piece again if it was sent more than 3 ms ago, and takes the moment it
// was queued for that. Here it can be waiting still: count from the moment it left.
static long again_hook(void *frame, const uint8_t *request) {
    uint8_t m[8 + 1024];
    int n = u16(request + 4) / 2, kept = 0;
    uint64_t began;
    memcpy(&began, (uint8_t *)frame + 0x10, 8);
    if (atomic_load(&only_cable) && now_ns() / 1000 - atomic_load(&clock_shift) - (int64_t)began > TOO_LATE_US) {
        atomic_fetch_add(&asked, n);
        atomic_fetch_add(&too_late, n);
        return 0;
    }
    if (atomic_load(&only_cable) && n && n <= 512) {
        pthread_mutex_lock(&lock);
        int64_t before = now_ns() - AGAIN_US * 1000LL;
        while (gone_tail + 1 < gone_head && gone[(gone_tail + 1) % 4096].at <= before) gone_tail++;
        int any = gone_tail != gone_head && gone[gone_tail % 4096].at <= before;
        uint32_t up_to = gone[gone_tail % 4096].when;
        pthread_mutex_unlock(&lock);
        memcpy(m, request, 8);
        for (int i = 0; i < n; i++) {
            uint16_t piece = u16(request + 8 + 2 * i);
            uint32_t sent;
            memcpy(&sent, (uint8_t *)frame + (piece == 0xffff ? 0x4438 : 0x438 + 4 * (piece & 0xfff)), 4);
            if (any && (piece == 0xffff || piece < 0x1000) && (int32_t)(sent - up_to) > 0) continue;
            memcpy(m + 8 + 2 * kept++, &piece, 2);
        }
        atomic_fetch_add(&asked, n);
        atomic_fetch_add(&early, n - kept);
        if (!kept) return 0;
        uint16_t bytes = 2 * kept;
        memcpy(m + 4, &bytes, 2);
        request = m;
    }
    repeating = 1;
    long r = again_original(frame, request);
    repeating = 0;
    return r;
}

static void *dlsym_hook(void *from, const char *name) { return encoder_function(name, dlsym(from, name), say); }

static void patch(void) {
    Dl_info i;
    if (!dladdr((void *)factory, &i)) return;
    uint8_t *base = i.dli_fbase;
    if ((uint8_t *)factory - base != 0x117d50) { say("unknown SteamVR version, nothing changed"); return; }
    for (unsigned k = 0; k < sizeof known / sizeof *known; k++)
        if (memcmp(base + known[k].at, known[k].is, known[k].n)) { say("unknown SteamVR version (%u), nothing changed", k); return; }
    void **link = (void **)(base + VTABLE), **frame = (void **)(base + FRAME);
    if (link[SEND_SLOT] != base + SEND || link[FORGET_SLOT] != base + FORGET || frame[AGAIN_SLOT] != base + AGAIN) { say("unknown SteamVR version (table), nothing changed"); return; }
    void **out = (void **)(base + SENDTO);
    if (*out != dlsym(RTLD_DEFAULT, "sendto")) { say("unknown SteamVR version (sendto), nothing changed"); return; }
    void **find = (void **)(base + DLSYM);
    if (*find != dlsym(RTLD_DEFAULT, "dlsym")) { say("unknown SteamVR version (dlsym), nothing changed"); return; }
    long page = sysconf(_SC_PAGESIZE);
    uint8_t *p = (uint8_t *)((uintptr_t)link & -page), *end = (uint8_t *)(frame + AGAIN_SLOT + 1);
    if (mprotect(p, end - p, PROT_READ | PROT_WRITE)) { say("could not change the tables"); return; }
    send_original = (send_t)link[SEND_SLOT];
    forget_original = (forget_t)link[FORGET_SLOT];
    again_original = (again_t)frame[AGAIN_SLOT];
    link[SEND_SLOT] = (void *)send_hook;
    link[FORGET_SLOT] = (void *)forget_hook;
    frame[AGAIN_SLOT] = (void *)again_hook;
    mprotect(p, end - p, PROT_READ);
    queue_calls[0] = base + QUEUE_1; queue_calls[1] = base + QUEUE_2;
    sendto_original = (sendto_t)*out;
    *out = (void *)sendto_hook;                                     // this table stays writable
    *find = (void *)dlsym_hook;
    say("ready: version 5, cable first, %d Mbit/s pace, even frames, up to %d Mbit/s of urgent copies over Wi-Fi", PACE_MBIT, WIFI_MBIT);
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
