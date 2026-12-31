// Sends video-like traffic to a real headset over the cable, through the driver's own
// sendto(): 90 bursts a second of echo requests, one a second four times the size (a full frame). Shows how many come back.
// cable <driver .so> <original .so> <address%interface> <Mbit/s> <seconds>
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <link.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
typedef ssize_t (*sendto_t)(int, const void *, size_t, int, const struct sockaddr *, socklen_t);
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
int main(int c, char **v) {
    if (c < 6) return 1;
    void *h = dlopen(v[1], RTLD_NOW | RTLD_LOCAL), *o = h ? dlopen(v[2], RTLD_NOW | RTLD_NOLOAD) : 0;
    if (!o) { puts(dlerror()); return 1; }
    struct link_map *m; dlinfo(o, RTLD_DI_LINKMAP, &m);
    sendto_t out = *(sendto_t *)(m->l_addr + 0x2be450);
    int s = socket(AF_INET6, SOCK_DGRAM | SOCK_NONBLOCK, IPPROTO_ICMPV6), b = 4 << 20;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, &b, 4); setsockopt(s, SOL_SOCKET, SO_SNDBUF, &b, 4);
    struct sockaddr_storage to = {0}; struct sockaddr_in6 *a = (void *)&to; char t[100]; snprintf(t, 100, "%s", v[3]);
    char *p = strchr(t, '%'); if (p) { *p = 0; a->sin6_scope_id = if_nametoindex(p + 1); }
    a->sin6_family = AF_INET6; inet_pton(AF_INET6, t, &a->sin6_addr);
    int per = atof(v[4]) * 1e6 / 8 / 1408 / 90; double T = atof(v[5]), t0 = now(), call = 0, sum = 0, mx = 0; long sent = 0, no = 0, got = 0; uint8_t d[1400] = {128}, r[2000];
    for (long f = 0; f < T * 90 + 60; f++) {
        double q = now();
        if (f < T * 90) for (int i = 0; i < per * (f % 90 == 45 ? 4 : 1); i++) { double n = now(); memcpy(d + 8, &n, 8); d[7] = sent; while (out(s, d, 1400, 0x4000, (void *)&to, 128) != 1400) { no++; if (errno != EAGAIN) break; } sent++; }
        call += now() - q;
        for (double e; (e = t0 + (f + 1) / 90. - now()) > 0;) { struct pollfd w = {s, POLLIN, 0}; poll(&w, 1, e * 1000 + 1); while (recv(s, r, 2000, 0) > 16) { double n = now(), z; memcpy(&z, r + 8, 8); got++; sum += n - z; if (n - z > mx) mx = n - z; } }
    }
    printf("%s Mbit/s: sent %ld, told to wait %ld, lost %.2f%%, reply avg %.1f ms max %.1f ms, driver busy %.2f ms a frame\n", v[4], sent, no, sent ? 100. * (sent - got) / sent : 0, got ? sum / got * 1e3 : 0, mx * 1e3, call / (T * 90) * 1e3);
    dlclose(o); dlclose(h); return 0;
}
