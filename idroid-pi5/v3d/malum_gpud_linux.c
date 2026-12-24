/*
 * Project Malum -- malum_gpud: the GPU process behind WindowServer's Metal plug-in.
 *
 * Receives the Metal command stream of malum_gpu_proto.h and runs it on the Pi 5's V3D 7.1 through the HakiOS/DarwinTV
 * Metal-over-Gallium library (air_metal.c, MIT, Copyright (c) 2026 HakiOS contributors) and Mesa's v3d driver.
 *
 *   malum_gpud LIB.metallib MANIFEST        (LIB: QuartzCore's default.metallib; MANIFEST: rwa/mk_manifest.py's output)
 *
 * The plug-in is arm64e and freestanding and cannot link Mesa, which is why this is a process of its own.
 * SPDX-License-Identifier: MIT
 */
#include <math.h>
#include <errno.h>
#include <malloc.h>
#include <execinfo.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <time.h>
#include <ucontext.h>

#include <linux/dma-buf.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include "air_metal.h"
#include "nir_air.h"
#include "util/ralloc.h"
#include "malum_gpu_proto.h"

static struct air_metallib qc_lib;
/* ---- manifest -------------------------------------------------------------------------------------------------- */
struct spec {
    char name[96], base[64];
    struct rwa_constant c[96];
    unsigned nc;
    void *bc;
    size_t bcsize;
};
static struct spec specs[2048];
static unsigned nspecs;

struct pipe_ent {
    char label[160];
    struct spec *v, *fs;
    struct rwa_render_shape shape;
};
static struct pipe_ent pipes[2048];
static unsigned npipes;

enum pipeline_state { PIPE_QUEUED, PIPE_BUILDING, PIPE_READY };

struct rcache {
    const struct pipe_ent *pipeline;
    unsigned fmt;
    enum pipeline_state state;
    int requested, warm;
    struct rwa_render *r;
    struct rwa_render_info info;
    struct rwa_texture_decl td[16]; /* the fragment stage's textures, as the module declares them */
    unsigned ntd;
    char why[600];
};
static struct rcache rcaches[4096];
static unsigned nrcache, nwarm;
static pthread_mutex_t pipeline_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pipeline_work = PTHREAD_COND_INITIALIZER;
static pthread_cond_t pipeline_done = PTHREAD_COND_INITIALIZER;

/* RWA takes this lock during the Gallium phase of creation. AIR translation can run beside drawing. */
static pthread_mutex_t pipe_lock = PTHREAD_MUTEX_INITIALIZER;
static void pipe_enter(void) {
    pthread_mutex_lock(&pipe_lock);
}
static void pipe_leave(void) {
    pthread_mutex_unlock(&pipe_lock);
}

static unsigned hexval(const char *h, uint8_t *out) {
    unsigned n = (unsigned)strlen(h) / 2;
    if (n > 32) n = 32;
    for (unsigned i = 0; i < n; i++) {
        unsigned v = 0;
        sscanf(h + 2 * i, "%2x", &v);
        out[i] = (uint8_t)v;
    }
    return n;
}

static struct spec *find_spec(const char *name) {
    for (unsigned i = 0; i < nspecs; i++)
        if (!strcmp(specs[i].name, name)) return &specs[i];
    return NULL;
}

static const struct pipe_ent *find_pipeline(const char *label);
static int read_manifest(const char *manifest);
static int load_manifest(const char *libpath, const char *manifest) {
    int fd = open(libpath, O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st)) {
        perror(libpath);
        return -1;
    }
    void *data = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (data == MAP_FAILED) {
        perror("mmap");
        return -1;
    }
    void *ctx = ralloc_context(NULL);
#define lib qc_lib
    const char *err = NULL;
    if (!air_metallib_parse(ctx, data, (size_t)st.st_size, &lib, &err)) {
        printf("metallib: %s\n", err ? err : "?");
        return -1;
    }
    return read_manifest(manifest);
}

/* Adds what the file has that the tables have not. Run at the start and again when a pipeline is missing: learn.py on
 * the Pi writes down the pipelines CoreAnimation makes as it makes them. */
static const char *manifest_path;
static struct timespec manifest_time;
static int read_manifest(const char *manifest) {
    struct stat st;
    FILE *f = fopen(manifest, "r");
    if (!f) {
        perror(manifest);
        return -1;
    }
    manifest_path = manifest;
    if (!fstat(fileno(f), &st)) manifest_time = st.st_mtim;
    static char line[8192];
    while (fgets(line, sizeof line, f)) {
        char *tok[160]; /* a fragment shader of Darwin 27 has 60 constants */
        unsigned nt = 0;
        for (char *p = strtok(line, " \r\n"); p && nt < 160; p = strtok(NULL, " \r\n"))
            tok[nt++] = p;
        if (!nt) continue;
        if (tok[0][0] == 'S' && nt >= 3 && nspecs < 2048 && !find_spec(tok[1])) {
            struct spec *s = &specs[nspecs++];
            snprintf(s->name, sizeof s->name, "%s", tok[1]);
            snprintf(s->base, sizeof s->base, "%s", tok[2]);
            for (unsigned i = 3; i < nt && s->nc < 96; i++) {
                char *eq = strchr(tok[i], '=');
                if (!eq) continue;
                *eq = 0;
                s->c[s->nc].index = (unsigned)atoi(tok[i]);
                s->c[s->nc].size = hexval(eq + 1, s->c[s->nc].bytes);
                s->nc++;
            }
            const struct air_metallib_function *fn = NULL;
            for (unsigned i = 0; i < lib.num_functions; i++)
                if (lib.functions[i].name && !strcmp(lib.functions[i].name, s->base)) fn = &lib.functions[i];
            if (fn) {
                s->bcsize = fn->bitcode_size;
                s->bc = malloc(s->bcsize);
                memcpy(s->bc, fn->bitcode, s->bcsize);
                rwa_constants_register(s->bc, s->bcsize, s->c, s->nc);
            }
        } else if (tok[0][0] == 'P' && nt >= 5 && npipes < 2048 && !find_pipeline(tok[1])) {
            struct spec *v = find_spec(tok[2]), *fs = find_spec(tok[3]);
            if (!v || !fs || !v->bc || !fs->bc) continue;
            struct pipe_ent *pe = &pipes[npipes++];
            memset(pe, 0, sizeof *pe);
            snprintf(pe->label, sizeof pe->label, "%s", tok[1]);
            pe->v = v;
            pe->fs = fs;
            struct rwa_render_shape *shape = &pe->shape;
            shape->color_format[0] = (unsigned)atoi(tok[4]);
            shape->color_count = 1;
            shape->sample_count = 1;
            if (nt >= 12 && atoi(tok[5])) {
                shape->color_blend_count = 1;
                shape->color_blend[0] =
                    (struct rwa_color_blend){.blending_enabled = 1,
                                             .rgb_blend_operation = (unsigned)atoi(tok[6]),
                                             .alpha_blend_operation = (unsigned)atoi(tok[6]),
                                             .source_rgb_blend_factor = (unsigned)atoi(tok[7]),
                                             .destination_rgb_blend_factor = (unsigned)atoi(tok[8]),
                                             .source_alpha_blend_factor = (unsigned)atoi(tok[9]),
                                             .destination_alpha_blend_factor = (unsigned)atoi(tok[10]),
                                             .write_mask = (unsigned)atoi(tok[11])};
            }
            for (unsigned i = 12; i < nt; i++) {
                unsigned a, b, c, d;
                if (tok[i][0] == 'a' && sscanf(tok[i] + 1, "%u:%u:%u:%u", &a, &b, &c, &d) == 4 &&
                    a < RWA_MAX_VERTEX_ATTRIBUTES && d < RWA_MAX_VERTEX_BUFFERS)
                    shape->vertex_attribute[a] =
                        (struct rwa_vertex_attribute){.format = b, .offset = c, .buffer_index = d};
                else if (tok[i][0] == 'l' && sscanf(tok[i] + 1, "%u:%u:%u:%u", &a, &b, &c, &d) == 4 &&
                         a < RWA_MAX_VERTEX_BUFFERS)
                    shape->vertex_layout[a] =
                        (struct rwa_vertex_layout){.stride = b, .step_function = c, .step_rate = d};
            }
        }
    }
    fclose(f);
    printf("manifest: %u specs, %u pipelines\n", nspecs, npipes);
    return 0;
}
#undef lib

/* ---- device state ----------------------------------------------------------------------------------------------- */
static struct rwa_device *dev;

/* Which squares of 64 pixels of a screen-sized texture, a bit each: drawn, since it was last shown; lack, what
 * other textures put on the screen since then. Copies between the screen's textures move only those. */
struct marks {
    uint64_t drawn[64], lack[64];
};
struct tex {
    uint64_t id;
    struct rwa_texture *t;
    unsigned w, h, fmt, bpp;
    int rt, wr;     /* wr: made so that a kernel can write it */
    unsigned real; /* the format it is kept in: V3D has no storage image of BGRA8, so those are RGBA8, and it cannot
                    * draw into A8 (CoreAnimation's text and corner masks), so those are RGBA8 with black colour */
    uint64_t last_use;
    unsigned dx0, dy0, dx1, dy1;
    uint64_t shown; /* the frame it was last put on the screen in, 0 never */
    struct marks *mk; /* NULL for small textures */
    int stale; /* gave its picture to the other screen texture (catch_up): brought up to date when it is read */
    unsigned ox0, oy0, ox1, oy1; /* what changed on the screen since then: the copy macOS keeps of it lacks it */
};
static void mark_box(uint64_t to[64], long x0, long y0, long x1, long y1) { /* inside 4096 x 4096 */
    if (x1 <= x0 || y1 <= y0) return;
    const unsigned c0 = (unsigned)x0 / 64, n = (unsigned)(x1 - 1) / 64 - c0 + 1;
    const uint64_t bits = (n >= 64 ? ~0ull : (1ull << n) - 1) << c0;
    for (long y = y0 / 64; y <= (y1 - 1) / 64; y++) to[y] |= bits;
}
static void dirty_full(struct tex *t) {
    if (t->mk) memset(t->mk->drawn, 0xff, sizeof t->mk->drawn);
    t->dx0 = 0;
    t->dy0 = 0;
    t->dx1 = t->w;
    t->dy1 = t->h;
}
static void dirty_box(struct tex *t, long x, long y, long w, long h, const uint64_t *squares) {
    long x1 = x + w, y1 = y + h;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x1 > (long)t->w) x1 = t->w;
    if (y1 > (long)t->h) y1 = t->h;
    if (x1 <= x || y1 <= y) return;
    if (t->mk && squares) for (unsigned i = 0; i < 64; i++) t->mk->drawn[i] |= squares[i];
    else if (t->mk) mark_box(t->mk->drawn, x, y, x1, y1);
    if (t->dx1 <= t->dx0 || t->dy1 <= t->dy0) {
        t->dx0 = (unsigned)x;
        t->dy0 = (unsigned)y;
        t->dx1 = (unsigned)x1;
        t->dy1 = (unsigned)y1;
        return;
    }
    if ((unsigned)x < t->dx0) t->dx0 = (unsigned)x;
    if ((unsigned)y < t->dy0) t->dy0 = (unsigned)y;
    if ((unsigned)x1 > t->dx1) t->dx1 = (unsigned)x1;
    if ((unsigned)y1 > t->dy1) t->dy1 = (unsigned)y1;
}
static void dirty_add(struct tex *t, long x, long y, long w, long h) { dirty_box(t, x, y, w, h, NULL); }
#define MAX_TEX 16384u /* a few Finder windows alone take over a thousand */
static struct tex texs[MAX_TEX];
static unsigned ntex;
static uint64_t frame_no;
static uint32_t client_caps;
static uint64_t textures_released;
static int dirty_since_finish;

static struct tex *tex_find(uint64_t id) {
    static uint16_t at[8192]; /* where an ID was last; entries move, so it is only a hint */
    uint16_t *hint = &at[(id ^ id >> 13 ^ id >> 26) & 8191];
    if (*hint < ntex && texs[*hint].id == id) return &texs[*hint];
    for (unsigned i = 0; i < ntex; i++)
        if (texs[i].id == id) {
            *hint = (uint16_t)i;
            return &texs[i];
        }
    return NULL;
}

static unsigned fmt_bpp(unsigned fmt) {
    switch (fmt) {
    case 1:
    case 10:
        return 1;
    case 20: case 22: case 23: case 24: case 25: case 30: case 31: case 32: case 33: case 34: case 40: case 41: case 42: case 43:
        return 2;
    case 103: case 104: case 105: case 110: case 112: case 113: case 114: case 115: case 260: case 552: case 553:
        return 8;
    case 123: case 124: case 125:
        return 16;
    default:
        return 4;
    }
}

static double now_ms(void);
/* where a frame's time goes; written to the log while the file TRACE_FLAG is there */
#define TRACE_FLAG "/tmp/malum-trace"
static struct {
    double begin, end, busy, fin, tex, draw;
    unsigned nfin, ntex, ndraw;
    unsigned long long bytes;
} tr;

static void finish(void) {
    char why[300] = "";
    if (dirty_since_finish) {
        const double t = now_ms();
        if (rwa_finish(dev, why, sizeof why)) printf("finish: %s\n", why);
        tr.fin += now_ms() - t;
        tr.nfin++;
    }
    dirty_since_finish = 0;
}

static void tex_bury(struct rwa_texture *t);
static void tex_drop(struct tex *e) {
    tex_bury(e->t);
    free(e->mk);
    *e = texs[--ntex];
}

static struct tex *tex_make_usage(uint64_t id, unsigned w, unsigned h, unsigned fmt, int rt, int wr, char *why, size_t ws) {
    if (ntex >= MAX_TEX) {
        snprintf(why, ws, "texture table full");
        return NULL;
    }
    const unsigned real = fmt == 1 ? 70 : wr && (fmt == 80 || fmt == 81) ? fmt - 10 : fmt;
    struct rwa_texture_shape sh = {
        .pixel_format = real,
        .type = 2,
        .width = w,
        .height = h,
        .depth = 1,
        .array_length = 1,
        .mip_levels = 1,
        .sample_count = 1,
        .usage = 1 | 4 | (wr ? 2 : 0)}; /* read + render target: a texture CoreAnimation sent may be drawn into later */
    struct rwa_texture *t = rwa_texture_create(dev, &sh, why, ws);
    if (!t) return NULL;
    struct tex *e = &texs[ntex++];
    memset(e, 0, sizeof *e); /* the place may be a dropped texture's */
    if (w >= 1024 && h >= 512 && w <= 4096 && h <= 4096 && (e->mk = malloc(sizeof *e->mk))) memset(e->mk, 0xff, sizeof *e->mk);
    e->id = id;
    e->t = t;
    e->w = w;
    e->h = h;
    e->fmt = fmt;
    e->bpp = fmt_bpp(fmt);
    e->rt = rt;
    e->wr = wr;
    e->real = real;
    e->dx0 = e->dy0 = e->dx1 = e->dy1 = 0;
    e->last_use = frame_no;
    return e;
}
static struct tex *tex_make(uint64_t id, unsigned w, unsigned h, unsigned fmt, int rt, char *why, size_t ws) {
    return tex_make_usage(id, w, h, fmt, rt, 0, why, ws);
}

