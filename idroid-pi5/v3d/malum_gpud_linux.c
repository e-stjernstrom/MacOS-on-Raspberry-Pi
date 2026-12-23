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
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <time.h>
#include <ucontext.h>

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
    unsigned ox0, oy0, ox1, oy1; /* what changed on the screen since then: the copy macOS keeps of it lacks it */
};
static void dirty_full(struct tex *t) {
    t->dx0 = 0;
    t->dy0 = 0;
    t->dx1 = t->w;
    t->dy1 = t->h;
}
static void dirty_add(struct tex *t, long x, long y, long w, long h) {
    long x1 = x + w, y1 = y + h;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x1 > (long)t->w) x1 = t->w;
    if (y1 > (long)t->h) y1 = t->h;
    if (x1 <= x || y1 <= y) return;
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
static void catch_up(struct tex *e) {
    struct tex *s = tex_find(shown_id);
    if (!s || s == e || !e->shown || e->shown >= s->shown || s->w != e->w || s->h != e->h || s->fmt != e->fmt) return;
    char why[400] = "";
    const unsigned o[3] = {0, 0, 0}, sz[3] = {e->w, e->h, 1};
    if (copy_texels(s, o, e, o, sz, why, sizeof why)) {
        note("catch up", why);
        return;
    }
    e->shown = s->shown;
    dirty_since_finish = 1;
}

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
    if (!fresh && m->load == 1) catch_up(e);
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

