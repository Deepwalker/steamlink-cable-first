// Frames of an even size.
//
// The cable has 11 ms for a frame, about 800 KB. Steam Link asks the video encoder for a
// variable bitrate with a buffer of one frame, and gets a tiny frame, then a huge one, in
// turns: up to twice the average. Here it asks for a constant bitrate, the same number.
//
// When the headset loses a frame it asks for a full one, and Steam Link resets the encoder
// for it. That frame comes out three or more times bigger than usual, is late again, is
// asked for again, and the picture stands still. Here the encoder is told how strongly to
// compress a full frame at least; the number follows the size the last ones came out at.
//
// A simple picture (a menu, the map) is coded almost without loss at this bitrate. When it
// changes to a complex one at once, the first frame is coded as finely: 2800 KB. So no frame is
// compressed less than LEAST_QP, which cannot be told from the original by eye.
#include "encoder.h"
#include <math.h>
#include <stdint.h>
#include <string.h>

// The parts of the Vulkan structures that are used (vulkan_core.h, 64-bit).
enum { RATE_CONTROL = 2, IDR = 3, CONSTANT = 2, VARIABLE = 4 };
enum { S_CONTROL = 1000023010, S_RATE = 1000299001, S_LAYER = 1000299002, S_H265_RATE = 1000039009, S_H265_LAYER = 1000039010, S_H265_PICTURE = 1000039003, S_QUALITY = 1000299008 };
typedef struct any { uint32_t type; const struct any *next; } any;
typedef struct { any h; uint32_t flags; } control;
typedef struct { any h; uint64_t average, max; uint32_t fps_num, fps_den; } layer;
typedef struct { any h; uint32_t flags, mode, layers; const layer *layer; uint32_t buffer_ms, start_ms; } rate;
typedef struct { any h; uint32_t v[6]; } h265_rate;
typedef struct { any h; uint32_t use_min, min_i, min_p, min_b, use_max, max_i, max_p, max_b, v[4]; } h265_layer;
typedef struct { any h; uint32_t level; } quality;
typedef struct { any h; uint32_t flags; uint64_t session, parameters; uint32_t slots; const void *slot; } begin;
typedef struct { any h; uint32_t slices; const void *slice; const struct { uint32_t flags, kind; } *picture; } h265_picture;

static void (*say)(const char *, ...);
static void (*begin_original)(void *, const begin *);
static void (*control_original)(void *, const control *);
static void (*encode_original)(void *, const any *);
static int (*create_original)(void *, const void *, const void *, uint64_t *);
static void (*query_original)(void *, uint64_t, uint32_t, uint32_t);
static int (*result_original)(void *, uint64_t, uint32_t, uint32_t, size_t, void *, uint64_t, uint32_t);
static void *(*instance_original)(void *, const char *), *(*device_original)(void *, const char *);

// One video session: what Steam Link asked for last.
typedef struct { uint64_t id; int known, small, min_qp; rate r; layer l; h265_rate hr; h265_layer hl; quality q; } session;
static session all[8];
static __thread session *now;           // the one the command buffer of this thread is for
static __thread uint32_t query;         // and the slot its frame size will be in
static __thread uint64_t query_pool;
static struct { uint64_t pool; session *s; int full, qp; } asked[64];
static int told, fulls;