static uint64_t tex_bytes(void) {
    uint64_t n = 0;
    for (unsigned i = 0; i < ntex; i++)
        n += (uint64_t)texs[i].w * texs[i].h * fmt_bpp(texs[i].real);
    return n;
}

static void evict(void) {
    const uint64_t limit = 700ull << 20, target = 500ull << 20;
    /* Legacy clients never send releases. A negotiated client retains texture
     * IDs across presents, including render targets reused by later passes. */
    if ((client_caps & MG_CAP_TEX_RELEASE) || tex_bytes() < limit) return;
    while (tex_bytes() > target) {
        struct tex *old = NULL;
        for (unsigned i = 0; i < ntex; i++)
            if (texs[i].last_use + 2 < frame_no && (!old || texs[i].last_use < old->last_use)) old = &texs[i];
        if (!old) break;
        tex_drop(old);
    }
}

/* ---- upload pool: one ring of big buffers per frame, so a draw does not make a buffer object per argument --------------- */
struct pool_buf {
    struct rwa_buffer *b;
    size_t cap, used;
};
/* Two sets: while the GPU still reads the last frame's, the next frame is put into the other. */
static struct pool_set {
    struct pool_buf pool[64];
    unsigned npool;
    struct rwa_buffer *oversize[64];
    unsigned noversize;
    struct rwa_texture *dead[2048]; /* textures this frame may still use */
    unsigned ndead;
} pools[2], *ps = &pools[0];
#define POOL_BUF (4u << 20)
/* A shader may declare an argument far larger than what the application binds (128 KB for glyph masks), and a draw whose
 * argument ends closer than that to the end of its buffer is refused. So every buffer has this much behind what is handed out. */
#define POOL_TAIL (256u << 10)

static int pool_alloc(const void *bytes, size_t len, struct rwa_buffer **out, size_t *off) {
    char why[300] = "";
    if (!len) return -1;
    size_t need = (len + 255) & ~(size_t)255;
    if (need > POOL_BUF) {
        if (ps->noversize >= 64) return -1;
        struct rwa_buffer *b = rwa_buffer_create(dev, need + POOL_TAIL, why, sizeof why);
        if (!b) return -1;
        memcpy(rwa_buffer_map(b), bytes, len);
        ps->oversize[ps->noversize++] = b;
        *out = b;
        *off = 0;
        return 0;
    }
    for (unsigned i = 0; i <= ps->npool; i++) {
        if (i == ps->npool) {
            if (ps->npool >= 64) return -1;
            ps->pool[ps->npool].b = rwa_buffer_create(dev, POOL_BUF + POOL_TAIL, why, sizeof why);
            if (!ps->pool[ps->npool].b) return -1;
            ps->pool[ps->npool].cap = POOL_BUF;
            ps->pool[ps->npool].used = 0;
            ps->npool++;
        }
        if (ps->pool[i].used + need <= ps->pool[i].cap) {
            memcpy((uint8_t *)rwa_buffer_map(ps->pool[i].b) + ps->pool[i].used, bytes, len);
            *out = ps->pool[i].b;
            *off = ps->pool[i].used;
            ps->pool[i].used += need;
            return 0;
        }
    }
    return -1;
}

static void pool_reset(void) {
    for (unsigned i = 0; i < ps->npool; i++)
        ps->pool[i].used = 0;
    for (unsigned i = 0; i < ps->noversize; i++)
        rwa_buffer_destroy(ps->oversize[i]);
    ps->noversize = 0;
    for (unsigned i = 0; i < ps->ndead; i++) rwa_texture_destroy(ps->dead[i]);
    ps->ndead = 0;
}

/* The desktop is still: give back what one large frame took. The pools only ever grew, to as much as 2 x 64 x 4 MB, and all of it
 * is pinned memory on a machine with 4 GB. */
static void finish(void);
static void settle(void);
static void trim(void) {
    settle();
    finish();
    struct pool_set *now = ps;
    unsigned gone = 0;
    for (unsigned k = 0; k < 2; k++) {
        ps = &pools[k];
        gone += ps->ndead + ps->noversize;
        pool_reset();
        for (; ps->npool > 1; gone++) rwa_buffer_destroy(ps->pool[--ps->npool].b);
    }
    ps = now;
    malloc_trim(0);
    if (gone && !access(TRACE_FLAG, F_OK)) { extern void v3d_bo_report(void); printf("still: gave back %u; now %u textures %llu MB\n", gone, ntex, (unsigned long long)tex_bytes() >> 20); v3d_bo_report(); }
}

/* gone from the table at once, and destroyed when the frame it may be in is done: waiting here cut the frame in two */
static void tex_bury(struct rwa_texture *t) {
    if (ps->ndead == sizeof ps->dead / sizeof ps->dead[0]) {
        finish();
        rwa_texture_destroy(t);
        return;
    }
    ps->dead[ps->ndead++] = t;
}

/* ---- draw accounting --------------------------------------------------------------------------------------------- */
static unsigned n_draws, n_ok, n_refused;
static int logged_drawn;
static char sentences[32][220];
static unsigned sentence_n[32], nsent;

static void note(const char *label, const char *why) {
    char key[220];
    snprintf(key, sizeof key, "%.60s: %.150s", label, why);
    for (unsigned i = 0; i < nsent; i++)
        if (!strcmp(sentences[i], key)) {
            sentence_n[i]++;
            return;
        }
    if (nsent < 32) {
        snprintf(sentences[nsent], sizeof sentences[0], "%s", key);
        sentence_n[nsent++] = 1;
        printf("refusal: %s\n", key);
    }
}

static void swap_rb(uint8_t *p, size_t texels) {
    for (size_t i = 0; i < texels; i++, p += 4) {
        const uint8_t r = p[0];
        p[0] = p[2];
        p[2] = r;
    }
}

/* texels in the texture's own format, to and from the one it is kept in */
static int tex_put(struct tex *e, const unsigned o[3], const unsigned s[3], const uint8_t *src, size_t pitch, char *why,
                   size_t ws) {
    if (e->real == e->fmt) return rwa_texture_write(e->t, 0, 0, o, s, src, pitch, why, ws);
    uint8_t *p = calloc((size_t)s[0] * s[1], 4);
    if (!p) {
        snprintf(why, ws, "out of memory");
        return -1;
    }
    for (unsigned y = 0; y < s[1]; y++) {
        uint8_t *q = p + (size_t)y * s[0] * 4;
        if (e->fmt == 1)
            for (unsigned x = 0; x < s[0]; x++) q[x * 4 + 3] = src[y * pitch + x];
        else {
            memcpy(q, src + y * pitch, (size_t)s[0] * 4);
            swap_rb(q, s[0]);
        }
    }
    int rc = rwa_texture_write(e->t, 0, 0, o, s, p, s[0] * 4, why, ws);
    free(p);
    return rc;
}

static int tex_get(struct tex *e, const unsigned o[3], const unsigned s[3], uint8_t *dst, size_t pitch, char *why,
                   size_t ws) {
    if (e->real == e->fmt) return rwa_texture_read(e->t, 0, 0, o, s, dst, pitch, why, ws);
    uint8_t *p = malloc((size_t)s[0] * s[1] * 4);
    if (!p) {
        snprintf(why, ws, "out of memory");
        return -1;
    }
    int rc = rwa_texture_read(e->t, 0, 0, o, s, p, s[0] * 4, why, ws);
    for (unsigned y = 0; y < s[1] && !rc; y++) {
        uint8_t *q = p + (size_t)y * s[0] * 4;
        if (e->fmt == 1)
            for (unsigned x = 0; x < s[0]; x++) dst[y * pitch + x] = q[x * 4 + 3];
        else {
            swap_rb(q, s[0]);
            memcpy(dst + y * pitch, q, (size_t)s[0] * 4);
        }
    }
    free(p);
    return rc;
}

/* ---- texture swizzle baked into the texels (the library has none) --------------------------------------------------- */
static unsigned char *bake_swizzle(const unsigned char *src, unsigned fmt, unsigned w, unsigned h,
                                   unsigned pitch, unsigned sw) {
    unsigned bpp = fmt == 1 || fmt == 10 ? 1 : fmt == 30 ? 2 : (fmt == 70 || fmt == 80) ? 4 : 0;
    if (!bpp) return NULL;
    unsigned char *out = malloc((size_t)w * h * 4);
    if (!out) return NULL;
    for (unsigned y = 0; y < h; y++)
        for (unsigned x = 0; x < w; x++) {
            const unsigned char *p = src + (size_t)y * pitch + (size_t)x * bpp;
            unsigned char c[6] = {0, 255, 0, 0, 0, 255};
            if (fmt == 1)
                c[5] = p[0];
            else if (fmt == 10)
                c[2] = p[0];
            else if (fmt == 30) {
                c[2] = p[0];
                c[3] = p[1];
            } else if (fmt == 70) {
                c[2] = p[0];
                c[3] = p[1];
                c[4] = p[2];
                c[5] = p[3];
            } else {
                c[2] = p[2];
                c[3] = p[1];
                c[4] = p[0];
                c[5] = p[3];
            }
            unsigned char *o = out + ((size_t)y * w + x) * 4;
            for (int k = 0; k < 4; k++) {
                unsigned code = (sw >> (8 * k)) & 0xff;
                o[k] = c[code > 5 ? 2 + k : code];
            }
        }
    return out;
}

/* ---- messages ----------------------------------------------------------------------------------------------------- */
/* macOS draws the screen into two textures in turn, each time only what changed: that is right where both start
 * from what is on the screen, so the one that was not shown last gets the picture of the one that was. */
static uint64_t shown_id;
static uint8_t *fb_map;
static int shown_rows; /* the shared frame holds that picture */
static int copy_texels(struct tex *s, const unsigned so[3], struct tex *d, const unsigned dof[3], const unsigned sz[3],
                       char *why, size_t ws);
extern const uint64_t *v3d_next_cover; /* our Mesa patch: the squares the next draw or copy touches */
/* a whole texture onto another of its size; with sq only those squares have to be copied, the others are the same */
static int copy_squares(struct tex *s, struct tex *d, const uint64_t *sq, char *why, size_t ws) {
    const unsigned o[3] = {0, 0, 0}, sz[3] = {s->w, s->h, 1};
    static int check = -1; /* MALUM_CHECK=1, for replays: reads both back and compares them; 2 leaves out squares, which it must find */
    if (check < 0) check = getenv("MALUM_CHECK") ? atoi(getenv("MALUM_CHECK")) : 0;
    if (getenv("MALUM_NOSQUARES")) sq = NULL;
    uint64_t less[64];
    if (sq && check == 2) {
        memcpy(less, sq, sizeof less);
        for (unsigned y = 0; y < 64; y += 2) less[y] = 0;
        sq = less;
    }
    if (sq) {
        uint64_t in = 0;
        for (unsigned y = 0; y < (s->h + 63) / 64; y++) in |= sq[y] & (s->w >= 4033 ? ~0ull : (1ull << (s->w + 63) / 64) - 1);
        v3d_next_cover = sq;
        const int rc = in ? copy_texels(s, o, d, o, sz, why, ws) : 0;
        v3d_next_cover = NULL;
        if (rc || !check) return rc;
        dirty_since_finish = 1;
        finish();
        const size_t n = (size_t)s->w * s->h * 4;
        uint8_t *a = malloc(n), *b = malloc(n);
        unsigned bad = 0, first = 0;
        if (a && b && !tex_get(s, o, sz, a, s->w * 4, why, ws) && !tex_get(d, o, sz, b, s->w * 4, why, ws))
            for (size_t i = 0; i < n; i += 4)
                if (memcmp(a + i, b + i, 4) && !bad++) first = (unsigned)(i / 4);
        static unsigned nc;
        nc++;
        if (bad) printf("CHECK %s frame %llu: %u pixels are not the same, first at %u,%u\n", d->id == s->id ? "?" : d->shown ? "canvas" : "screen", (unsigned long long)frame_no, bad, first % s->w, first / s->w);
        else if (nc % 50 == 0) printf("CHECK %u copies\n", nc);
        free(a);
        free(b);
        return 0;
    }
    return copy_texels(s, o, d, o, sz, why, ws);
}
static void catch_up(struct tex *e) {
    struct tex *s = tex_find(shown_id);
    if (!s || s == e || !e->shown || e->shown >= s->shown || s->w != e->w || s->h != e->h || s->fmt != e->fmt) return;
    /* The two change memory: e has the picture without a copy, and s, which macOS draws over next time after the
     * same exchange the other way, has the old one. (A screen of 2560 x 1440 took 2.4 ms of the GPU to copy.) */
    if (e->mk && s->mk && s->real == e->real && s->wr == e->wr && !getenv("MALUM_NOSWAP")) {
        struct rwa_texture *t = s->t;
        struct marks *mk = s->mk;
        const uint64_t shown = s->shown;
        s->t = e->t, s->mk = e->mk, s->shown = e->shown, s->stale = 1;
        e->t = t, e->mk = mk, e->shown = shown, e->stale = 0;
        return;
    }
    char why[400] = "";
    uint64_t sq[64];
    if (e->mk) for (unsigned i = 0; i < 64; i++) sq[i] = e->mk->lack[i] | e->mk->drawn[i];
    if (copy_squares(s, e, e->mk ? sq : NULL, why, sizeof why)) {
        note("catch up", why);
        return;
    }
    if (e->mk) memset(e->mk->lack, 0, sizeof e->mk->lack);
    e->shown = s->shown;
    dirty_since_finish = 1;
}

/* a texture about to be read; the last one shown under macOS's number for it is what it should hold */
static struct tex *readable(struct tex *s) {
    struct tex *now = NULL;
    if (!s || !s->stale) return s;
    for (unsigned i = 0; i < ntex; i++)
        if (&texs[i] != s && texs[i].mk && texs[i].w == s->w && texs[i].h == s->h && texs[i].real == s->real && (!now || texs[i].shown > now->shown)) now = &texs[i];
    s->stale = 0;
    char why[400] = "";
    if (now && copy_squares(now, s, NULL, why, sizeof why)) note("read of a stale screen", why);
    static unsigned n;
    if (n++ < 5) printf("macOS reads the screen texture it is not drawing: brought up to date\n");
    dirty_since_finish = 1;
    return s;
}