static void on_tex(const struct mg_tex *m, const uint8_t *bytes) {
    char why[600] = "";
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
        if (pe || seen || now_ms() - t0 > 2000) return pe;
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
        while (rc->state != PIPE_READY && !pthread_cond_timedwait(&pipeline_done, &pipeline_lock, &until)) {}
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

static void draw_ready(const struct mg_draw *m, const uint8_t *data, struct tex *rt, struct rcache *rc) {
    char why[1024] = "";
    const struct pipe_ent *pe = rc->pipeline;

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
    static const uint8_t zeros[4096];
    for (unsigned i = 0; i < 16; i++) {
        struct rwa_buffer *b;
        size_t off;
        if (i < rc->info.vertex_buffers && !vbufs[i] && !is_stream[i] && !pool_alloc(zeros, sizeof zeros, &b, &off)) {
            vbufs[i] = vtab[i].buffer = b;
            vtab[i].offset = off;
            if (i + 1 > nvb) nvb = i + 1;
        }
        if (i < rc->info.fragment_buffers && !fbufs[i] && !pool_alloc(zeros, sizeof zeros, &b, &off)) {
            fbufs[i] = ftab[i].buffer = b;
            ftab[i].offset = off;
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
        struct tex *t = tex_find(m->ft_id[i]);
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
    if (m->has_sc) d.scissor = m->sc;
    if (rt->w == 1280 && rt->h == 800 && frame_no >= 118 && frame_no <= 160) {
        printf("DRAW f=%llu lab=%s cnt=%u sc=%u(%u,%u,%u,%u) vp=%u(%.0f,%.0f,%.0f,%.0f) nft=%u\n",
               (unsigned long long)frame_no, m->label, m->count,
               m->has_sc, m->sc[0], m->sc[1], m->sc[2], m->sc[3],
               m->has_vp, m->vp[0], m->vp[1], m->vp[2], m->vp[3], nft);
    }
    double td = now_ms();
    rwa_render_inline(rc->r, fdata, m->fb_len);
    if (rwa_render_draw(rc->r, &d, why, sizeof why)) {
        n_refused++;
        note(m->label, why);
        return;
    }
    td = now_ms() - td;
    if (td > 200) printf("slow draw %s fmt %u: %.0f ms\n", m->label, rt->fmt, td);
    dirty_since_finish = 1;
    n_ok++;
    if (m->has_sc)
        dirty_add(rt, m->sc[0], m->sc[1], m->sc[2], m->sc[3]);
    else if (m->has_vp)
        dirty_add(rt, (long)m->vp[0], (long)m->vp[1], (long)m->vp[2], (long)m->vp[3]);
    else
        dirty_full(rt);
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
        struct tex *e = m->tex_w[i] ? tex_find(m->tex_id[i]) : NULL;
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
    struct tex *s = tex_find(m->src), *d = tex_find(m->dst);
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
static int out_fd[MG_GPU_BUFS], out_bad;
static unsigned out_stride;
static uint64_t out_mod;

static void out_drop(void) {
    settle();
    finish();
    for (unsigned i = 0; i < out_n; i++) {
        rwa_texture_destroy(out_tex[i].t);
        close(out_fd[i]);
    }
    out_n = 0;
}

static int out_make(const struct tex *e) {
    char why[400] = "";
    if (out_n == MG_GPU_BUFS && out_tex[0].w == e->w && out_tex[0].h == e->h) return 1;
    if (out_bad) return 0;
    out_drop();
    const unsigned w = e->w, h = e->h; /* e is an entry of the table tex_make adds to */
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
    out_gen++;
    printf("shared screen buffers: %ux%u, stride %u, modifier %#llx\n", w, h, out_stride, (unsigned long long)out_mod);
    return 1;
}

/* queued before the frame's one wait */
static int out_copy(struct tex *e) {
    char why[400] = "";
    if ((e->fmt != 80 && e->fmt != 81) || !out_make(e)) return 0;
    const unsigned o[3] = {0, 0, 0}, sz[3] = {e->w, e->h, 1};
    const unsigned i = (out_now + 1) % MG_GPU_BUFS;
    if (copy_texels(e, o, &out_tex[i], o, sz, why, sizeof why)) {
        note("screen copy", why);
        return 0;
    }
    dirty_since_finish = 1;
    out_now = i;
    return 1;
}

static void out_show(const struct tex *e, unsigned which, int ok) {
    struct mg_shown *s = shown();
    if (!ok) {
        s->gpu_gen = 0;
        return;
    }
    s->pid = (uint32_t)getpid();
    s->w = e->w, s->h = e->h, s->fmt = e->fmt;
    for (unsigned i = 0; i < MG_GPU_BUFS; i++) s->gpu_fd[i] = out_fd[i];
    s->gpu_stride = out_stride;
    s->gpu_mod = out_mod;
    s->gpu_gen = out_gen;
    s->live = 1;
    s->magic = MG_SHOWN_MAGIC;
    __atomic_store_n(&s->gpu_now, which, __ATOMIC_RELEASE);
    __atomic_store_n(&s->gpu_seq, ++out_seq, __ATOMIC_RELEASE);
}

/* The picture's pixels into MG_FB, raw texels in the target's own format. Only what differs from what is there is
 * written, in 64-pixel steps; c gets that rectangle (x0, y0, x1, y1). 0, or the reply's status. */
static int pixels(struct tex *e, unsigned x, unsigned y, unsigned w, unsigned h, int same, unsigned c[4], double *t2) {
    char why[300] = "";
    c[0] = c[1] = c[2] = c[3] = 0;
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
    c[0] = cx0, c[1] = cy0, c[2] = cx1, c[3] = cy1;
    return 0;
}

/* nothing new is drawn, and somebody has begun to look at the pixels */
static void pixels_idle(void) {
    unsigned c[4];
    double t;
    if (!fb_map || !shown()->behind || !out_n || !pixels_due()) return;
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
        __atomic_store_n(&shown()->behind, 1, __ATOMIC_RELEASE);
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
    const double t0 = now_ms();
    struct tex *e = tex_find(m->id);
    const int whole = m->dw && m->dh;
    const int fresh = e && (whole || (e->dx1 > e->dx0 && e->dy1 > e->dy0));
    settle(); /* the frame before this one is done: its buffers are free, and there is a place for this one */
    e = tex_find(m->id);
    const int on_gpu = fresh && out_copy(e);
    const int away = on_gpu && !pixels_due();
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
        client_caps &= MG_CAP_TEX_RELEASE | MG_CAP_COMPUTE;
        printf("client hello (texture release %s)\n", client_caps ? "enabled" : "disabled");
        memset(rep, 0, sizeof *rep);
        rep->draws = client_caps;
        reply = 1;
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
    int reset_pending = 0;
    for (;;) {
        struct mg_hdr h;
        struct pollfd more = {.fd = rfd, .events = POLLIN};
        while (fb_map && (shown()->behind || small_wanted()) && !reset_pending && poll(&more, 1, small_wanted() ? 12 : 50) == 0) {
            pipe_enter();
            pixels_idle();
            small();
            pipe_leave();
        }
        if (read_full(rfd, &h, sizeof h)) return 0;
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
        if (h.len && read_full(rfd, buf, h.len)) return 0;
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