static session *get(uint64_t id) {
    for (int i = 0; i < 8; i++) if (all[i].id == id) return &all[i];
    for (int i = 0; i < 8; i++) {
        uint64_t none = 0;
        if (__atomic_compare_exchange_n(&all[i].id, &none, id, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) { all[i].min_qp = FULL_QP; return &all[i]; }
    }
    return 0;                           // more than eight: leave it alone
}

static const any *find(const any *a, uint32_t type) {
    while (a && a->type != type) a = a->next;
    return a;
}

// Copy the settings, with a constant bitrate. Anything but H.265 with one layer: hands off.
static int keep(session *s, const rate *r) {
    s->known = 0;
    if (r->layers != 1 || !r->layer || r->layer->h.type != S_LAYER || (r->mode != VARIABLE && r->mode != CONSTANT) || !r->layer->average) return 0;
    const any *hl = r->layer->h.next, *hr = 0, *q = 0;
    if (!hl || hl->type != S_H265_LAYER || hl->next) return 0;
    for (const any *x = r->h.next; x; x = x->next)
        if (x->type == S_H265_RATE) hr = x;
        else if (x->type == S_QUALITY) q = x;
        else return 0;
    s->r = *r; s->l = *r->layer;
    memcpy(&s->hl, hl, sizeof s->hl);
    if (!s->hl.use_min) { s->hl.use_min = 1; s->hl.min_i = s->hl.min_p = s->hl.min_b = 0; }
    if (s->hl.min_i < LEAST_QP) s->hl.min_i = LEAST_QP;
    if (s->hl.min_p < LEAST_QP) s->hl.min_p = LEAST_QP;
    if (s->hl.min_b < LEAST_QP) s->hl.min_b = LEAST_QP;
    s->r.mode = CONSTANT;
    s->l.max = s->l.average;
    s->l.h.next = &s->hl.h;
    s->r.h.next = 0;
    if (q) { s->q.h.type = q->type; s->q.h.next = 0; s->q.level = ((const quality *)q)->level; s->r.h.next = &s->q.h; }
    if (hr) { memcpy(&s->hr, hr, sizeof s->hr); s->hr.h.next = s->r.h.next; s->r.h.next = &s->hr.h; }
    s->r.layer = &s->l;
    return s->known = 1;
}

// The settings once more; a full frame with a lower limit on how strongly it is compressed.
static void ask(session *s, void *cmd, int min_qp) {
    h265_layer h = s->hl;
    layer l = s->l;
    rate r = s->r;
    h265_rate hr = s->hr;
    if (min_qp) {
        if (!h.use_min) { h.use_min = 1; h.min_i = h.min_p = h.min_b = 0; }
        if ((int)h.min_i < min_qp) h.min_i = min_qp;
        if (h.use_max && h.max_i < h.min_i) h.max_i = h.min_i;
    }
    l.h.next = &h.h;
    r.layer = &l;
    if (r.h.next && r.h.next->type == S_H265_RATE) { hr.h.next = 0; r.h.next = &hr.h; } else r.h.next = 0;
    control c = {{S_CONTROL, &r.h}, RATE_CONTROL};
    control_original(cmd, &c);
}

static void begin_hook(void *cmd, const begin *b) {
    now = get(b->session);
    if (now && b->h.next && b->h.next->type == S_RATE && keep(now, (const rate *)b->h.next)) {
        begin d = *b;
        d.h.next = &now->r.h;
        begin_original(cmd, &d);
        return;
    }
    begin_original(cmd, b);
}

static void control_hook(void *cmd, const control *c) {
    session *s = now;
    const rate *r = c->h.next && c->h.next->type == S_RATE && c->flags & RATE_CONTROL ? (const rate *)c->h.next : 0;
    if (!s || !r) { control_original(cmd, c); return; }
    h265_layer was = {0};               // what Steam Link asks for, for the log
    const any *hl = r->layers && r->layer ? find(r->layer->h.next, S_H265_LAYER) : 0;
    if (hl) memcpy(&was, hl, sizeof was);
    int ok = keep(s, r);
    if (!told++ && say && r->layers && r->layer)
        say("encoder: mode %u, %llu Mbit/s (max %llu), %.1f fps, buffer %u ms (starts at %u), limits %u %u-%u, %u %u-%u%s", r->mode, (unsigned long long)r->layer->average / 1000000, (unsigned long long)r->layer->max / 1000000,
            (double)r->layer->fps_num / r->layer->fps_den, r->buffer_ms, r->start_ms, was.use_min, was.min_i, was.min_p, was.use_max, was.max_i, was.max_p, ok ? ", made constant" : ", not supported: left alone");
    if (!ok) { control_original(cmd, c); return; }
    control d = *c;
    d.h.next = &s->r.h;
    s->small = 0;
    control_original(cmd, &d);
}

static void encode_hook(void *cmd, const any *e) {
    session *s = now;
    const h265_picture *p = (const h265_picture *)find(e->next, S_H265_PICTURE);
    int full = 0, qp = 0;
    if (s && s->known && p && p->picture) {
        full = p->picture->kind == IDR;
        if (full) { ask(s, cmd, qp = __atomic_load_n(&s->min_qp, __ATOMIC_RELAXED)); s->small = 1; }
        else if (s->small) { ask(s, cmd, 0); s->small = 0; }
    }
    if (query < 64) { asked[query].pool = query_pool; asked[query].s = s; asked[query].full = full; asked[query].qp = qp; }
    encode_original(cmd, e);
}

static void query_hook(void *cmd, uint64_t pool, uint32_t at, uint32_t flags) {
    query = at; query_pool = pool;
    query_original(cmd, pool, at, flags);
}

// Steam Link reads the size of a finished frame: {offset, bytes, status}.
static int result_hook(void *dev, uint64_t pool, uint32_t first, uint32_t count, size_t size, void *data, uint64_t stride, uint32_t flags) {
    int r = result_original(dev, pool, first, count, size, data, stride, flags);
    size_t one = flags & 1 ? 8 : 4;
    if (r || first >= 64 || count != 1 || size != 3 * one || !(flags & 16) || asked[first].pool != pool || !asked[first].full) return r;
    session *s = asked[first].s;
    uint64_t bytes = one == 8 ? ((uint64_t *)data)[1] : ((uint32_t *)data)[1];
    asked[first].full = 0;
    if (!s || bytes < 1000) return r;
    // six steps make a full frame about 1.7 times smaller; go back down half as fast
    int qp = asked[first].qp, was = qp;
    double d = 7.8 * log2((double)bytes / FULL_BYTES);
    qp += (int)lround(d > 0 ? d : d / 2);
    qp = qp < 24 ? 24 : qp > 51 ? 51 : qp;
    __atomic_store_n(&s->min_qp, qp, __ATOMIC_RELAXED);
    if (say && (fulls++ < 20 || fulls % 50 == 0)) say("full frame %d: %llu KB at %d, next at %d", fulls, (unsigned long long)bytes / 1000, was, qp);
    return r;
}

static int create_hook(void *dev, const void *info, const void *alloc, uint64_t *id) {
    int r = create_original(dev, info, alloc, id);
    if (!r) for (int i = 0; i < 8; i++) if (all[i].id == *id) memset(&all[i], 0, sizeof all[i]);     // a new one at an old address
    return r;
}

static void *wrap(const char *name, void *real);

static void *instance_hook(void *of, const char *name) { return wrap(name, instance_original(of, name)); }
static void *device_hook(void *of, const char *name) { return wrap(name, device_original(of, name)); }

static void *wrap(const char *name, void *real) {
    static const struct { const char *name; void *ours; void **original; } f[] = {
        {"vkGetInstanceProcAddr", instance_hook, (void **)&instance_original},
        {"vkGetDeviceProcAddr", device_hook, (void **)&device_original},
        {"vkCreateVideoSessionKHR", create_hook, (void **)&create_original},
        {"vkCmdBeginVideoCodingKHR", begin_hook, (void **)&begin_original},
        {"vkCmdControlVideoCodingKHR", control_hook, (void **)&control_original},
        {"vkCmdEncodeVideoKHR", encode_hook, (void **)&encode_original},
        {"vkCmdBeginQuery", query_hook, (void **)&query_original},
        {"vkGetQueryPoolResults", result_hook, (void **)&result_original},
    };
    for (unsigned i = 0; real && i < sizeof f / sizeof *f; i++)
        if (!strcmp(name, f[i].name)) { *f[i].original = real; return f[i].ours; }
    return real;
}

void *encoder_function(const char *name, void *real, void (*log)(const char *, ...)) {
    say = log;
    return wrap(name, real);
}