static int pass_on;
static void pass_add(const struct tex *t, const char *what, unsigned x, unsigned y, unsigned w, unsigned h);
static void on_pass(const struct mg_pass *m, const uint8_t *init) {
    char why[600] = "";
    struct tex *e = tex_find(m->id);
    int fresh = 0;
    if (e && (e->w != m->w || e->h != m->h || e->fmt != m->fmt)) {
        tex_drop(e);
        e = NULL;
    }
    if (!e) {
        e = tex_make(m->id, m->w, m->h, m->fmt, 1, why, sizeof why);
        fresh = 1;
        if (!e) {
            printf("pass target %ux%u fmt %u: %s\n", m->w, m->h, m->fmt, why);
            return;
        }
    }
    e->rt = 1;
    e->last_use = frame_no;
    if (fresh || m->load != 1) dirty_full(e);
    if (pass_on) pass_add(e, m->load == 2 ? "*clear" : m->load ? "*load" : "*dontcare", 0, 0, e->w, e->h);
    if (!fresh && m->load == 1) catch_up(e);
    if (e->stale && m->load == 1) readable(e);
    e->stale = 0;
    struct rwa_texture *const col[1] = {e->t};
    float c4[1][4] = {{m->clear[0], m->clear[1], m->clear[2], m->clear[3]}};
    if (m->load == 2 || (fresh && !(m->load == 1 && m->init_len))) {
        if (m->load != 2) memset(c4, 0, sizeof c4);
        if (e->fmt == 1) c4[0][0] = c4[0][1] = c4[0][2] = 0;
        if (rwa_clear_pass(col, 1, 1, c4, NULL, NULL, NULL, why, sizeof why)) printf("pass clear: %s\n", why);
        dirty_since_finish = 1;
    } else if (init && m->init_len >= (size_t)m->pitch * m->h) {
        unsigned o3[3] = {0, 0, 0}, s3[3] = {m->w, m->h, 1};
        if (tex_put(e, o3, s3, init, m->pitch, why, sizeof why))
            printf("pass init: %s\n", why);
    }
}

static int draws_on;
static void on_tex(const struct mg_tex *m, const uint8_t *bytes) {
    char why[600] = "";
    if (draws_on && m->w >= 300 && m->h >= 300) {
        const uint8_t *a = bytes + (size_t)(m->h / 3) * m->pitch + (size_t)(m->w / 3) * 4, *b = bytes + (size_t)(m->h * 3 / 4) * m->pitch + (size_t)(m->w * 3 / 4) * 4;
        printf("X %.0f %u %ux%u f%u third %02x%02x%02x%02x late %02x%02x%02x%02x\n", now_ms(), (unsigned)m->id, m->w, m->h, m->fmt, a[0], a[1], a[2], a[3], b[0], b[1], b[2], b[3]);
    }
    unsigned fmt = m->fmt, pitch = m->pitch;
    unsigned char *baked = NULL;
    const uint8_t *src = bytes;
    if (m->sw && m->sw != 0x05040302u) {
        baked = bake_swizzle(bytes, m->fmt, m->w, m->h, m->pitch, m->sw);
        if (baked) {
            src = baked;
            fmt = 70;
            pitch = m->w * 4;
        }
    }
    struct tex *e = tex_find(m->id);
    if (e) { /* another texture for the new contents: queued draws keep the old ones, and nobody waits */
        tex_drop(e);
        e = NULL;
    }
    if (!e) {
        evict();
        e = tex_make(m->id, m->w, m->h, fmt, 0, why, sizeof why);
    }
    if (!e) {
        note("texture create", why);
        free(baked);
        return;
    }
    e->last_use = frame_no;
    unsigned o3[3] = {0, 0, 0}, s3[3] = {m->w, m->h, 1};
    if (tex_put(e, o3, s3, src, pitch, why, sizeof why)) note("texture write", why);
    free(baked);
}

static struct rwa_sampler *dflt_sampler(void) {
    static struct rwa_sampler *s;
    if (!s) {
        char why[300] = "";
        struct rwa_sampler_state ss = {.address = {0, 0, 0},
                                       .min_filter = 1,
                                       .mag_filter = 1,
                                       .mip_filter = 0,
                                       .compare_function = 0,
                                       .max_anisotropy = 1,
                                       .normalized_coordinates = 1,
                                       .lod_min = 0,
                                       .lod_max = 1000};
        s = rwa_sampler_create(dev, &ss, why, sizeof why);
    }
    return s;
}

/* the sampler the application bound; 0 is one it did not bind */
static struct rwa_sampler *sampler_for(uint64_t p) {
    static struct { uint64_t p; struct rwa_sampler *s; } cache[64];
    static unsigned n;
    if (!(p & 0xff)) return dflt_sampler();
    for (unsigned i = 0; i < n; i++)
        if (cache[i].p == p) return cache[i].s;
    unsigned b[8];
    for (unsigned i = 0; i < 8; i++) b[i] = (unsigned)(p >> (8 * i)) & 0xff;
    char why[300] = "";
    struct rwa_sampler_state ss = {.address = {b[1], b[2], b[3]}, .min_filter = b[4], .mag_filter = b[5],
                                   .mip_filter = b[6], .max_anisotropy = 1, .normalized_coordinates = b[7],
                                   .lod_min = 0, .lod_max = b[7] ? 1000 : 0};
    struct rwa_sampler *s = rwa_sampler_create(dev, &ss, why, sizeof why);
    if (!s) {
        printf("sampler %016llx: %s\n", (unsigned long long)p, why);
        s = dflt_sampler();
    }
    if (n < 64) cache[n].p = p, cache[n++].s = s;
    return s;
}

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static const struct pipe_ent *find_pipeline(const char *label) {
    for (unsigned i = 0; i < npipes; i++)
        if (!strcmp(pipes[i].label, label)) return &pipes[i];
    return NULL;
}

/* A pipeline the tables lack: CoreAnimation has only just made it, so wait a little for learn.py, once a label. */
static const struct pipe_ent *learn_pipeline(const char *label) {
    static uint64_t asked[4096];
    static unsigned nasked;
    uint64_t h = 1469598103934665603ull;
    for (const char *c = label; *c; c++) h = (h ^ (unsigned char)*c) * 1099511628211ull;
    unsigned seen = 0;
    for (unsigned i = 0; i < nasked && !seen; i++) seen = asked[i] == h;
    if (!seen && nasked < 4096) asked[nasked++] = h;
    double t0 = now_ms();
    for (;;) {
        struct stat st;
        if (!stat(manifest_path, &st) && (st.st_mtim.tv_sec != manifest_time.tv_sec ||
                                          st.st_mtim.tv_nsec != manifest_time.tv_nsec)) {
            pipe_enter();
            read_manifest(manifest_path);
            pipe_leave();
        }
        const struct pipe_ent *pe = find_pipeline(label);
        if (pe || seen || now_ms() - t0 > 2000) {
            if (now_ms() - t0 > 10) printf("waited %.0f ms for %s: %s\n", now_ms() - t0, label, pe ? "learnt" : "still unknown");
            return pe;
        }
        usleep(20000);
    }
}

/* The entries never move, and the worker alone writes build results before publishing PIPE_READY. */
static struct rcache *pipeline_slot(const struct pipe_ent *pipeline, unsigned fmt) {
    for (unsigned i = 0; i < nrcache; i++)
        if (rcaches[i].pipeline == pipeline && rcaches[i].fmt == fmt) return &rcaches[i];
    if (nrcache == sizeof rcaches / sizeof *rcaches) return NULL;
    struct rcache *rc = &rcaches[nrcache++];
    rc->pipeline = pipeline;
    rc->fmt = fmt;
    rc->state = PIPE_QUEUED;
    return rc;
}

static struct rcache *render_for(const struct pipe_ent *pipeline, unsigned fmt, const char **why) {
    pthread_mutex_lock(&pipeline_lock);
    struct rcache *rc = pipeline_slot(pipeline, fmt);
    if (!rc) {
        *why = "pipeline table full";
    } else if (rc->state != PIPE_READY) {
        rc->requested = 1;
        pthread_cond_signal(&pipeline_work);
        /* waited for: a draw left out stays missing on the screen until something else redraws there */
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += 10;
        const double t0 = now_ms();
        while (rc->state != PIPE_READY && !pthread_cond_timedwait(&pipeline_done, &pipeline_lock, &until)) {}
        if (now_ms() - t0 > 50) printf("waited %.0f ms for the build of %s\n", now_ms() - t0, pipeline->label);
    }
    if (!rc) {
    } else if (rc->state != PIPE_READY) {
        *why = "pipeline build pending";
        rc = NULL;
    } else if (!rc->r) {
        *why = rc->why;
        rc = NULL;
    }
    pthread_mutex_unlock(&pipeline_lock);
    return rc;
}

static void build_pipeline(struct rcache *rc) {
    const struct pipe_ent *pe = rc->pipeline;
    const char *label = pe->label;
    struct rwa_render_shape shape = pe->shape;
    shape.color_format[0] = rc->fmt;
    if (rc->fmt == 1) { /* kept as RGBA8 (struct tex): the alpha alone is drawn */
        shape.color_format[0] = 70;
        if (!shape.color_blend_count) shape.color_blend_count = 1;
        shape.color_blend[0].write_mask &= shape.color_blend[0].write_mask ? 1 : 0;
        if (!pe->shape.color_blend_count) shape.color_blend[0].write_mask = 1;
    }
    double t0 = now_ms();
    rc->r = rwa_render_create(dev, pe->v->bc, pe->v->bcsize, pe->v->base, pe->fs->bc, pe->fs->bcsize,
                              pe->fs->base, &shape, &rc->info, rc->why, sizeof rc->why);
    double dt = now_ms() - t0;
    if (dt > 500) printf("pipeline %s fmt %u: %.0f ms\n", label, rc->fmt, dt);
    if (rc->r) {
        char w2[400] = "";
        if (rwa_module_textures(dev, pe->fs->bc, pe->fs->bcsize, pe->fs->base, rc->td, 16, &rc->ntd, w2,
                                sizeof w2)) {
            printf("textures of %s: %s\n", label, w2);
            rc->ntd = 0;
        }
    }
}

static struct rcache *queued_pipeline(void) {
    struct rcache *warm = NULL;
    for (unsigned i = 0; i < nrcache; i++) {
        struct rcache *rc = &rcaches[i];
        if (rc->state != PIPE_QUEUED) continue;
        if (rc->requested) return rc;
        if (!warm) warm = rc;
    }
    return warm;
}

/* This program works in every frame. Swapped out (it was, all but 11 of 210 MB), a frame took 0.5 s instead of 0.03.
 * From here on, every page it touches stays; what only the warm-up needed is given back first. */
static void stay_in_memory(void) {
    malloc_trim(0);
    setenv("V3D_MAX_BO_CACHE_SIZE", "32", 0); /* MB of freed buffers the driver keeps for later; 64 by default */
    if (mlockall(MCL_CURRENT | MCL_FUTURE | MCL_ONFAULT)) printf("staying in memory: %s\n", strerror(errno));
    if (fb_map) munlock(fb_map, MG_FB_FILE);
}

static void *pipeline_worker(void *unused) {
    (void)unused;
    static unsigned warmed, refused;
    static double start;
    pthread_mutex_lock(&pipeline_lock);
    if (!start) start = now_ms();
    for (;;) {
        struct rcache *rc = queued_pipeline();
        if (!rc) {
            pthread_cond_wait(&pipeline_work, &pipeline_lock);
            continue;
        }
        rc->state = PIPE_BUILDING;
        pthread_mutex_unlock(&pipeline_lock);
        build_pipeline(rc);
        pthread_mutex_lock(&pipeline_lock);
        if (rc->warm) {
            if (rc->r)
                warmed++;
            else {
                refused++;
                printf("warm %s fmt %u: %s\n", rc->pipeline->label, rc->fmt, rc->why);
            }
            if (warmed + refused == nwarm)
                stay_in_memory();
            if (warmed + refused == nwarm)
                printf("warmed %u pipelines (%u refused) in %.1f s\n", warmed, refused,
                       (now_ms() - start) / 1e3);
        }
        rc->state = PIPE_READY;
        pthread_cond_broadcast(&pipeline_done);
    }
    return NULL;
}

static int start_pipeline_worker(void) {
    for (unsigned i = 0; i < npipes; i++) {
        const struct pipe_ent *pe = find_pipeline(pipes[i].label);
        unsigned fmt = pipes[i].shape.color_format[0] ? pipes[i].shape.color_format[0] : 80;
        pipeline_slot(pe, fmt)->warm = 1; /* at most npipes entries, fewer than the cache capacity */
    }
    nwarm = nrcache;
    pthread_t worker;
    int error = 0;
    for (int i = 0; i < 3 && !error; i++) error = pthread_create(&worker, NULL, pipeline_worker, NULL);
    if (error) {
        fprintf(stderr, "pipeline worker: %s\n", strerror(error));
        return -1;
    }
    return 0;
}

/* What a declared slot gets when CoreAnimation bound nothing the daemon has, or bound a 2D texture where the shader wants
 * another kind (the plug-in only sends 2D ones): a transparent 1x1 for 2D, and for 3D a 2x2x2 cube whose corners are
 * their own coordinates -- with linear filtering that is the identity, so a colour LUT the daemon lacks changes nothing. */
static struct rwa_texture *dummy_tex(unsigned type, unsigned element) {
    static struct rwa_texture *cache[2][3];
    unsigned ti = type == 7 ? 1 : 0, ei = element == RWA_ELEMENT_INT    ? 1
                                          : element == RWA_ELEMENT_UINT ? 2
                                                                        : 0;
    if (type != 2 && type != 7) return NULL;
    if (cache[ti][ei]) return cache[ti][ei];
    char why[400] = "";
    unsigned fmt = ei == 1 ? 74 : ei == 2 ? 73 : 70; /* RGBA8Sint, RGBA8Uint, RGBA8Unorm */
    unsigned n = ti ? 2 : 1;
    struct rwa_texture_shape sh = {.pixel_format = fmt,
                                   .type = type,
                                   .width = n,
                                   .height = n,
                                   .depth = ti ? 2 : 1,
                                   .array_length = 1,
                                   .mip_levels = 1,
                                   .sample_count = 1,
                                   .usage = 1};
    struct rwa_texture *t = rwa_texture_create(dev, &sh, why, sizeof why);
    if (!t) {
        printf("dummy texture type %u: %s\n", type, why);
        return NULL;
    }
    uint8_t px[2 * 2 * 2 * 4];
    memset(px, 0, sizeof px);
    if (ti)
        for (unsigned z = 0; z < 2; z++)
            for (unsigned y = 0; y < 2; y++)
                for (unsigned x = 0; x < 2; x++) {
                    uint8_t *q = px + ((z * 2 + y) * 2 + x) * 4;
                    q[0] = x ? 255 : 0;
                    q[1] = y ? 255 : 0;
                    q[2] = z ? 255 : 0;
                    q[3] = 255;
                }
    unsigned o3[3] = {0, 0, 0}, s3[3] = {n, n, ti ? 2 : 1};
    if (rwa_texture_write(t, 0, 0, o3, s3, px, n * 4, why, sizeof why))
        printf("dummy texture write: %s\n", why);
    return cache[ti][ei] = t;
}

/* Where a draw can land, worked out before the GPU sees it. The GPU of the Pi 5 draws in tiles, and a
 * target it goes back to is read from memory and written again tile by tile. CoreAnimation gives no scissor,
 * so each return to the screen moved all 920 tiles of it, up to 50 times a frame while a window with glass
 * controls is dragged; 23% of them were drawn on. With this box as the scissor only those are moved.
 *
 * QuartzCore's vertex functions named here all place a vertex at matrix (buffer 2) * position (buffer 1,
 * first of the vertex); others give no answer. Returns 0 when the box is not known, else 1 with the box,
 * a pixel wider on each side, in out as x, y, w, h; w = 0 is a draw which touches no pixel.
 *
 * *cover_on: cover[] also has the squares of 64 pixels that its triangles touch, a bit each. A window's shadow
 * is a ring of 56 triangles: its box is the whole window, its squares are only the ring. */
static uint64_t cover[64];
static void cover_box(float x0, float y0, float x1, float y1, const long l[4]) {
    long a[4] = {(long)floorf(x0) - 1, (long)floorf(y0) - 1, (long)ceilf(x1) + 1, (long)ceilf(y1) + 1};
    for (unsigned k = 0; k < 2; k++) {
        if (a[k] < l[k]) a[k] = l[k];
        if (a[k + 2] > l[k + 2]) a[k + 2] = l[k + 2];
    }
    if (a[2] <= a[0] || a[3] <= a[1]) return;
    const unsigned c0 = a[0] / 64, n = (a[2] - 1) / 64 - c0 + 1;
    const uint64_t bits = (n == 64 ? ~0ull : (1ull << n) - 1) << c0;
    for (long y = a[1] / 64; y <= (a[3] - 1) / 64; y++) cover[y] |= bits;
}

static int draw_box(const struct mg_draw *m, const uint8_t *data, const struct tex *rt, const struct pipe_ent *pe, unsigned out[4], int *cover_on) {
    *cover_on = 0;
    static const char *const known[] = {"fixed_vert_lph_spc", "variable_blur_vert_lph", "downsample_blur_vert_lph", "sdf_filter_vert_lph", "std_vert1_lph"};
    static int off = -1;
    if (off < 0) off = getenv("MALUM_NOBOX") != NULL;
    const struct rwa_vertex_attribute *at = &pe->shape.vertex_attribute[0];
    const unsigned stride = pe->shape.vertex_layout[1].stride;
    unsigned k = 0;
    if (off || !pe->v || at->format != 31 || at->offset || at->buffer_index != 1 || stride < 16 || pe->shape.vertex_layout[1].step_function != 1) return 0;
    while (k < sizeof known / sizeof known[0] && strcmp(pe->v->base[0] ? pe->v->base : pe->v->name, known[k])) k++;
    if (k == sizeof known / sizeof known[0] || m->vb_len[2] < 64 || m->vb_len[1] < stride) return 0;
    static float at_x[1024], at_y[1024];
    const unsigned nv = m->vb_len[1] / stride;
    float M[16], x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    memcpy(M, data + m->vb_len[0] + m->vb_len[1], sizeof M);
    const float vx = m->has_vp ? m->vp[0] : 0, vy = m->has_vp ? m->vp[1] : 0;
    const float vw = m->has_vp ? m->vp[2] : rt->w, vh = m->has_vp ? m->vp[3] : rt->h;
    for (unsigned i = 0; i < nv; i++) {
        float v[4];
        memcpy(v, data + m->vb_len[0] + (size_t)i * stride, sizeof v);
        const float cx = M[0] * v[0] + M[4] * v[1] + M[8] * v[2] + M[12] * v[3];
        const float cy = M[1] * v[0] + M[5] * v[1] + M[9] * v[2] + M[13] * v[3];
        const float cw = M[3] * v[0] + M[7] * v[1] + M[11] * v[2] + M[15] * v[3];
        if (!(cw > 1e-6f)) return 0; /* behind the eye, or not a number */
        const float x = vx + vw * (0.5f + 0.5f * cx / cw), y = vy + vh * (0.5f - 0.5f * cy / cw);
        if (!(fabsf(x) < 1e6f && fabsf(y) < 1e6f)) return 0;
        if (i < 1024) at_x[i] = x, at_y[i] = y;
        x0 = fminf(x0, x), x1 = fmaxf(x1, x), y0 = fminf(y0, y), y1 = fmaxf(y1, y);
    }
    long a[4] = {(long)floorf(x0) - 1, (long)floorf(y0) - 1, (long)ceilf(x1) + 1, (long)ceilf(y1) + 1};
    long l[4] = {0, 0, rt->w, rt->h};
    if (m->has_sc) l[0] = m->sc[0], l[1] = m->sc[1], l[2] = (long)m->sc[0] + m->sc[2], l[3] = (long)m->sc[1] + m->sc[3];
    for (k = 0; k < 2; k++) {
        if (l[k + 2] > (k ? (long)rt->h : (long)rt->w)) l[k + 2] = k ? rt->h : rt->w;
        if (a[k] < l[k]) a[k] = l[k];
        if (a[k + 2] > l[k + 2]) a[k + 2] = l[k + 2];
    }
    memset(out, 0, 4 * sizeof *out);
    if (a[2] <= a[0] || a[3] <= a[1]) return 1;
    out[0] = a[0], out[1] = a[1], out[2] = a[2] - a[0], out[3] = a[3] - a[1];

    /* triangles (3) and triangle strips (4), from the vertices as they come or through the index buffer */
    const unsigned step = m->prim == 3 ? 3 : 1;
    if (nv > 1024 || m->count > 4096 || (m->prim != 3 && m->prim != 4) || rt->w > 4096 || rt->h > 4096) return 1;
    const uint8_t *ix = data;
    for (k = 0; k < 16; k++) ix += (size_t)m->vb_len[k] + m->fb_len[k];
    if (m->indexed && m->ib_len < (size_t)m->count * (m->itype ? 4 : 2)) return 1;
    memset(cover, 0, sizeof cover);
    for (unsigned i = 0; i + 2 < m->count; i += step) {
        long v[3];
        for (k = 0; k < 3; k++) {
            uint16_t s16;
            uint32_t s32;
            if (!m->indexed) v[k] = (long)m->start + i + k;
            else if (m->itype) memcpy(&s32, ix + 4 * (size_t)(i + k), 4), v[k] = (long)s32 + m->base_vertex;
            else memcpy(&s16, ix + 2 * (size_t)(i + k), 2), v[k] = (long)s16 + m->base_vertex;
            if (v[k] < 0 || v[k] >= (long)nv) return 1;
        }
        cover_box(fminf(at_x[v[0]], fminf(at_x[v[1]], at_x[v[2]])), fminf(at_y[v[0]], fminf(at_y[v[1]], at_y[v[2]])),
                  fmaxf(at_x[v[0]], fmaxf(at_x[v[1]], at_x[v[2]])), fmaxf(at_y[v[0]], fmaxf(at_y[v[1]], at_y[v[2]])), l);
    }
    uint64_t some = 0;
    for (k = 0; k < 64; k++) some |= cover[k];
    if (some) *cover_on = 1;
    else out[2] = 0; /* all of it is outside the scissor */
    return 1;
}

static int watch_x = -1, watch_y; /* with the file /tmp/malum-pixel ("X Y"): the draws that change that pixel */

static void draw_ready(const struct mg_draw *m, const uint8_t *data, struct tex *rt, struct rcache *rc) {
    char why[1024] = "";
    const struct pipe_ent *pe = rc->pipeline;
    unsigned box[4];
    int covered;
    const int boxed = draw_box(m, data, rt, pe, box, &covered);
    if (boxed && !box[2]) {
        n_ok++;
        return;
    }

    int is_stream[16] = {0};
    unsigned nstreams = 0;
    for (unsigned k = 0; k < RWA_MAX_VERTEX_ATTRIBUTES; k++)
        if (pe->shape.vertex_attribute[k].format && pe->shape.vertex_attribute[k].buffer_index < 16) {
            unsigned bi = pe->shape.vertex_attribute[k].buffer_index;
            is_stream[bi] = 1;
            if (bi + 1 > nstreams) nstreams = bi + 1;
        }
    struct rwa_buffer *vbufs[16] = {0}, *fbufs[16] = {0};
    struct rwa_buffer_bind vtab[16], ftab[16];
    struct rwa_vertex_stream streams[16];
    memset(vtab, 0, sizeof vtab);
    memset(ftab, 0, sizeof ftab);
    memset(streams, 0, sizeof streams);
    unsigned nvb = 0, nfb = 0;
    const uint8_t *p = data;
    static int cut = -1; /* MALUM_CUT=1, for replays: spoils what the shaders are said not to read (MG_NEEDS) */
    if (cut < 0) cut = getenv("MALUM_CUT") ? atoi(getenv("MALUM_CUT")) : 0;
    if (cut) {
        uint8_t *q = (uint8_t *)data;
        for (unsigned i = 0; i < 32; i++) {
            const unsigned n = i < 16 ? m->vb_len[i] : m->fb_len[i - 16], r = i < 16 ? rc->info.vertex_reads[i] : rc->info.fragment_reads[i - 16];
            unsigned c = 0;
            if (r) for (c = 1; c < 15 && r > 8u << c; c++) {}
            unsigned keep = !c ? 0 : c > 9 ? 4096 : 8u << c;
            if (cut == 2) keep /= 4; /* must show: proves that the test can fail */
            if (!(i < 16 && is_stream[i]) && keep < n) memset(q + keep, 0xff, n - keep);
            q += n;
            static unsigned long long was, now_, dr;
            was += n, now_ += !(i < 16 && is_stream[i]) && keep < n ? keep : n;
            if (i == 31 && ++dr % 2000 == 0) printf("bytes a draw: %llu, needed %llu\n", was / dr, now_ / dr);
        }
    }
    const void *fdata[16] = {0};
    for (unsigned i = 0; i < 16; i++) {
        if (m->vb_len[i]) {
            struct rwa_buffer *b;
            size_t off;
            if (pool_alloc(p, m->vb_len[i], &b, &off)) {
                n_refused++;
                note(m->label, "upload pool exhausted");
                return;
            }
            if (is_stream[i]) {
                streams[i].buffer = b;
                streams[i].offset = off;
            } else {
                vbufs[i] = b;
                vtab[i].buffer = b;
                vtab[i].offset = off;
                nvb = i + 1;
            }
            p += m->vb_len[i];
        }
    }
    for (unsigned i = 0; i < 16; i++) {
        if (m->fb_len[i]) {
            struct rwa_buffer *b;
            size_t off;
            if (pool_alloc(p, m->fb_len[i], &b, &off)) {
                n_refused++;
                note(m->label, "upload pool exhausted");
                return;
            }
            fdata[i] = p;
            fbufs[i] = b;
            ftab[i].buffer = b;
            ftab[i].offset = off;
            nfb = i + 1;
            p += m->fb_len[i];
        }
    }
    /* a buffer the shader declares and the application left unbound: Metal draws all the same, so it reads zeros */
    static struct rwa_buffer *b;
    if (!b && (b = rwa_buffer_create(dev, POOL_TAIL, why, sizeof why))) memset(rwa_buffer_map(b), 0, POOL_TAIL);
    for (unsigned i = 0; b && i < 16; i++) {
        if (i < rc->info.vertex_buffers && !vbufs[i] && !is_stream[i]) {
            vbufs[i] = vtab[i].buffer = b;
            vtab[i].offset = 0;
            if (i + 1 > nvb) nvb = i + 1;
        }
        if (i < rc->info.fragment_buffers && !fbufs[i]) {
            fbufs[i] = ftab[i].buffer = b;
            ftab[i].offset = 0;
            if (i + 1 > nfb) nfb = i + 1;
        }
    }
    struct rwa_buffer *ib = NULL;
    size_t ibo = 0;
    if (m->indexed) {
        if (!m->ib_len || pool_alloc(p, m->ib_len, &ib, &ibo)) {
            n_refused++;
            note(m->label, "index data missing");
            return;
        }
        p += m->ib_len;
    }
    struct rwa_texture *ftex[32] = {0};
    unsigned nft = 0;
    for (unsigned i = 0; i < 32; i++) {
        if (!m->ft_kind[i]) continue;
        struct tex *t = readable(tex_find(m->ft_id[i]));
        if (t) {
            ftex[i] = t->t;
            nft = i + 1;
            t->last_use = frame_no;
        }
    }
    for (unsigned k = 0; k < rc->ntd; k++) {
        unsigned ix = rc->td[k].index;
        if (ix >= 32) continue;
        unsigned ty = rc->td[k].type_known ? rc->td[k].type : 2;
        if (ftex[ix] && ty == 2) continue;
        struct rwa_texture *dt = dummy_tex(ty, rc->td[k].element);
        if (!dt) {
            n_refused++;
            note(m->label, "a texture slot of a kind the daemon cannot stand in for");
            return;
        }
        ftex[ix] = dt;
        if (ix + 1 > nft) nft = ix + 1;
    }
    struct rwa_sampler *fsmp[16] = {0};
    unsigned ns = rc->info.fragment_samplers > 16 ? 16 : rc->info.fragment_samplers;
    for (unsigned i = 0; i < ns; i++)
        fsmp[i] = sampler_for(m->fs_samp[i]);

    struct rwa_texture *const col[1] = {rt->t};
    struct rwa_draw d;
    memset(&d, 0, sizeof d);
    d.color = col;
    d.color_count = 1;
    d.primitive = m->prim;
    d.vertex_start = m->indexed ? 0 : m->start;
    d.vertex_count = m->count;
    d.instance_count = m->inst ? m->inst : 1;
    d.vertex.buffers = vbufs;
    d.vertex.buffer_count = nvb;
    d.fragment.buffers = fbufs;
    d.fragment.buffer_count = nfb;
    d.fragment.textures = ftex;
    d.fragment.texture_count = nft;
    d.fragment.samplers = fsmp;
    d.fragment.sampler_count = ns;
    d.vertex_streams = streams;
    d.vertex_stream_count = nstreams;
    d.vertex_buffer_table = vtab;
    d.vertex_buffer_table_count = nvb;
    d.fragment_buffer_table = ftab;
    d.fragment_buffer_table_count = nfb;
    if (m->indexed) {
        d.index_buffer = ib;
        d.index_type = m->itype;
        d.index_buffer_offset = ibo;
        d.base_vertex = m->base_vertex;
    }
    if (m->has_vp) d.viewport = m->vp;
    const unsigned whole[4] = {0, 0, rt->w, rt->h}; /* one draw without a scissor and the driver moves every tile */
    d.scissor = boxed ? box : m->has_sc ? m->sc : whole;
    if (rt->w == 1280 && rt->h == 800 && frame_no >= 118 && frame_no <= 160) {
        printf("DRAW f=%llu lab=%s cnt=%u sc=%u(%u,%u,%u,%u) vp=%u(%.0f,%.0f,%.0f,%.0f) nft=%u\n",
               (unsigned long long)frame_no, m->label, m->count,
               m->has_sc, m->sc[0], m->sc[1], m->sc[2], m->sc[3],
               m->has_vp, m->vp[0], m->vp[1], m->vp[2], m->vp[3], nft);
    }
    double td = now_ms();
    rwa_render_inline(rc->r, fdata, m->fb_len);
    v3d_next_cover = covered ? cover : NULL;
    const int bad = rwa_render_draw(rc->r, &d, why, sizeof why);
    v3d_next_cover = NULL;
    if (bad) {
        n_refused++;
        note(m->label, why);
        return;
    }
    if (watch_x >= 0 && rt->w > watch_x && rt->h > watch_y && rt->w >= 1920) { /* which draw changes one pixel; slow, for looking only */
        static uint8_t was[4];
        uint8_t px[4] = {0};
        const unsigned o3[3] = {(unsigned)watch_x, (unsigned)watch_y, 0}, s3[3] = {1, 1, 1};
        if (!rwa_texture_read(rt->t, 0, 0, o3, s3, px, 4, why, sizeof why) && memcmp(px, was, 4)) {
            printf("P %s -> %u: %02x%02x%02x%02x, box %d %u,%u %ux%u\n", strrchr(m->label, '.') ? strrchr(m->label, '.') + 1 : m->label, (unsigned)rt->id, px[0], px[1], px[2],
                   px[3], boxed, boxed ? box[0] : m->sc[0], boxed ? box[1] : m->sc[1], boxed ? box[2] : m->sc[2], boxed ? box[3] : m->sc[3]);
            memcpy(was, px, 4);
        }
    }
    td = now_ms() - td;
    if (td > 200) printf("slow draw %s fmt %u: %.0f ms\n", m->label, rt->fmt, td);
    dirty_since_finish = 1;
    n_ok++;
    if (boxed)
        dirty_box(rt, box[0], box[1], box[2], box[3], covered ? cover : NULL);
    else if (m->has_sc)
        dirty_add(rt, m->sc[0], m->sc[1], m->sc[2], m->sc[3]);
    else if (m->has_vp)
        dirty_add(rt, (long)m->vp[0], (long)m->vp[1], (long)m->vp[2], (long)m->vp[3]);
    else
        dirty_full(rt);
}

/* With the file /tmp/malum-prof: where the drawing thread is, asked at each tick of its processor time (the kernel's tick,
 * 4 ms with HZ=250, not the millisecond asked for). The file /tmp/malum-prof.bin gets the code's place in memory, then for
 * each sample the address, its caller, and the nearest caller in this program; malum-prof.maps gets the libraries' places.
 * tools/pi/prof.py counts them by function. */
static struct { uint64_t pc, lr, own; } *prof_at;
static uint64_t prof_stack[2];
extern char __executable_start, etext;
static volatile unsigned prof_n;
#define PROF_MAX 60000
/* follows the frames of the stack, never outside it, to the first address in this program */
static uint64_t prof_own(const mcontext_t *m) {
    const uint64_t lo = (uint64_t)(uintptr_t)&__executable_start, hi = (uint64_t)(uintptr_t)&etext;
    if (m->pc >= lo && m->pc < hi) return m->pc;
    if (m->regs[30] >= lo && m->regs[30] < hi) return m->regs[30];
    uint64_t fp = m->regs[29];
    for (int i = 0; i < 32 && fp >= m->sp && fp >= prof_stack[0] && fp + 16 <= prof_stack[1] && !(fp & 7); i++) {
        const uint64_t *f = (const uint64_t *)(uintptr_t)fp;
        if (f[1] >= lo && f[1] < hi) return f[1];
        if (f[0] <= fp) break;
        fp = f[0];
    }
    return 0;
}
static void prof_tick(int sig, siginfo_t *si, void *uc) {
    (void)sig, (void)si;
    const mcontext_t *m = &((ucontext_t *)uc)->uc_mcontext;
    if (prof_n < PROF_MAX) prof_at[prof_n].pc = m->pc, prof_at[prof_n].lr = m->regs[30], prof_at[prof_n].own = prof_own(m), prof_n++;
}
static void prof_poll(void) {
    static timer_t timer;
    static int on;
    const int want = access("/tmp/malum-prof", F_OK) == 0;
    if (want == on) return;
    struct itimerspec every = {{0, want ? 1000000 : 0}, {0, want ? 1000000 : 0}};
    if (want) {
        if (!prof_at && !(prof_at = malloc(PROF_MAX * sizeof *prof_at))) return;
        pthread_attr_t at;
        void *low = NULL;
        size_t len = 0;
        if (!pthread_getattr_np(pthread_self(), &at)) pthread_attr_getstack(&at, &low, &len), pthread_attr_destroy(&at);
        prof_stack[0] = (uint64_t)(uintptr_t)low, prof_stack[1] = prof_stack[0] + len;
        struct sigaction sa = {.sa_sigaction = prof_tick, .sa_flags = SA_SIGINFO | SA_RESTART};
        sigaction(SIGRTMIN + 3, &sa, NULL);
        struct sigevent ev = {.sigev_notify = SIGEV_THREAD_ID, .sigev_signo = SIGRTMIN + 3};
        ev._sigev_un._tid = (int)syscall(SYS_gettid);
        prof_n = 0;
        if (timer_create(CLOCK_THREAD_CPUTIME_ID, &ev, &timer)) return;
        timer_settime(timer, 0, &every, NULL);
    } else {
        timer_delete(timer);
        FILE *f = fopen("/tmp/malum-prof.bin", "wb");
        const uint64_t base = (uint64_t)(uintptr_t)&__executable_start;
        if (f) {
            fwrite(&base, sizeof base, 1, f);
            FILE *in = fopen("/proc/self/maps", "r"), *out = fopen("/tmp/malum-prof.maps", "w");
            char line[512];
            while (in && out && fgets(line, sizeof line, in)) if (strstr(line, "r-xp")) fputs(line, out);
            if (in) fclose(in);
            if (out) fclose(out);
            fwrite(prof_at, sizeof *prof_at, prof_n, f);
            fclose(f);
        }
        printf("prof: %u samples\n", prof_n);
    }
    on = want;
}

/* With the file /tmp/malum-passes: which targets a frame goes through, one after the other, printed for frames of 20 and more */
static struct pass_note { unsigned id, w, h, fmt, n, x0, y0, x1, y1; char what[44]; } pass_log[400];
static unsigned npass_log;
static int pass_on;
static void pass_add(const struct tex *t, const char *what, unsigned x, unsigned y, unsigned w, unsigned h) {
    if (!pass_on || npass_log == 400) return;
    struct pass_note *l = npass_log ? &pass_log[npass_log - 1] : NULL;
    if (!l || l->id != (unsigned)t->id || (what[0] == '*') != (l->what[0] == '*')) {
        l = &pass_log[npass_log++];
        *l = (struct pass_note){(unsigned)t->id, t->w, t->h, t->fmt, 0, ~0u, ~0u, 0, 0, ""};
        snprintf(l->what, sizeof l->what, "%s", strrchr(what, '.') ? strrchr(what, '.') + 1 : what);
    }
    l->n++;
    if (x < l->x0) l->x0 = x;
    if (y < l->y0) l->y0 = y;
    if (x + w > l->x1) l->x1 = x + w;
    if (y + h > l->y1) l->y1 = y + h;
}
static void pass_print(void) {
    if (npass_log >= 20) {
        printf("PASSES %u\n", npass_log);
        for (unsigned i = 0; i < npass_log; i++) {
            const struct pass_note *l = &pass_log[i];
            printf(" p %u %ux%u f%u n%u box %u,%u %dx%d %s\n", l->id, l->w, l->h, l->fmt, l->n, l->x0, l->y0, (int)(l->x1 - l->x0), (int)(l->y1 - l->y0), l->what);
        }
    }
    npass_log = 0;
    pass_on = access("/tmp/malum-passes", F_OK) == 0;
    prof_poll();
    if (draws_on) printf("D ---- %llu\n", (unsigned long long)frame_no);
    draws_on = access("/tmp/malum-draws", F_OK) == 0;
    FILE *pw = fopen("/tmp/malum-pixel", "r");
    if (!pw || fscanf(pw, "%d %d", &watch_x, &watch_y) != 2) watch_x = -1;
    if (pw) fclose(pw);
}

/* With the file /tmp/malum-draws: every draw, its target and the textures it reads */
static void draw_print(const struct mg_draw *m, const struct tex *rt) {
    printf("D %s -> %u %ux%u f%u box %u,%u %ux%u;", strrchr(m->label, '.') ? strrchr(m->label, '.') + 1 : m->label, (unsigned)m->rt_id, rt->w,
           rt->h, rt->fmt, m->sc[0], m->sc[1], m->sc[2], m->sc[3]);
    for (unsigned i = 0; i < 32; i++) {
        if (!m->ft_kind[i]) continue;
        const struct tex *t = tex_find(m->ft_id[i]);
        if (t) printf(" t%u=%u(%ux%u f%u)", i, (unsigned)t->id, t->w, t->h, t->fmt);
        else printf(" t%u=%u(missing)", i, (unsigned)m->ft_id[i]);
    }
    printf("\n");
}

static void on_draw(const struct mg_draw *m, const uint8_t *data) {
    n_draws++;
    struct tex *rt = tex_find(m->rt_id);
    if (!rt) {
        n_refused++;
        note(m->label, "no render target");
        return;
    }
    const struct pipe_ent *pe = find_pipeline(m->label);
    if (!pe) pe = learn_pipeline(m->label);
    if (!pe) {
        n_refused++;
        note(m->label, "no pipeline in the manifest");
        return;
    }
    const char *why;
    struct rcache *rc = render_for(pe, rt->fmt == 1 ? 1 : rt->real, &why);
    if (!rc) {
        n_refused++;
        note(m->label, why);
        return;
    }
    if (draws_on) draw_print(m, rt);
    if (pass_on) pass_add(rt, m->label, m->has_sc ? m->sc[0] : 0, m->has_sc ? m->sc[1] : 0, m->has_sc ? m->sc[2] : rt->w, m->has_sc ? m->sc[3] : rt->h);
    pipe_enter();
    draw_ready(m, data, rt, rc);
    pipe_leave();
}

/* a copy between two of the table's textures, which may keep the same pixels in a different order */
static int copy_texels(struct tex *s, const unsigned so[3], struct tex *d, const unsigned dof[3], const unsigned sz[3],
                       char *why, size_t ws) {
    if (s->real == d->real && (s->fmt == 1) == (d->fmt == 1)) return rwa_texture_copy(s->t, 0, 0, so, sz, d->t, 0, 0, dof, why, ws);
    if (s->fmt != d->fmt) {
        snprintf(why, ws, "copy from format %u to %u", s->fmt, d->fmt);
        return -1;
    }
    finish();
    uint8_t *p = malloc((size_t)sz[0] * sz[1] * 4);
    int rc = !p || tex_get(s, so, sz, p, sz[0] * 4, why, ws) || tex_put(d, dof, sz, p, sz[0] * 4, why, ws);
    free(p);
    return rc;
}

/* ---- compute kernels --------------------------------------------------------------------------------------------- */
static struct air_metallib qc_lib;
struct kern {
    char name[96];
    struct rwa_compute *c;
    struct rwa_compute_info info;
    struct rwa_texture_decl td[16];
    unsigned ntd, writes;
    uint64_t runs, key; /* key: group size and written formats it is compiled for, 0 before its first run */
};
static struct kern kerns[256];
static unsigned nkern;

/* one a (name, key): V3D compiles the group size and the written formats in, and a kernel used with two of
 * either in a frame would be compiled again at every dispatch */
static struct kern *kernel_for(const char *name, uint64_t key) {
    for (unsigned i = 0; i < nkern; i++)
        if (!strcmp(kerns[i].name, name) && (!key || !kerns[i].key || kerns[i].key == key)) {
            if (key) kerns[i].key = key;
            return &kerns[i];
        }
    if (nkern == 256) return NULL;
    struct kern *k = &kerns[nkern++];
    memset(k, 0, sizeof *k);
    k->key = key;
    snprintf(k->name, sizeof k->name, "%s", name);
    const void *bc = NULL;
    size_t size = 0;
    const char *entry = name;
    struct spec *s = find_spec(name);
    if (s) {
        bc = s->bc;
        size = s->bcsize;
        entry = s->base;
    }
    for (unsigned i = 0; !bc && i < qc_lib.num_functions; i++)
        if (qc_lib.functions[i].name && !strcmp(qc_lib.functions[i].name, name)) {
            bc = qc_lib.functions[i].bitcode;
            size = qc_lib.functions[i].bitcode_size;
        }
    char why[600] = "not in QuartzCore's library";
    double t0 = now_ms();
    if (bc && !rwa_module_textures(dev, bc, size, entry, k->td, 16, &k->ntd, why, sizeof why))
        k->c = rwa_compute_create(dev, bc, size, entry, &k->info, why, sizeof why);
    for (unsigned i = 0; i < k->ntd; i++)
        if (k->td[i].index < 16 && (k->td[i].usage & 2)) k->writes |= 1u << k->td[i].index;
    printf("kernel %s: %s, writes %#x, %.0f ms\n", name, k->c ? "ready" : why, k->writes, now_ms() - t0);
    return k;
}

static void on_compute(const struct mg_compute *m, const uint8_t *data) {
    char why[600] = "";
    struct kern *k = kernel_for(m->name, 0);
    if (!k || !k->c) return;
    uint64_t key = 1469598103934665603ull;
    for (unsigned i = 0; i < 3; i++) key = (key ^ m->tg[i]) * 1099511628211ull;
    for (unsigned i = 0; i < 16; i++)
        if (m->tex_w[i] && (k->writes >> i & 1)) key = (key ^ (m->tex_fmt[i] << 5 | i)) * 1099511628211ull;
    k = kernel_for(m->name, key | 1);
    if (!k || !k->c) return;
    struct rwa_buffer *buf[16] = {0};
    struct rwa_buffer_bind tab[16];
    memset(tab, 0, sizeof tab);
    unsigned nb = 0, nt = 0;
    for (unsigned i = 0; i < 16; i++) {
        if (!m->buf_len[i]) continue;
        size_t off;
        if (pool_alloc(data, m->buf_len[i], &buf[i], &off)) {
            note(m->name, "upload pool exhausted");
            return;
        }
        tab[i].buffer = buf[i];
        tab[i].offset = off;
        nb = i + 1;
        data += m->buf_len[i];
    }
    /* textures are made first: the table moves when one is dropped */
    for (unsigned i = 0; i < 16; i++) {
        if (!m->tex_w[i] || !(k->writes >> i & 1)) continue;
        struct tex *e = tex_find(m->tex_id[i]);
        if (e && e->wr && e->w == m->tex_w[i] && e->h == m->tex_h[i] && e->fmt == m->tex_fmt[i]) continue;
        struct tex *n = tex_make_usage(~m->tex_id[i], m->tex_w[i], m->tex_h[i], m->tex_fmt[i], 1, 1, why, sizeof why);
        if (!n) {
            note(m->name, why);
            return;
        }
        e = tex_find(m->tex_id[i]);
        if (e) {
            const unsigned o[3] = {0, 0, 0}, s[3] = {e->w, e->h, 1};
            if (e->w == n->w && e->h == n->h && e->fmt == n->fmt)
                copy_texels(e, o, n, o, s, why, sizeof why);
            dirty_since_finish = 1;
            tex_drop(e);
            n = tex_find(~m->tex_id[i]);
        }
        n->id = m->tex_id[i];
    }
    struct rwa_texture *tx[16] = {0};
    for (unsigned i = 0; i < 16; i++) {
        struct tex *e = m->tex_w[i] ? readable(tex_find(m->tex_id[i])) : NULL;
        if (!e) continue;
        tx[i] = e->t;
        e->last_use = frame_no;
        nt = i + 1;
        if (k->writes >> i & 1) {
            e->rt = 1;
            dirty_full(e);
        }
    }
    for (unsigned j = 0; j < k->ntd; j++) {
        unsigned ix = k->td[j].index;
        if (ix < 16 && !tx[ix] && !(k->writes >> ix & 1)) {
            tx[ix] = dummy_tex(k->td[j].type_known ? k->td[j].type : 2, k->td[j].element);
            if (ix + 1 > nt) nt = ix + 1;
        }
    }
    struct rwa_sampler *sm[16];
    unsigned ns = k->info.samplers > 16 ? 16 : k->info.samplers;
    for (unsigned i = 0; i < ns; i++) sm[i] = sampler_for(m->samp[i]);
    struct rwa_bindings b = {.buffers = buf, .buffer_count = nb, .textures = tx, .texture_count = nt,
                             .samplers = sm, .sampler_count = ns};
    if (m->tgmem) rwa_threadgroup_memory(k->c, m->tgmem);
    rwa_grid_threads(k->c, m->threads[0] ? m->threads : NULL);
    if (rwa_dispatch_buffers(k->c, &b, tab, nb, m->grid, m->tg, why, sizeof why)) {
        note(m->name, why);
        return;
    }
    k->runs++;
    dirty_since_finish = 1;
}

static void on_copy(const struct mg_copy *m) {
    char why[400] = "";
    struct tex *s = readable(tex_find(m->src)), *d = readable(tex_find(m->dst));
    if (!s || !d) return;
    s->last_use = d->last_use = frame_no;
    const unsigned so[3] = {m->sx, m->sy, 0}, dof[3] = {m->dx, m->dy, 0}, sz[3] = {m->w, m->h, 1};
    if (copy_texels(s, so, d, dof, sz, why, sizeof why))
        note("copy", why);
    d->rt = 1;
    dirty_add(d, m->dx, m->dy, m->w, m->h);
    dirty_since_finish = 1;
}


static unsigned char *rb_buf;
static size_t rb_cap;

static float half_to_f(uint16_t h) {
    unsigned e = (h >> 10) & 31, mnt = h & 1023;
    if (h & 0x8000) return 0.0f;
    if (e == 0) return mnt * (1.0f / 16777216.0f);
    if (e == 31) return 1.0f;
    union {
        uint32_t u;
        float f;
    } u = {.u = ((e + 112u) << 23) | (mnt << 13)};
    return u.f;
}

static void box_add(unsigned *x0, unsigned *y0, unsigned *x1, unsigned *y1, unsigned a, unsigned b, unsigned c, unsigned d) {
    if (*x1 <= *x0) {
        *x0 = a, *y0 = b, *x1 = c, *y1 = d;
        return;
    }
    if (a < *x0) *x0 = a;
    if (b < *y0) *y0 = b;
    if (c > *x1) *x1 = c;
    if (d > *y1) *y1 = d;
}

/* tells the HDMI program what of the shared frame is new */
static void show(const struct tex *e, unsigned x, unsigned y, unsigned w, unsigned h) {
    struct mg_shown *s = (struct mg_shown *)(fb_map + MG_FB_SIZE);
    const int ok = e->fmt == 80 || e->fmt == 81;
    if (s->magic == MG_SHOWN_MAGIC && s->live == (uint32_t)ok && !w && s->w == e->w && s->h == e->h) return;
    s->pid = (uint32_t)getpid();
    s->w = e->w, s->h = e->h, s->fmt = e->fmt;
    const uint32_t n = s->seq + 1;
    s->r[n % MG_SHOWN_RECTS].x = x, s->r[n % MG_SHOWN_RECTS].y = y;
    s->r[n % MG_SHOWN_RECTS].w = w, s->r[n % MG_SHOWN_RECTS].h = h;
    s->r[n % MG_SHOWN_RECTS].seq = n;
    s->live = (uint32_t)ok;
    s->magic = MG_SHOWN_MAGIC;
    __atomic_store_n(&s->seq, n, __ATOMIC_RELEASE);
}

static struct mg_shown *shown(void) { return (struct mg_shown *)(fb_map + MG_FB_SIZE); }

static uint32_t seconds(void) { return (uint32_t)(now_ms() / 1e3) + 1; }

/* somebody reads the pixels in the file: the web panel, or an HDMI program that cannot use the shared buffers */
static int pixels_wanted(void) {
    static int always = -1;
    if (always < 0) always = getenv("MALUM_SYNC") != NULL;
    return always || seconds() - __atomic_load_n(&shown()->want, __ATOMIC_ACQUIRE) <= MG_WANT_SECONDS;
}

/* ... and it is time for them: reading them takes as long as two frames, so the web panel gets some of the frames only */
#define PIXELS_EVERY_MS 150.0
static double pixels_at;
static int pixels_due(void) {
    return pixels_wanted() && (getenv("MALUM_SYNC") || now_ms() - pixels_at >= PIXELS_EVERY_MS);
}

/* ---- the frame for the screen: copied on the GPU into one of three buffers the HDMI program draws from ---- */
/* A frame handed to the GPU and not waited for here: a thread waits and then shows it, and meanwhile the next
 * frame's commands are taken in. One at most; what needs the GPU idle or the frame shown calls settle() first. */
static struct {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    int busy, on;
    void *fence;
    struct tex e;
    unsigned out;
    double t0;
} fly = {.lock = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER};
static double fly_ms;
static unsigned fly_n;

static void settle(void) { /* called with the pipe entered */
    pthread_mutex_lock(&fly.lock);
    if (fly.busy) {
        pthread_mutex_unlock(&fly.lock);
        const double t = now_ms();
        pipe_leave();
        pthread_mutex_lock(&fly.lock);
        while (fly.busy) pthread_cond_wait(&fly.cond, &fly.lock);
        pthread_mutex_unlock(&fly.lock);
        pipe_enter();
        tr.fin += now_ms() - t;
        tr.nfin++;
        return;
    }
    pthread_mutex_unlock(&fly.lock);
}

static struct tex out_tex[MG_GPU_BUFS];
static unsigned out_n, out_now, out_seq, out_gen;
static int out_fd[MG_GPU_BUFS], out_bad, scan_bad;
static unsigned out_stride;
static uint64_t out_mod;

/* The web panel's full picture. Reading it back through the GPU stopped the drawing for 130 ms, so the screen skipped
 * frames for as long as somebody had the panel open. The screen buffers are plain rows (out_mod 0): a thread of its own
 * reads them where they are, and the drawing never waits. A frame drawn meanwhile can show in part of the picture;
 * the next one puts that right. */
static struct {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    int busy, started;
    unsigned which, seq;
    const uint8_t *map[MG_GPU_BUFS];
} bg = {.lock = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER};
static unsigned pix_seq; /* the out_seq the pixels in the file are of */

static void bg_wait(void) {
    pthread_mutex_lock(&bg.lock);
    while (bg.busy) pthread_cond_wait(&bg.cond, &bg.lock);
    pthread_mutex_unlock(&bg.lock);
}
static int bg_can(void) {
    static int off = -1;
    if (off < 0) off = getenv("MALUM_SYNC") != NULL;
    return !off && out_n == MG_GPU_BUFS && !out_mod && bg.map[0] && bg.started >= 0;
}

static void out_drop(void) {
    settle();
    finish();
    bg_wait();
    for (unsigned i = 0; i < MG_GPU_BUFS; i++) {
        if (bg.map[i]) munmap((void *)bg.map[i], (size_t)out_stride * out_tex[i].h);
        bg.map[i] = NULL;
    }
    for (unsigned i = 0; i < out_n; i++) {
        rwa_texture_destroy(out_tex[i].t);
        free(out_tex[i].mk);
        close(out_fd[i]);
    }
    out_n = 0;
}

/* A buffer the display hardware reads by itself: made by its own driver (vc4), drawn into by the GPU. Then nobody has to
 * draw the finished picture a second time to get it on the screen: that took a quarter of the GPU. -1: not possible */
static int scan_card(void) {
    static int fd = -2;
    if (fd != -2) return fd;
    fd = -1;
    if (getenv("MALUM_NOSCAN") || !access("/opt/idroid/no-scanout", F_OK)) return fd;
    for (int i = 0; i < 4 && fd < 0; i++) {
        char name[32];
        snprintf(name, sizeof name, "/dev/dri/card%d", i);
        const int c = open(name, O_RDWR | O_CLOEXEC);
        if (c < 0) continue;
        drmDropMaster(c); /* the first to open it becomes the one who sets the screen: that is the HDMI program */
        drmVersionPtr v = drmGetVersion(c);
        if (v && !strcmp(v->name, "vc4")) fd = c;
        else close(c);
        if (v) drmFreeVersion(v);
    }
    return fd;
}
static struct rwa_texture *scan_make(unsigned w, unsigned h, int *share, unsigned *pitch, char *why, size_t ws) {
    const int c = scan_card();
    struct drm_mode_create_dumb d = {.width = w, .height = h, .bpp = 32};
    snprintf(why, ws, "no display driver");
    if (c < 0 || drmIoctl(c, DRM_IOCTL_MODE_CREATE_DUMB, &d)) return NULL;
    struct rwa_texture *t = NULL;
    *share = -1;
    if (d.pitch % 64 == 0 && !drmPrimeHandleToFD(c, d.handle, DRM_CLOEXEC | DRM_RDWR, share)) {
        const struct rwa_texture_shape sh = {.pixel_format = 80, .type = 2, .width = w, .height = h, .depth = 1,
                                             .array_length = 1, .mip_levels = 1, .sample_count = 1, .usage = 1 | 4};
        t = rwa_texture_from_surface(dev, &sh, *share, 0, d.pitch, why, ws);
        if (!t) close(*share);
    }
    *pitch = d.pitch;
    struct drm_mode_destroy_dumb x = {.handle = d.handle}; /* the shared descriptor keeps the memory */
    drmIoctl(c, DRM_IOCTL_MODE_DESTROY_DUMB, &x);
    return t;
}

static int out_make(const struct tex *e) {
    char why[400] = "";
    if (out_n == MG_GPU_BUFS && out_tex[0].w == e->w && out_tex[0].h == e->h) return 1;
    if (out_bad) return 0;
    out_drop();
    const unsigned w = e->w, h = e->h; /* e is an entry of the table tex_make adds to */
    while (out_n < MG_GPU_BUFS && !scan_bad) {
        int fd;
        struct tex *n = &out_tex[out_n];
        memset(n, 0, sizeof *n);
        if (!(n->t = scan_make(w, h, &fd, &out_stride, why, sizeof why))) {
            if (scan_card() >= 0) printf("screen buffers of the display hardware: %s; the HDMI program draws the picture with the GPU\n", why);
            out_drop();
            scan_bad = 1;
            break;
        }
        n->w = w, n->h = h, n->fmt = n->real = 80, n->bpp = 4, n->rt = 1;
        if (w <= 4096 && h <= 4096 && (n->mk = malloc(sizeof *n->mk))) memset(n->mk, 0xff, sizeof *n->mk);
        out_fd[out_n++] = fd;
        out_mod = 0;
    }
    while (out_n < MG_GPU_BUFS) {
        if (!tex_make(~0ull - 16 - out_n, w, h, 80, 1, why, sizeof why)) break;
        struct tex n = texs[--ntex];
        int fd = rwa_texture_export(n.t, &out_stride, &out_mod);
        if (fd < 0) {
            snprintf(why, sizeof why, "not shareable");
            rwa_texture_destroy(n.t);
            break;
        }
        out_tex[out_n] = n;
        out_fd[out_n++] = fd;
    }
    if (out_n < MG_GPU_BUFS) {
        printf("shared screen buffers: %s; the pixels go through memory\n", why);
        out_drop();
        out_bad = 1;
        return 0;
    }
    for (unsigned i = 0; i < MG_GPU_BUFS && !out_mod; i++) {
        void *m = mmap(NULL, (size_t)out_stride * h, PROT_READ, MAP_SHARED, out_fd[i], 0);
        if (m == MAP_FAILED) {
            printf("screen buffers are not readable here (%s): the web panel's full picture goes through the GPU\n", strerror(errno));
            while (i--) munmap((void *)bg.map[i], (size_t)out_stride * h), bg.map[i] = NULL;
            break;
        }
        bg.map[i] = m;
    }
    out_gen++;
    printf("shared screen buffers: %ux%u, stride %u, modifier %#llx\n", w, h, out_stride, (unsigned long long)out_mod);
    return 1;
}

/* e is about to be shown: what it changes on the screen is what the other textures of the screen lack from now on */
static void marks_shown(struct tex *e) {
    uint64_t all[64], *now = all;
    memset(all, 0xff, sizeof all);
    if (e->mk && e->shown) {
        for (unsigned i = 0; i < 64; i++) all[i] = e->mk->drawn[i] | e->mk->lack[i];
    }
    for (unsigned k = 0; k < ntex + out_n; k++) {
        struct tex *t = k < ntex ? &texs[k] : &out_tex[k - ntex];
        if (!t->mk || t == e) continue;
        if (t->w == e->w && t->h == e->h) for (unsigned i = 0; i < 64; i++) t->mk->lack[i] |= now[i];
        else memset(t->mk->lack, 0xff, sizeof t->mk->lack);
    }
    if (e->mk) memset(e->mk, 0, sizeof *e->mk);
}

/* queued before the frame's one wait */
static int out_copy(struct tex *e) {
    char why[400] = "";
    if ((e->fmt != 80 && e->fmt != 81) || !out_make(e)) return 0;
    unsigned i = (out_now + 1) % MG_GPU_BUFS;
    const unsigned a = __atomic_load_n(&shown()->scan_now, __ATOMIC_SEQ_CST), b = __atomic_load_n(&shown()->scan_next, __ATOMIC_SEQ_CST);
    if (!out_mod) while (i == out_now || i + 1 == a || i + 1 == b) i = (i + 1) % MG_GPU_BUFS; /* three are taken at most, of four */
    struct marks *mk = out_tex[i].mk;
    if (copy_squares(e, &out_tex[i], mk ? mk->lack : NULL, why, sizeof why)) {
        note("screen copy", why);
        return 0;
    }
    if (mk) memset(mk->lack, 0, sizeof mk->lack);
    dirty_since_finish = 1;
    out_now = i;
    return 1;
}

/* While /tmp/malum-flicker is there: 48 x 27 points of every frame go to /tmp/flicker.bin, after the time in ms and the
 * frame's size (two uint32), to find a frame that is white, black or an older picture. tools/pi/flicker.py reads it. */
static void flicker_note(const struct tex *e, unsigned which) {
    static FILE *f;
    if (access("/tmp/malum-flicker", F_OK) || !bg_can()) {
        if (f) fclose(f), f = NULL;
        return;
    }
    if (!f && !(f = fopen("/tmp/flicker.bin", "wb"))) return;
    struct {
        double ms;
        uint32_t w, h, p[27 * 48];
    } r = {now_ms(), e->w, e->h, {0}};
    for (unsigned y = 0; y < 27; y++)
        for (unsigned x = 0; x < 48; x++)
            memcpy(&r.p[y * 48 + x], bg.map[which] + (size_t)((2 * y + 1) * e->h / 54) * out_stride + (2 * x + 1) * e->w / 96 * 4, 4);
    fwrite(&r, sizeof r, 1, f);
}

static void out_show(const struct tex *e, unsigned which, int ok) {
    struct mg_shown *s = shown();
    if (!ok) {
        s->gpu_gen = 0;
        return;
    }
    s->pid = (uint32_t)getpid();
    s->w = e->w, s->h = e->h, s->fmt = e->fmt;
    for (unsigned i = 0; i < 3; i++) s->gpu_fd[i] = out_fd[i];
    s->gpu_fd3 = out_fd[3];
    s->gpu_stride = out_stride;
    s->gpu_mod = out_mod;
    s->gpu_gen = out_gen;
    s->live = 1;
    s->magic = MG_SHOWN_MAGIC;
    __atomic_store_n(&s->gpu_now, which, __ATOMIC_SEQ_CST);
    flicker_note(e, which);
    __atomic_store_n(&s->gpu_seq, ++out_seq, __ATOMIC_RELEASE);
}

/* The picture's pixels into MG_FB, raw texels in the target's own format. Only what differs from what is there is
 * written, in 64-pixel steps; c gets that rectangle (x0, y0, x1, y1). 0, or the reply's status. */
static void *bg_worker(void *unused) {
    (void)unused;
    static uint8_t row[MG_FB_STRIDE];
    static unsigned lw, lh;
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 10); /* macOS comes first */
    pthread_mutex_lock(&bg.lock);
    for (;;) {
        while (!bg.busy) pthread_cond_wait(&bg.cond, &bg.lock);
        const unsigned which = bg.which, seq = bg.seq;
        pthread_mutex_unlock(&bg.lock);
        const struct tex *e = &out_tex[which];
        const size_t n = (size_t)e->w * 4, step = 256;
        const int same = lw == e->w && lh == e->h;
        struct dma_buf_sync sy = {DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
        ioctl(out_fd[which], DMA_BUF_IOCTL_SYNC, &sy);
        size_t x0 = n, x1 = 0;
        unsigned y0 = 0, y1 = 0;
        for (unsigned y = 0; y < e->h && y < MG_FB_ROWS && n <= MG_FB_STRIDE; y++) {
            uint8_t *to = fb_map + (size_t)y * MG_FB_STRIDE;
            memcpy(row, bg.map[which] + (size_t)y * out_stride, n); /* once: this memory is slow to read */
            size_t a = 0, b = n;
            if (same) {
                while (a < n && !memcmp(to + a, row + a, n - a < step ? n - a : step)) a += step;
                if (a >= n) continue;
                while (b > a + step && !memcmp(to + (b - 1) / step * step, row + (b - 1) / step * step, b - (b - 1) / step * step))
                    b = (b - 1) / step * step;
            }
            memcpy(to + a, row + a, b - a);
            if (!y1) y0 = y;
            y1 = y + 1;
            if (a < x0) x0 = a;
            if (b > x1) x1 = b;
        }
        sy.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
        ioctl(out_fd[which], DMA_BUF_IOCTL_SYNC, &sy);
        lw = e->w, lh = e->h;
        if (y1) show(e, (unsigned)(x0 / 4), y0, (unsigned)((x1 - x0) / 4), y1 - y0);
        else show(e, 0, 0, 0, 0);
        pixels_at = now_ms();
        pix_seq = seq;
        __atomic_store_n(&shown()->behind, 0, __ATOMIC_RELEASE);
        pthread_mutex_lock(&bg.lock);
        bg.busy = 0;
        pthread_cond_broadcast(&bg.cond);
    }
    return NULL;
}
/* asks for the pixels of screen buffer `which`, which the GPU has finished; not while the last ones are still written */
static void bg_ask(unsigned which, unsigned seq) {
    pthread_mutex_lock(&bg.lock);
    if (!bg.started) {
        pthread_t t;
        bg.started = pthread_create(&t, NULL, bg_worker, NULL) ? -1 : 1;
    }
    if (bg.started > 0 && !bg.busy) {
        bg.which = which;
        bg.seq = seq;
        bg.busy = 1;
        pthread_cond_broadcast(&bg.cond);
    }
    pthread_mutex_unlock(&bg.lock);
}

static int pixels(struct tex *e, unsigned x, unsigned y, unsigned w, unsigned h, int same, unsigned c[4], double *t2) {
    char why[300] = "";
    c[0] = c[1] = c[2] = c[3] = 0;
    bg_wait();
    if ((size_t)(x + w) * e->bpp > MG_FB_STRIDE || y + h > MG_FB_ROWS) return 4;
    size_t need = (size_t)w * h * e->bpp;
    if (need > rb_cap) {
        free(rb_buf);
        rb_buf = malloc(need);
        rb_cap = rb_buf ? need : 0;
    }
    if (!rb_buf) return 5;
    unsigned o3[3] = {x, y, 0}, s3[3] = {w, h, 1};
    if (tex_get(e, o3, s3, rb_buf, w * e->bpp, why, sizeof why)) {
        printf("present read: %s\n", why);
        return 6;
    }
    *t2 = now_ms();
    unsigned cx0 = ~0u, cy0 = 0, cx1 = 0, cy1 = 0;
    for (unsigned r = 0; r < h; r++) {
        uint8_t *to = fb_map + (size_t)(y + r) * MG_FB_STRIDE + (size_t)x * e->bpp;
        const uint8_t *from = rb_buf + (size_t)r * w * e->bpp;
        const size_t n = (size_t)w * e->bpp, step = 64u * e->bpp;
        size_t a = 0, b = n;
        if (same) {
            while (a < n && !memcmp(to + a, from + a, n - a < step ? n - a : step)) a += step;
            if (a >= n) continue;
            while (b > a + step && !memcmp(to + (b - 1) / step * step, from + (b - 1) / step * step, b - (b - 1) / step * step))
                b = (b - 1) / step * step;
        }
        memcpy(to + a, from + a, b - a);
        if (cx0 == ~0u) cy0 = y + r;
        cy1 = y + r + 1;
        if (x + a / e->bpp < cx0) cx0 = x + (unsigned)(a / e->bpp);
        if (x + b / e->bpp > cx1) cx1 = x + (unsigned)(b / e->bpp);
    }
    if (cx0 == ~0u) cx0 = 0;
    show(e, cx0, cy0, cx1 - cx0, cy1 - cy0);
    __atomic_store_n(&shown()->behind, 0, __ATOMIC_RELEASE);
    pixels_at = now_ms();
    pix_seq = out_seq;
    c[0] = cx0, c[1] = cy0, c[2] = cx1, c[3] = cy1;
    return 0;
}

/* nothing new is drawn, and somebody has begun to look at the pixels */
static void pixels_idle(void) {
    unsigned c[4];
    double t;
    if (!fb_map || !out_n || !pixels_due()) return;
    if (bg_can()) {
        settle();
        if (pix_seq != out_seq) bg_ask(out_now, out_seq);
        return;
    }
    if (!shown()->behind) return;
    settle();
    pixels(&out_tex[out_now], 0, 0, out_tex[out_now].w, out_tex[out_now].h, 0, c, &t);
}

/* The web panel's quick mode: the frame made small by the GPU, so that a quarter of the pixels is read. */
#define SMALL_EVERY_MS 33.0
static int small_wanted(void) {
    return fb_map && out_n && shown()->gpu_gen && seconds() - __atomic_load_n(&shown()->want_small, __ATOMIC_ACQUIRE) <= MG_WANT_SECONDS;
}

static struct tex small_tex;
static double small_at;
static int small_bad;

/* asks the GPU for the small copy of out_tex[which]; 1 when that is under way */
static int small_ask(unsigned which) {
    if (small_bad || !small_wanted() || now_ms() - small_at < SMALL_EVERY_MS) return 0;
    char why[300] = "";
    const struct tex *e = &out_tex[which];
    const unsigned w = e->w < MG_SMALL_W ? e->w : MG_SMALL_W;
    unsigned h = (unsigned)((unsigned long long)e->h * w / e->w);
    if (h > MG_SMALL_W) h = MG_SMALL_W;
    if (!h) return 0;
    if (!small_tex.t || small_tex.w != w || small_tex.h != h) {
        if (small_tex.t) rwa_texture_destroy(small_tex.t);
        free(small_tex.mk);
        memset(&small_tex, 0, sizeof small_tex);
        if (!tex_make(~0ull - 32, w, h, 80, 1, why, sizeof why)) {
            printf("small picture: %s\n", why);
            small_bad = 1;
            return 0;
        }
        small_tex = texs[--ntex];
    }
    rwa_texture_scale(e->t, small_tex.t);
    dirty_since_finish = 1;
    small_at = now_ms();
    return 1;
}

/* the GPU has made it (frame number seq): to where the web panel reads */
static void small_give(unsigned seq) {
    char why[300] = "";
    struct mg_shown *s = shown();
    const unsigned o[3] = {0, 0, 0}, sz[3] = {small_tex.w, small_tex.h, 1}, to = !s->small_now;
    if (tex_get(&small_tex, o, sz, fb_map + MG_FB_SIZE + 4096 + to * MG_SMALL_BYTES, small_tex.w * 4, why, sizeof why)) {
        note("small picture", why);
        return;
    }
    s->small_w = small_tex.w, s->small_h = small_tex.h;
    s->small_now = to;
    __atomic_store_n(&s->small_seq, seq, __ATOMIC_RELEASE);
}

static void small(void) {
    if (!small_wanted()) return;
    settle();
    if (shown()->small_seq == out_seq || !small_ask(out_now)) return;
    finish();
    small_give(out_seq);
}

static void *fly_worker(void *unused) {
    (void)unused;
    pthread_mutex_lock(&fly.lock);
    for (;;) {
        while (!fly.busy) pthread_cond_wait(&fly.cond, &fly.lock);
        pthread_mutex_unlock(&fly.lock);
        if (rwa_submit_wait(dev, fly.fence)) printf("a frame was not finished within two seconds\n");
        out_show(&fly.e, fly.out, 1);
        if (!bg_can()) __atomic_store_n(&shown()->behind, 1, __ATOMIC_RELEASE);
        else if (now_ms() - pixels_at >= PIXELS_EVERY_MS) { /* younger ones count as current, or a reader never finds them so */
            __atomic_store_n(&shown()->behind, 1, __ATOMIC_RELEASE);
            if (pixels_wanted()) bg_ask(fly.out, out_seq);
        }
        const double t = now_ms() - fly.t0;
        if (fly.on) {
            pipe_enter();
            small_give(out_seq);
            pipe_leave();
        }
        fly_ms += t;
        if (++fly_n == 300) {
            printf("frames under way: %.1f ms each from present to screen\n", fly_ms / fly_n);
            fly_ms = 0, fly_n = 0;
        }
        pthread_mutex_lock(&fly.lock);
        fly.busy = 0;
        pthread_cond_broadcast(&fly.cond);
    }
    return NULL;
}

/* Hands the frame over; its copy for the screen is queued. The frame before it is on the screen by then. */
static void fly_away(const struct tex *e, double t0) {
    const int sm = small_ask(out_now);
    static int started;
    if (!started) {
        pthread_t t;
        started = !pthread_create(&t, NULL, fly_worker, NULL) ? 1 : -1;
    }
    if (started < 0) {
        finish();
        out_show(e, out_now, 1);
        if (sm) small_give(out_seq);
        return;
    }
    void *fence = rwa_submit(dev);
    pthread_mutex_lock(&fly.lock);
    fly.fence = fence;
    fly.e = *e;
    fly.out = out_now;
    fly.on = sm;
    fly.t0 = t0;
    fly.busy = 1;
    pthread_cond_broadcast(&fly.cond);
    pthread_mutex_unlock(&fly.lock);
}

static void on_present(const struct mg_present *m, struct mg_reply *rep) {
    memset(rep, 0, sizeof *rep);
    pass_print();
    const double t0 = now_ms();
    struct tex *e = tex_find(m->id);
    const int whole = m->dw && m->dh;
    const int fresh = e && (whole || (e->dx1 > e->dx0 && e->dy1 > e->dy0));
    settle(); /* the frame before this one is done: its buffers are free, and there is a place for this one */
    e = tex_find(m->id);
    if (fresh) marks_shown(e);
    const int on_gpu = fresh && out_copy(e);
    const int away = on_gpu && (bg_can() || !pixels_due());
    if (!away) finish();
    const double t1 = now_ms();
    e = tex_find(m->id);
    rep->draws = n_draws;
    rep->drawn = n_ok;
    rep->refused = n_refused;
    n_draws = n_ok = n_refused = 0;
    frame_no++;
    if (!e) {
        rep->status = 1;
        return;
    }
    e->last_use = frame_no;
    if (!fresh) {
        if (!dirty_since_finish) pool_reset();
        evict();
        return;
    } /* nothing changed: status 0, no pixels */
    unsigned x = whole ? m->x : e->dx0, y = whole ? m->y : e->dy0;
    unsigned w = whole ? m->dw : e->dx1 - e->dx0, h = whole ? m->dh : e->dy1 - e->dy0;
    e->dx0 = e->dy0 = e->dx1 = e->dy1 = 0;
    if (x >= e->w || y >= e->h) {
        rep->status = 3;
        return;
    }
    if (x + w > e->w) w = e->w - x;
    if (y + h > e->h) h = e->h - y;
    if (!away) out_show(e, out_now, on_gpu);
    double t2 = t1;
    if (away) {
        fly_away(e, t0);
        shown_rows = 0;
        x = y = w = h = 0;
    } else {
        struct tex *last = tex_find(shown_id);
        const int same = shown_rows && last && last->w == e->w && last->h == e->h && last->fmt == e->fmt;
        unsigned c[4];
        if (!same) x = y = 0, w = e->w, h = e->h;
        if ((rep->status = (uint32_t)pixels(e, x, y, w, h, same, c, &t2))) return;
        if (c[2] > c[0])
            for (unsigned i = 0; i < ntex; i++)
                if (texs[i].shown && &texs[i] != e) box_add(&texs[i].ox0, &texs[i].oy0, &texs[i].ox1, &texs[i].oy1, c[0], c[1], c[2], c[3]);
        if (same && e->shown) {
            if (c[2] > c[0]) box_add(&e->ox0, &e->oy0, &e->ox1, &e->oy1, c[0], c[1], c[2], c[3]);
            x = e->ox0, y = e->oy0, w = e->ox1 - e->ox0, h = e->oy1 - e->oy0;
        } else {
            x = y = 0, w = e->w, h = e->h;
        }
        shown_rows = 1;
    }
    static double sf, sr, sc, first;
    static unsigned sn;
    if (!sn) first = t0;
    sf += t1 - t0, sr += t2 - t1, sc += now_ms() - t2;
    if (++sn == (getenv("MALUM_TIMES") ? 20 : 300)) {
        printf("per frame: GPU %.1f ms, read %.1f ms, compare %.1f ms; %.1f frames/s\n", sf / sn, sr / sn, sc / sn,
               (sn - 1) * 1e3 / (t0 - first + 1e-3));
        sf = sr = sc = 0, sn = 0;
    }
    e->ox0 = e->oy0 = e->ox1 = e->oy1 = 0;
    e->shown = frame_no;
    shown_id = m->id;
    rep->x = x;
    rep->y = y;
    rep->w = w;
    rep->h = h;
    if ((rep->drawn && !logged_drawn) || (frame_no % 30) == 1 || rep->refused)
        printf("present #%llu: %ux%u rect %u,%u %ux%u; draws %u ok %u refused %u; %u textures %lluMB, %llu "
               "released\n",
               (unsigned long long)frame_no, e->w, e->h, x, y, w, h, rep->draws, rep->drawn, rep->refused,
               ntex, (unsigned long long)(tex_bytes() >> 20), (unsigned long long)textures_released);
    if (rep->drawn) logged_drawn = 1;
    if (away) ps = ps == &pools[0] ? &pools[1] : &pools[0]; /* this one's frame was waited for by settle() above */
    pool_reset();
    evict();
    if (!away) small();
}

static void reset_state(void) {
    settle();
    finish();
    while (ntex) {
        rwa_texture_destroy(texs[--ntex].t);
        free(texs[ntex].mk);
    }
    pool_reset();
    textures_released = 0;
    shown_id = 0;
    shown_rows = 0;
    if (fb_map) ((struct mg_shown *)(fb_map + MG_FB_SIZE))->live = 0, shown()->gpu_gen = 0;
    n_draws = n_ok = n_refused = 0;
    logged_drawn = 0;
    printf("client connected: state reset\n");
}

/* ---- transport ---------------------------------------------------------------------------------------------------- */
static int read_full(int fd, void *buf, size_t n) {
    uint8_t *p = buf;
    while (n) {
        ssize_t r = read(fd, p, n);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

/* the request pipe, read in large pieces: a draw is two small messages now, and there are thousands in a large frame */
static uint8_t in_buf[256 << 10];
static size_t in_at, in_end;
static int take(int fd, void *buf, size_t n) {
    uint8_t *p = buf;
    while (n) {
        if (in_at == in_end) {
            if (n >= sizeof in_buf) return read_full(fd, p, n);
            ssize_t r = read(fd, in_buf, sizeof in_buf);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) return -1;
            in_at = 0;
            in_end = (size_t)r;
        }
        const size_t k = n < in_end - in_at ? n : in_end - in_at;
        memcpy(p, in_buf + in_at, k);
        in_at += k;
        p += k;
        n -= k;
    }
    return 0;
}
static int more_within(int fd, int ms) { /* is there another request, now or within ms */
    struct pollfd p = {.fd = fd, .events = POLLIN};
    return in_at < in_end || poll(&p, 1, ms) != 0;
}

static int write_full(int fd, const void *buf, size_t n) {
    const uint8_t *p = buf;
    while (n) {
        ssize_t r = write(fd, p, n);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

static int dispatch(const struct mg_hdr *h, uint8_t *buf, struct mg_reply *rep) {
    int reply = 0;
    switch (h->type) {
    case MG_HELLO: {
        if (h->len != 0 && h->len != sizeof client_caps) return -1;
        client_caps = 0;
        if (h->len) memcpy(&client_caps, buf, sizeof client_caps);
        client_caps &= MG_CAP_TEX_RELEASE | MG_CAP_COMPUTE | MG_CAP_NEEDS;
        printf("client hello (texture release %s)\n", client_caps ? "enabled" : "disabled");
        memset(rep, 0, sizeof *rep);
        rep->draws = client_caps;
        reply = 1;
        break;
    }
    case MG_NEEDS: {
        if (h->len != 164 || !memchr(buf, 0, 160)) return -1;
        uint32_t fmt;
        memcpy(&fmt, buf + 160, 4);
        memset(rep, 0, sizeof *rep);
        reply = 1;
        const struct pipe_ent *pe = find_pipeline((const char *)buf); /* not known: the draw itself waits for it */
        const char *why;
        struct rcache *rc = pe ? render_for(pe, fmt, &why) : NULL;
        rep->status = !rc;
        uint32_t *out = &rep->x;
        for (unsigned i = 0; rc && i < 32; i++) {
            const unsigned n = i < 16 ? rc->info.vertex_reads[i] : rc->info.fragment_reads[i - 16];
            unsigned c = 0;
            if (n) for (c = 1; c < 15 && n > 8u << c; c++) {}
            out[i / 8] |= c << i % 8 * 4;
        }
        break;
    }
    case MG_TEX_RELEASE: {
        uint64_t id;
        if (!(client_caps & MG_CAP_TEX_RELEASE) || h->len != sizeof id) return -1;
        memcpy(&id, buf, sizeof id);
        struct tex *e = tex_find(id);
        if (e) {
            tex_drop(e);
            textures_released++;
        }
        break;
    }
    case MG_PASS:
        if (h->len >= sizeof(struct mg_pass)) on_pass((struct mg_pass *)buf, buf + sizeof(struct mg_pass));
        break;
    case MG_TEX:
        if (h->len >= sizeof(struct mg_tex)) {
            struct mg_tex *t = (struct mg_tex *)buf;
            if (h->len >= sizeof *t + t->len) on_tex(t, buf + sizeof *t);
        }
        break;
    case MG_DRAW:
        if (h->len >= sizeof(struct mg_draw)) {
            const struct mg_draw *draw = (const struct mg_draw *)buf;
            size_t need = (size_t)draw->ib_len + sizeof *draw;
            for (unsigned i = 0; i < 16; i++)
                need += (size_t)draw->vb_len[i] + draw->fb_len[i];
            if (need > h->len || !memchr(draw->label, 0, sizeof draw->label)) return -1;
            on_draw(draw, buf + sizeof *draw);
        }
        break;
    case MG_COMPUTE_INFO: {
        if (h->len != 96 || !memchr(buf, 0, 96)) return -1;
        struct kern *k = kernel_for((const char *)buf, 0);
        memset(rep, 0, sizeof *rep);
        rep->status = !(k && k->c);
        rep->draws = k ? k->writes : 0;
        reply = 1;
        break;
    }
    case MG_COMPUTE:
        if (h->len >= sizeof(struct mg_compute)) {
            const struct mg_compute *m = (const struct mg_compute *)buf;
            size_t need = sizeof *m;
            for (unsigned i = 0; i < 16; i++) need += m->buf_len[i];
            if (need > h->len || !memchr(m->name, 0, sizeof m->name)) return -1;
            on_compute(m, buf + sizeof *m);
        }
        break;
    case MG_COPY:
        if (h->len == sizeof(struct mg_copy)) on_copy((const struct mg_copy *)buf);
        break;
    case MG_PRESENT:
        if (h->len >= sizeof(struct mg_present)) {
            on_present((struct mg_present *)buf, rep);
            reply = 1;
        }
        break;
    default:
        break;
    }
    return reply;
}

/* MALUM_RECORD=FILE: what macOS sends, kept for replaying it later (at most 1.5 GB) */
static void record(const struct mg_hdr *h, const uint8_t *body) {
    static FILE *f;
    static uint64_t size;
    static int off;
    if (off) return;
    if (!f) {
        const char *path = getenv("MALUM_RECORD");
        if (!path && !access("/tmp/malum-record", F_OK)) path = "/opt/idroid/stream.bin"; /* looked at when macOS connects */
        if (!path || !*path || !(f = fopen(path, "wb"))) {
            off = 1;
            return;
        }
    }
    if ((size += sizeof *h + h->len) > 1500000000ull) {
        fclose(f);
        off = 1;
        return;
    }
    fwrite(h, sizeof *h, 1, f);
    fwrite(body, 1, h->len, f);
    if (h->type == MG_PRESENT) fflush(f);
}

/* Keep MG_REQ open for nonblocking client opens until the first request has bytes.
 * Then let client close (including a partial packet) produce EOF on the real reader. */
static int serve(int rfd, int fd, int keeper) {
    static uint8_t *buf;
    static size_t cap;
    struct pollfd request = {.fd = rfd, .events = POLLIN};
    int ready;
    do {
        ready = poll(&request, 1, -1);
    } while (ready < 0 && errno == EINTR);
    close(keeper);
    if (ready < 0 || !(request.revents & POLLIN)) return 0;
    in_at = in_end = 0;
    int reset_pending = 0, rested = 0; /* rested: given back since the last frame */
    for (;;) {
        struct mg_hdr h;
        /* Still: the copies others asked for, then once what the last frames left behind. A copy nobody asks for is looked
         * at four times a second only (it was twenty, for as long as the desktop did nothing). */
        for (int waited = 0; !reset_pending && fb_map && (shown()->behind || pix_seq != out_seq || small_wanted() || !rested);) {
            const int ms = small_wanted() ? 12 : pixels_due() ? 50 : 250;
            if (more_within(rfd, ms)) break;
            waited += ms;
            pipe_enter();
            pixels_idle();
            small();
            if (!rested && waited >= 1500) trim(), rested = 1;
            pipe_leave();
        }
        if (take(rfd, &h, sizeof h)) return 0;
        if (rested && cap > 4u << 20) free(buf), buf = NULL, cap = 0;
        if (h.type == MG_PRESENT) rested = 0;
        if (h.magic != MG_MAGIC || h.len > (96u << 20)) {
            printf("bad request header (magic %08x len %u)\n", h.magic, h.len);
            return 1;
        }
        if (h.len > cap) {
            free(buf);
            buf = malloc(h.len);
            cap = buf ? h.len : 0;
            if (!buf) return 1;
        }
        if (h.len && take(rfd, buf, h.len)) return 0;
        record(&h, buf);
        struct mg_reply rep;
        int reply;
        if (h.type == MG_HELLO) {
            /* Answer without waiting on compilation. Discard old GPU resources before the next command. */
            reply = dispatch(&h, buf, &rep);
            reset_pending = 1;
        } else {
            if (reset_pending) {
                pipe_enter();
                reset_state();
                pipe_leave();
                reset_pending = 0;
            }
            if (h.type != MG_DRAW) pipe_enter();
            /* WindowServer is let go at once and the frame finished after that: it answers every program's
             * questions on the thread that would wait here. MALUM_SYNC=1: as before, for the replay tests. */
            static int in_step = -1;
            if (in_step < 0) in_step = getenv("MALUM_SYNC") != NULL;
            int early = 0;
            if (h.type == MG_PRESENT && !in_step && h.len >= sizeof(struct mg_present) &&
                tex_find(((struct mg_present *)buf)->id)) {
                memset(&rep, 0, sizeof rep);
                rep.draws = n_draws;
                rep.drawn = n_ok;
                rep.refused = n_refused;
                struct mg_hdr rh = {MG_MAGIC, MG_REPLY, sizeof rep, h.seq};
                if (write_full(fd, &rh, sizeof rh) || write_full(fd, &rep, sizeof rep)) {
                    pipe_leave();
                    return 0;
                }
                early = 1;
            }
            const double d0 = now_ms();
            if (!tr.begin) tr.begin = d0;
            reply = dispatch(&h, buf, &rep);
            const double d1 = now_ms();
            if (h.type == MG_TEX) tr.tex += d1 - d0, tr.ntex++, tr.bytes += h.len;
            else if (h.type == MG_DRAW) tr.draw += d1 - d0, tr.ndraw++;
            tr.busy += d1 - d0;
            if (h.type == MG_PRESENT) {
                if (!access(TRACE_FLAG, F_OK))
                    printf("T %.1f idle %.1f build %.1f (busy %.1f: tex %u %.1f ms %lluK, draw %u %.1f) present %.1f, waits %u %.1f\n",
                           d1, tr.begin - tr.end, d0 - tr.begin, tr.busy - (d1 - d0), tr.ntex, tr.tex, tr.bytes >> 10,
                           tr.ndraw, tr.draw, d1 - d0, tr.nfin, tr.fin);
                memset(&tr, 0, sizeof tr);
                tr.end = d1;
            }
            if (early && reply > 0) reply = 0;
            if (h.type != MG_DRAW) pipe_leave();
        }
        if (reply < 0) return 1;
        if (reply) {
            struct mg_hdr rh = {MG_MAGIC, MG_REPLY, sizeof rep, h.seq};
            if (write_full(fd, &rh, sizeof rh) || write_full(fd, &rep, sizeof rep)) return 0;
        }
    }
}

static void crash(int sig, siginfo_t *si, void *uc) {
    char b[240];
    const ucontext_t *u = uc;
    int n = snprintf(b, sizeof b, "\nCRASH sig=%d addr=%p pc=%p lr=%p\n", sig, si->si_addr,
                     (void *)u->uc_mcontext.pc, (void *)u->uc_mcontext.regs[30]);
    write(1, b, (size_t)n);
    void *bt[40];
    int k = backtrace(bt, 40);
    backtrace_symbols_fd(bt, k, 1);
    _exit(128 + sig);
}

static int open_listener(void) {
    unlink(MG_REQ);
    unlink(MG_REP);
    if (mkfifo(MG_REQ, 0666) || mkfifo(MG_REP, 0666)) {
        perror("mkfifo");
        return -1;
    }
    chmod(MG_REQ, 0666);
    chmod(MG_REP, 0666);
    int keeper = open(MG_REQ, O_RDWR);
    if (keeper < 0) perror(MG_REQ);
    return keeper;
}

static int open_fb(void) {
    int ffd = open(MG_FB, O_RDWR | O_CREAT, 0666);
    if (ffd < 0 || ftruncate(ffd, MG_FB_FILE)) {
        perror(MG_FB);
        return -1;
    }
    fchmod(ffd, 0666);
    void *map = mmap(NULL, MG_FB_FILE, PROT_READ | PROT_WRITE, MAP_SHARED, ffd, 0);
    close(ffd);
    if (map == MAP_FAILED) {
        perror("mmap fb");
        return -1;
    }
    if (fb_map) munmap(fb_map, MG_FB_FILE);
    fb_map = map;
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc < 3) {
        fprintf(stderr, "usage: malum_gpud LIB.metallib MANIFEST\n");
        return 2;
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = crash;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    unlink(MG_SOCK);
    int keeper = open_listener();
    if (keeper < 0) return 1;

    char why[512] = "";
    dev = rwa_device_open(why, sizeof why);
    if (!dev) {
        printf("device_open: %s\n", why);
        return 1;
    }
    printf("device: %s\n", rwa_device_name(dev));
    rwa_draw_wait(getenv("MALUM_GPUD_WAIT") != NULL); /* one wait a frame, in finish() */
    if (load_manifest(argv[1], argv[2])) return 1;

    if (open_fb()) return 1;
    rwa_set_pipe_lock(pipe_enter, pipe_leave);
    if (start_pipeline_worker()) return 1;
    printf("listening on %s / %s\n", MG_REQ, MG_REP);
    for (;;) {
        int rq = open(MG_REQ, O_RDONLY);
        if (rq < 0) {
            perror(MG_REQ);
            return 1;
        }
        /* macOS empties /private/tmp while it starts, these files too: look at them until somebody connects */
        int rp;
        while ((rp = open(MG_REP, O_WRONLY | O_NONBLOCK)) < 0 || access(MG_REQ, F_OK) || access(MG_FB, F_OK)) {
            if (rp >= 0 || errno == ENOENT) {
                if (rp >= 0) close(rp);
                close(rq);
                close(keeper);
                if ((keeper = open_listener()) < 0 || open_fb()) return 1;
                rq = open(MG_REQ, O_RDONLY);
                if (rq < 0) return 1;
                printf("the pipes had been deleted; made again\n");
            } else if (errno != ENXIO && errno != EINTR) {
                break;
            }
            usleep(20000);
        }
        if (rp >= 0) fcntl(rp, F_SETFL, O_WRONLY);
        if (rp < 0) {
            perror(MG_REP);
            return 1;
        }
        printf("client connected\n");
        int broken = serve(rq, rp, keeper);
        close(rp);
        close(rq);
        if (broken) {
            printf("request stream broken; reopening FIFOs\n");
            keeper = open_listener();
        } else {
            printf("client gone\n");
            keeper = open(MG_REQ, O_RDWR);
            if (keeper < 0) perror(MG_REQ);
        }
        if (keeper < 0) return 1;
    }
}
