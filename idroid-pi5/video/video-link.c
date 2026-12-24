// SPDX-License-Identifier: GPL-3.0-or-later
// video-link: decodes macOS's HEVC video with the Raspberry Pi 5's own decoder.
//
//   video-link SOCKET      (ikernel looks for avc.sock beside macOS's root folder, and wants --hevc-decoder)
//
// ikernel puts its own decoder into the few macOS programs that play video (kernel/avc.cpp): the moving wallpaper and
// screen saver, QuickTime Player, Photos, Quick Look and Safari. Each session is one connection here. macOS sends the
// compressed pictures, and gets each one back in the surface it is drawn from.
//
// libavcodec drives the hardware (V4L2 stateless, rpi-hevc-dec). Its pictures lie in columns of 128 bytes, 10-bit ones as
// three samples in four bytes; they are brought into rows here, with NEON.
//
// Two things keep a player from ever waiting:
//  - Pictures come back in the order they are sent, one for one. macOS knows their times and sorts them itself; the
//    stream's own request to hold some back is taken out of its header (reorder()).
//  - A picture that cannot be decoded is answered with the one before.
#define _GNU_SOURCE
#include <arm_neon.h>
#include <errno.h>
#include <fcntl.h>
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_drm.h>
#include <linux/dma-buf.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define FOURCC(a, b, c, d) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)
#define FMT_NV12 FOURCC('N', 'V', '1', '2')
#define FMT_P030 FOURCC('P', '0', '3', '0')  // three 10-bit samples in 32 bits
enum { CAN_HEVC = 2, CAN_AERIAL = 4, CAN_SURFACES = 64, GREETING = 0x80 };
enum { MAX_SAMPLE = 4 << 20, MAX_SESSIONS = 3 };

static const char *g_drm;

static void say(const char *f, ...) {
    va_list a;
    va_start(a, f);
    flockfile(stderr);
    fputs("[video-link] ", stderr);
    vfprintf(stderr, f, a);
    fputc('\n', stderr);
    funlockfile(stderr);
    va_end(a);
}
static uint64_t us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_nsec / 1000;
}

// ---- pictures: columns to rows ----------------------------------------------------------------------------------------

struct tiled {  // one plane
    const uint8_t *p;
    size_t column;  // bytes from one column to the next
};

// 8 bits, as they are
static void rows8(uint8_t *to, size_t stride, struct tiled s, unsigned bytes, unsigned rows) {
    for (unsigned x = 0; x < bytes; x += 128, s.p += s.column) {
        const unsigned n = bytes - x < 128 ? bytes - x : 128;
        const uint8_t *f = s.p;
        uint8_t *t = to + x;
        for (unsigned y = 0; y < rows; y++, f += 128, t += stride) {
            if (n == 128) vst1q_u8_x4(t, vld1q_u8_x4(f)), vst1q_u8_x4(t + 64, vld1q_u8_x4(f + 64));
            else memcpy(t, f, n);
        }
    }
}

// 24 samples of 10 bits, a third in each of the three registers: samples 0 3 6 …, 1 4 7 … and 2 5 8 …
static inline uint16x8x3_t take(const uint8_t *f) {
    const uint32x4x2_t w = vld1q_u32_x2((const uint32_t *)f);
    const uint32x4_t m = vdupq_n_u32(0x3ff);
    uint16x8x3_t r;
    r.val[0] = vcombine_u16(vmovn_u32(vandq_u32(w.val[0], m)), vmovn_u32(vandq_u32(w.val[1], m)));
    r.val[1] = vcombine_u16(vmovn_u32(vandq_u32(vshrq_n_u32(w.val[0], 10), m)), vmovn_u32(vandq_u32(vshrq_n_u32(w.val[1], 10), m)));
    r.val[2] = vcombine_u16(vmovn_u32(vandq_u32(vshrq_n_u32(w.val[0], 20), m)), vmovn_u32(vandq_u32(vshrq_n_u32(w.val[1], 20), m)));
    return r;
}

// 10 bits into the upper bits of 16 (P010), or rounded to 8
static void rows10(uint8_t *to, size_t stride, struct tiled s, unsigned samples, unsigned rows, bool eight) {
    for (unsigned x = 0; x < samples; x += 96, s.p += s.column) {
        const unsigned n = samples - x < 96 ? samples - x : 96;
        const uint8_t *f = s.p;
        uint8_t *t = to + x * (eight ? 1 : 2);
        for (unsigned y = 0; y < rows; y++, f += 128, t += stride) {
            uint8_t part[192], *o = n == 96 ? t : part;
            for (unsigned i = 0; i < 4; i++) {
                uint16x8x3_t v = take(f + 32 * i);
                if (eight) {
                    uint8x8x3_t b;
                    for (int k = 0; k < 3; k++) b.val[k] = vqrshrn_n_u16(v.val[k], 2);
                    vst3_u8(o + 24 * i, b);
                } else {
                    for (int k = 0; k < 3; k++) v.val[k] = vshlq_n_u16(v.val[k], 6);
                    vst3q_u16((uint16_t *)o + 24 * i, v);
                }
            }
            if (o == part) memcpy(t, part, n * (eight ? 1 : 2));
        }
    }
}

// Three pixels to two in both directions, 10 bits to 8: 3840x2160 for a screen of 2560x1440. Each new pixel is 2/3 of its
// nearest and 1/3 of the one between. The rest of the division is spread over 2x2 pixels, so that a sky stays smooth.
static const uint16_t kSpread[2][8] = {{4, 22, 4, 22, 4, 22, 4, 22}, {31, 13, 31, 13, 31, 13, 31, 13}};
static inline uint8x8_t ninth(uint16x8_t v, unsigned y) {  // of 36 parts: 9 weights, 4 for the two bits less
    v = vaddq_u16(v, vld1q_u16(kSpread[y & 1]));
    const uint32x4_t lo = vmull_n_u16(vget_low_u16(v), 1820), hi = vmull_n_u16(vget_high_u16(v), 1820);
    return vqmovn_u16(vcombine_u16(vshrn_n_u32(lo, 16), vshrn_n_u32(hi, 16)));
}
static inline uint16x8_t near2(uint16x8_t a, uint16x8_t b) { return vaddq_u16(vaddq_u16(a, a), b); }

// 96 samples of three rows into 64 of two. pairs: Cb and Cr side by side, a pair is one pixel.
static inline void reduce96(uint8_t *t0, uint8_t *t1, const uint8_t *f, unsigned row, bool ten, bool pairs) {
    for (unsigned i = 0; i < 2; i++) {
        // 48 samples of each row
        uint16x8x3_t r[3][2];
        for (unsigned k = 0; k < 3; k++)
            for (unsigned h = 0; h < 2; h++) {
                if (ten) {
                    r[k][h] = take(f + k * 128 + 64 * i + 32 * h);
                } else {
                    const uint8x8x3_t b = vld3_u8(f + k * 128 + 48 * i + 24 * h);
                    for (int j = 0; j < 3; j++) r[k][h].val[j] = vshll_n_u8(b.val[j], 2);
                }
            }
        for (unsigned h = 0; h < 2; h++) {
            uint16x8_t up[3], down[3];
            for (int j = 0; j < 3; j++) {
                up[j] = near2(r[0][h].val[j], r[1][h].val[j]);
                down[j] = near2(r[2][h].val[j], r[1][h].val[j]);
            }
            for (unsigned v = 0; v < 2; v++) {
                const uint16x8_t *q = v ? down : up;
                uint8_t *t = (v ? t1 : t0) + 32 * i + 16 * h;
                if (!pairs) {
                    uint8x8x2_t o = {{ninth(near2(q[0], q[1]), row + v), ninth(near2(q[2], q[1]), row + v)}};
                    vst2_u8(t, o);
                } else {
                    // samples 0..5 are b0 r0 b1 r1 b2 r2: even places of the thirds hold 0 1 2, odd ones 3 4 5
                    const uint16x8_t b0 = vtrn1q_u16(q[0], q[0]), r0 = vtrn1q_u16(q[1], q[1]), b1 = vtrn1q_u16(q[2], q[2]);
                    const uint16x8_t r1 = vtrn2q_u16(q[0], q[0]), b2 = vtrn2q_u16(q[1], q[1]), r2 = vtrn2q_u16(q[2], q[2]);
                    const uint16x8_t p0 = vtrn1q_u16(b0, r0), p1 = vtrn1q_u16(b1, r1), p2 = vtrn1q_u16(b2, r2);
                    const uint8x8_t left = ninth(near2(p0, p1), row + v), right = ninth(near2(p2, p1), row + v);
                    const uint16x4x2_t o = {{vreinterpret_u16_u8(left), vreinterpret_u16_u8(right)}};
                    vst2_u16((uint16_t *)t, o);
                }
            }
        }
    }
}
static void reduce(uint8_t *to, size_t stride, struct tiled s, unsigned samples, unsigned rows, bool ten, bool pairs) {
    const unsigned step = ten ? 96 : 128;
    if (ten) {
        for (unsigned x = 0; x < samples; x += step, s.p += s.column)
            for (unsigned y = 0; y < rows / 3; y++)
                reduce96(to + 2 * y * stride + x / 3 * 2, to + (2 * y + 1) * stride + x / 3 * 2, s.p + 3 * y * 128, 2 * y, true, pairs);
        return;
    }
    // 8 bits: a column of 128 is no multiple of 3, so three rows are laid out first
    uint8_t line[3 * 4224] __attribute__((aligned(64)));
    for (unsigned y = 0; y < rows / 3; y++) {
        for (unsigned x = 0; x < samples; x += 128)
            for (unsigned k = 0; k < 3; k++) memcpy(line + k * 4224 + x, s.p + x / 128 * s.column + (3 * y + k) * 128, 128);
        for (unsigned x = 0; x < samples; x += 96) {
            uint8_t three[3 * 128];
            for (unsigned k = 0; k < 3; k++) memcpy(three + k * 128, line + k * 4224 + x, 96);
            reduce96(to + 2 * y * stride + x / 3 * 2, to + (2 * y + 1) * stride + x / 3 * 2, three, 2 * y, false, pairs);
        }
    }
}

// ---- the stream's header ----------------------------------------------------------------------------------------------

struct bits { uint8_t *b; size_t n, at; bool bad; };
static unsigned get(struct bits *s, unsigned n) {
    unsigned v = 0;
    while (n--) {
        if (s->at >= s->n * 8) { s->bad = true; return 0; }
        v = v << 1 | (s->b[s->at >> 3] >> (7 - (s->at & 7)) & 1);
        s->at++;
    }
    return v;
}
static unsigned ue(struct bits *s) {
    unsigned n = 0;
    while (!get(s, 1)) if (s->bad || ++n > 24) { s->bad = true; return 0; }
    return (1u << n) - 1 + get(s, n);
}
static void put(struct bits *s, unsigned v, unsigned n) {
    while (n--) {
        if (s->at >= s->n * 8) { s->bad = true; return; }
        const uint8_t m = (uint8_t)(0x80 >> (s->at & 7));
        if (v >> n & 1) s->b[s->at >> 3] |= m; else s->b[s->at >> 3] &= (uint8_t)~m;
        s->at++;
    }
}
static void put_ue(struct bits *s, unsigned v) {
    unsigned n = 0;
    while ((v + 1) >> (n + 1)) n++;
    put(s, 0, n);
    put(s, v + 1, n + 1);
}

// A sequence header (H.265 7.3.2.2) with "no picture is held back for a later one". Returns its new size, or 0 when it is
// not one for this decoder. depth: 8 or 10.
static size_t reorder(const uint8_t *nal, size_t n, uint8_t *to, size_t room, unsigned *depth) {
    if (n < 16 || n > 4096) return 0;
    uint8_t raw[4096], out[4160] = {0};
    size_t m = 0;
    for (size_t i = 2, z = 0; i < n; i++) {
        if (z >= 2 && nal[i] == 3) { z = 0; continue; }
        raw[m++] = nal[i];
        z = nal[i] ? 0 : z + 1;
    }
    struct bits s = {raw, m, 0, false}, o = {out, sizeof out, 0, false};
    get(&s, 4);
    const unsigned layers = get(&s, 3);
    get(&s, 1);
    if (layers > 6) return 0;
    s.at += 96;
    unsigned more = 0;
    for (unsigned i = 0; i < layers; i++) more += get(&s, 1) * 88, more += get(&s, 1) * 8;
    if (layers) s.at += 2 * (8 - layers) + more;
    ue(&s);
    if (ue(&s) != 1) return 0;  // 4:2:0 only
    ue(&s); ue(&s);
    if (get(&s, 1)) for (int i = 0; i < 4; i++) ue(&s);
    const unsigned luma = ue(&s), chroma = ue(&s);
    if (s.bad || luma != chroma || (luma && luma != 2)) return 0;
    *depth = 8 + luma;
    ue(&s);
    const unsigned each = get(&s, 1);
    const size_t head = s.at;
    unsigned hold[7] = {0};
    for (unsigned i = each ? 0 : layers; i <= layers; i++) hold[i] = ue(&s), ue(&s), ue(&s);
    if (s.bad) return 0;
    size_t last = m * 8;  // the end: the last bit that is 1
    while (last && !(raw[(last - 1) >> 3] >> (7 - ((last - 1) & 7)) & 1)) last--;
    const size_t tail = s.at;
    for (s.at = 0; s.at < head;) put(&o, get(&s, 1), 1);
    for (unsigned i = each ? 0 : layers; i <= layers; i++) put_ue(&o, hold[i]), put_ue(&o, 0), put_ue(&o, 0);
    for (s.at = tail; s.at < last;) put(&o, get(&s, 1), 1);
    if (o.bad || s.bad) return 0;
    size_t w = 0;
    if (room < 2) return 0;
    to[w++] = nal[0]; to[w++] = nal[1];
    for (size_t i = 0, z = 0; i < (o.at + 7) / 8; i++) {
        if (w + 2 > room) return 0;
        if (z >= 2 && out[i] <= 3) to[w++] = 3, z = 0;
        to[w++] = out[i];
        z = out[i] ? 0 : z + 1;
    }
    return w;
}

// ---- a session --------------------------------------------------------------------------------------------------------

struct session {
    int fd;
    const char *step;  // of the start, for the log
    bool aerial, surfaces;
    unsigned w, h, ow, oh, depth, bpp;  // ow, oh, bpp: what macOS gets
    AVCodecContext *av;
    AVPacket *pkt;
    AVFrame *frame, *shown;  // shown: the last good picture
    uint8_t *data, *ram;
    size_t ram_size;
    dev_t ram_dev;
    ino_t ram_ino;
    uint8_t *tight;
    uint64_t pictures, repeated, copy_us, decode_us;
};

static bool all_in(int fd, void *p, size_t n) {
    for (uint8_t *b = p; n;) {
        const ssize_t r = read(fd, b, n);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        b += r; n -= (size_t)r;
    }
    return true;
}
static bool all_out(int fd, const void *p, size_t n) {
    for (const uint8_t *b = p; n;) {
        const ssize_t r = send(fd, b, n, MSG_NOSIGNAL);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        b += r; n -= (size_t)r;
    }
    return true;
}
static bool in32(int fd, uint32_t *v) { return all_in(fd, v, 4) && (*v = __builtin_bswap32(*v), true); }
static bool out32(int fd, uint32_t v) { v = __builtin_bswap32(v); return all_out(fd, &v, 4); }

// the picture into rows at y and uv, tight
static bool copy_out(struct session *s, uint8_t *y, uint8_t *uv) {
    if (!s->shown->buf[0]) {  // nothing yet: black
        const size_t luma = (size_t)s->ow * s->oh;
        if (s->bpp == 2) {
            for (size_t i = 0; i < luma; i++) ((uint16_t *)y)[i] = 64 << 6;
            for (size_t i = 0; i < luma / 2; i++) ((uint16_t *)uv)[i] = 512 << 6;
        } else memset(y, 16, luma), memset(uv, 128, luma / 2);
        return true;
    }
    const AVDRMFrameDescriptor *d = (const AVDRMFrameDescriptor *)s->shown->data[0];
    if (s->shown->format != AV_PIX_FMT_DRM_PRIME || d->nb_layers != 1 || d->layers[0].nb_planes != 2) return false;
    const uint32_t fmt = d->layers[0].format;
    if (fmt != FMT_NV12 && fmt != FMT_P030) { say("pictures of another kind: %#x", fmt); return false; }
    const bool ten = fmt == FMT_P030;
    const size_t columns = (s->w + (ten ? 95 : 127)) / (ten ? 96 : 128), stride = (size_t)s->ow * s->bpp;
    // brightness and colour lie in one piece of memory or in two
    for (int k = 0; k < 2; k++) {
        const AVDRMPlaneDescriptor *pl = &d->layers[0].planes[k];
        if (pl->object_index < 0 || pl->object_index >= d->nb_objects) return false;
        const AVDRMObjectDescriptor *o = &d->objects[pl->object_index];
        const unsigned rows = k ? s->h / 2 : s->h;
        size_t lines = (size_t)(o->format_modifier >> 8 & 0xffffffffffffull);  // of one column
        if (!lines && pl->pitch > 0) lines = (size_t)pl->pitch;  // with two pieces of memory it stands here
        if (o->format_modifier >> 56 != 7 || !lines || (o->format_modifier & 0xff) != 4 || pl->offset < 0 || columns * 128 * lines > o->size ||
            (size_t)pl->offset + (size_t)rows * 128 > lines * 128) {
            say("a layout this program does not know: %#llx, size %zu, offset %td, pitch %td", (unsigned long long)o->format_modifier, (size_t)o->size, pl->offset, pl->pitch);
            return false;
        }
        const uint8_t *m = mmap(NULL, o->size, PROT_READ, MAP_SHARED, o->fd, 0);
        if (m == MAP_FAILED) return false;
        struct dma_buf_sync sync = {DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
        ioctl(o->fd, DMA_BUF_IOCTL_SYNC, &sync);
        const struct tiled t = {m + pl->offset, 128 * lines};
        uint8_t *to = k ? uv : y;
        if (s->ow != s->w) reduce(to, stride, t, s->w, rows, ten, k);
        else if (ten) rows10(to, stride, t, s->w, rows, s->bpp == 1);
        else rows8(to, stride, t, s->w, rows);
        sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
        ioctl(o->fd, DMA_BUF_IOCTL_SYNC, &sync);
        munmap((void *)m, o->size);
    }
    return true;
}

// macOS's surfaces: ikernel hands the memory over with every picture; it is mapped once
static uint8_t *surface(struct session *s, int fd, size_t start, size_t uv, size_t luma) {
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != getuid() || uv < luma || uv > luma + 65536 ||
        start + uv + luma / 2 > (size_t)st.st_size) return NULL;
    if (s->ram && (s->ram_dev != st.st_dev || s->ram_ino != st.st_ino || s->ram_size != (size_t)st.st_size)) return NULL;
    if (!s->ram) {
        void *p = mmap(NULL, (size_t)st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) return NULL;
        s->ram = p; s->ram_size = (size_t)st.st_size; s->ram_dev = st.st_dev; s->ram_ino = st.st_ino;
    }
    return s->ram + start;
}

static bool give(struct session *s, uint32_t tag) {
    const size_t luma = (size_t)s->ow * s->oh * s->bpp;
    if (!out32(s->fd, tag)) return false;
    s->pictures++;
    if (s->surfaces) {
        uint8_t mode;
        int fds[2] = {-1, -1};
        union { char b[CMSG_SPACE(sizeof fds)]; struct cmsghdr h; } c;
        struct iovec io = {&mode, 1};
        struct msghdr msg = {.msg_iov = &io, .msg_iovlen = 1, .msg_control = c.b, .msg_controllen = sizeof c.b};
        if (recvmsg(s->fd, &msg, MSG_CMSG_CLOEXEC) != 1) return false;
        for (struct cmsghdr *h = CMSG_FIRSTHDR(&msg); h; h = CMSG_NXTHDR(&msg, h))
            if (h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_RIGHTS && h->cmsg_len == CMSG_LEN(sizeof fds))
                memcpy(fds, CMSG_DATA(h), sizeof fds);
        if (mode == 2) return true;  // not wanted
        if (mode == 1) {
            uint32_t start, uv;
            uint8_t token;
            bool ok = fds[0] >= 0 && fds[1] >= 0 && in32(s->fd, &start) && in32(s->fd, &uv);
            uint8_t *to = ok ? surface(s, fds[1], start, uv, luma) : NULL;
            // The token is macOS's word that the memory is still this picture's; the pipe stays open while it is written.
            ok = to && read(fds[0], &token, 1) == 1;
            if (ok) {
                const uint64_t t = us();
                if (!copy_out(s, to, to + uv)) say("a picture could not be read");
                s->copy_us += us() - t;
            }
            if (fds[0] >= 0) close(fds[0]);
            if (fds[1] >= 0) close(fds[1]);
            return ok && out32(s->fd, 1);
        }
        if (mode != 0) return false;
    }
    if (!s->tight && !(s->tight = malloc(luma * 3 / 2))) return false;
    const uint64_t t = us();
    if (!copy_out(s, s->tight, s->tight + luma)) return false;
    s->copy_us += us() - t;
    return all_out(s->fd, s->tight, luma * 3 / 2);
}

static enum AVPixelFormat want_drm(AVCodecContext *c, const enum AVPixelFormat *f) {
    (void)c;
    for (; *f != AV_PIX_FMT_NONE; f++) if (*f == AV_PIX_FMT_DRM_PRIME) return *f;
    return AV_PIX_FMT_NONE;  // never on the CPU: macOS's own decoder does that as well
}

// everything the decoder has ready; true when picture `tag` was among it
static bool collect(struct session *s, uint32_t tag, bool *got) {
    *got = false;
    while (!avcodec_receive_frame(s->av, s->frame)) {
        const uint32_t t = (uint32_t)s->frame->pts;
        if (s->frame->decode_error_flags || !s->frame->buf[0]) { av_frame_unref(s->frame); continue; }
        av_frame_unref(s->shown);
        av_frame_move_ref(s->shown, s->frame);
        if (t == tag) *got = true;
    }
    return true;
}

static bool configure(struct session *s) {
    uint32_t magic, pw = 0, ph = 0;
    s->step = "first word";
    if (!in32(s->fd, &magic)) return false;
    if (magic == 0x49484130) {  // IHA0: the moving wallpaper asks first
        const uint8_t yes = 1;
        if (!all_out(s->fd, &yes, 1) || !in32(s->fd, &magic)) return false;
    }
    s->surfaces = magic >> 31;
    s->step = "size";
    magic &= 0x7fffffff;
    s->aerial = magic == 0x49485632;
    if (magic != 0x49485631 && !s->aerial) return false;
    if (!in32(s->fd, &s->w) || !in32(s->fd, &s->h) || !s->w || !s->h || (s->w | s->h) & 1 || s->w > 4096 || s->h > 4096) return false;
    if (s->aerial && (!in32(s->fd, &pw) || !in32(s->fd, &ph))) return false;
    s->step = "headers";
    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_HEVC);
    if (!codec || !(s->av = avcodec_alloc_context3(codec))) return false;
    uint8_t *head = av_mallocz(3 * 65536 + 64);
    if (!head) return false;
    size_t at = 0;
    s->av->extradata = head;
    for (unsigned i = 0; i < 3; i++) {  // VPS, SPS, PPS
        uint32_t n;
        static __thread uint8_t nal[65536];
        if (!in32(s->fd, &n) || n < 3 || n > 65535 || !all_in(s->fd, nal, n) || nal[0] != (32 + i) * 2) return false;
        memcpy(head + at, "\0\0\0\1", 4); at += 4;
        if (i == 1) {
            const size_t m = reorder(nal, n, head + at, 65536, &s->depth);
            if (!m) { say("a stream this decoder does not take"); return false; }
            at += m;
        } else memcpy(head + at, nal, n), at += n;
    }
    s->step = "decoder";
    s->av->extradata_size = (int)at;
    s->av->width = s->av->coded_width = (int)s->w;
    s->av->height = s->av->coded_height = (int)s->h;
    s->av->get_format = want_drm;
    s->av->thread_count = 1;  // the hardware does the work, and one thread hands each picture back at once
    s->av->flags |= AV_CODEC_FLAG_LOW_DELAY;
    s->av->extra_hw_frames = 4;
    if (av_hwdevice_ctx_create(&s->av->hw_device_ctx, AV_HWDEVICE_TYPE_DRM, g_drm, NULL, 0)) { say("no display device %s", g_drm); return false; }
    int rc = avcodec_open2(s->av, codec, NULL);
    if (rc) { say("the decoder does not open: %s", av_err2str(rc)); return false; }
    s->pkt = av_packet_alloc(); s->frame = av_frame_alloc(); s->shown = av_frame_alloc();
    s->data = malloc(MAX_SAMPLE + 8192 + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!s->pkt || !s->frame || !s->shown || !s->data) return false;
    s->ow = s->w; s->oh = s->h;
    s->bpp = s->depth == 10 && !s->aerial ? 2 : 1;
    if (s->aerial && s->w % 96 == 0 && s->h % 6 == 0 && pw && ph && s->w / 3 * 2 >= pw && s->h / 3 * 2 >= ph)
        s->ow = s->w / 3 * 2, s->oh = s->h / 3 * 2;
    say("HEVC %ux%u, %u bits%s -> %ux%u%s", s->w, s->h, s->depth, s->aerial ? ", wallpaper" : "", s->ow, s->oh, s->surfaces ? "" : ", by the socket");
    if (!out32(s->fd, s->bpp == 2 ? 10 : 0)) return false;
    // no limit on the layers of time: macOS leaves out by itself the ones it does not want
    return !s->aerial || (out32(s->fd, 7) && out32(s->fd, s->ow) && out32(s->fd, s->oh));
}

// one sample as macOS gives it, with headers in it changed as at the start
static size_t clean(struct session *s, size_t n) {
    static __thread uint8_t copy[8192];
    for (size_t i = 0; i + 5 < n;) {
        if (s->data[i] || s->data[i + 1] || s->data[i + 2] != 1) { i++; continue; }
        const size_t at = i + 3;
        const unsigned type = s->data[at] >> 1 & 63;
        if (type < 32) return n;  // the picture itself: no header follows
        size_t e = at;
        while (e + 3 < n && (s->data[e] || s->data[e + 1] || s->data[e + 2] > 1)) e++;
        if (e + 3 >= n) e = n;
        if (type == 33) {
            unsigned depth;
            const size_t m = reorder(s->data + at, e - at, copy, sizeof copy, &depth);
            if (m && n - (e - at) + m <= MAX_SAMPLE + 8192) {
                memmove(s->data + at + m, s->data + e, n - e);
                memcpy(s->data + at, copy, m);
                n = n - (e - at) + m;
                e = at + m;
            }
        }
        i = e;
    }
    return n;
}

static void *serve(void *arg) {
    struct session s = {.fd = (int)(intptr_t)arg};
    static int running;
    setpriority(PRIO_PROCESS, 0, -4);
    const uint8_t can = GREETING | (__atomic_add_fetch(&running, 1, __ATOMIC_SEQ_CST) <= MAX_SESSIONS ? CAN_HEVC | CAN_AERIAL | CAN_SURFACES : 0);
    s.step = "greeting";
    const bool ready = all_out(s.fd, &can, 1) && can != GREETING && configure(&s);
    if (!ready) say("a session did not start (%s): macOS decodes this one itself", can == GREETING ? "too many" : s.step);
    if (ready) {
        const uint64_t began = us();
        uint32_t n, tag, sent = 0;
        bool ok = true;
        while (ok && in32(s.fd, &n)) {
            if (!n) { out32(s.fd, 0); break; }  // every picture has been answered already
            if (n < 4 || n > MAX_SAMPLE || !in32(s.fd, &tag) || tag != ++sent || !all_in(s.fd, s.data, n)) break;
            const uint64_t t = us();
            const size_t m = clean(&s, n);
            memset(s.data + m, 0, AV_INPUT_BUFFER_PADDING_SIZE);
            s.pkt->data = s.data; s.pkt->size = (int)m; s.pkt->pts = tag;
            bool got = false;
            const int rc = avcodec_send_packet(s.av, s.pkt);
            collect(&s, tag, &got);
            s.decode_us += us() - t;
            if (!got && s.repeated++ < 3) say("picture %u: %s; the one before stays", tag, rc ? av_err2str(rc) : "not decoded");
            ok = give(&s, tag) && out32(s.fd, 0);
        }
        if (s.pictures) say("%llu pictures in %.1f s, %llu repeated, %.1f ms to decode and %.1f ms to copy each", (unsigned long long)s.pictures,
                            (double)(us() - began) / 1e6, (unsigned long long)s.repeated, (double)s.decode_us / 1e3 / (double)s.pictures, (double)s.copy_us / 1e3 / (double)s.pictures);
    }
    av_frame_free(&s.shown); av_frame_free(&s.frame); av_packet_free(&s.pkt);
    avcodec_free_context(&s.av);
    if (s.ram) munmap(s.ram, s.ram_size);
    free(s.data); free(s.tight);
    close(s.fd);
    __atomic_sub_fetch(&running, 1, __ATOMIC_SEQ_CST);
    return NULL;
}

int main(int argc, char **argv) {
    if (argc != 2) { fprintf(stderr, "video-link SOCKET\n"); return 2; }
    signal(SIGPIPE, SIG_IGN);
    av_log_set_level(getenv("VIDEO_LINK_LOG") ? AV_LOG_VERBOSE : AV_LOG_ERROR);
    g_drm = getenv("VIDEO_LINK_DRM") ? getenv("VIDEO_LINK_DRM") : "/dev/dri/renderD128";
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    if (strlen(argv[1]) >= sizeof a.sun_path) return 2;
    strcpy(a.sun_path, argv[1]);
    struct stat st;
    if (!lstat(argv[1], &st)) {
        if (!S_ISSOCK(st.st_mode)) { say("%s is there and is no socket", argv[1]); return 1; }
        unlink(argv[1]);
    }
    const int l = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (l < 0 || bind(l, (struct sockaddr *)&a, sizeof a) || chmod(argv[1], 0600) || listen(l, 4)) { perror("video-link"); return 1; }
    say("ready at %s", argv[1]);
    for (;;) {
        const int fd = accept4(l, NULL, NULL, SOCK_CLOEXEC);
        if (fd < 0) { if (errno == EINTR || errno == ECONNABORTED) continue; perror("accept"); return 1; }
        struct ucred peer;
        socklen_t n = sizeof peer;
        if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &n) || peer.uid != getuid()) {
            say("a connection from another user was closed");
            close(fd);
            continue;
        }
        // a player may pause for long, so reading has no limit; a reader that is gone must not hold a thread
        struct timeval w = {5, 0};
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &w, sizeof w);
        int big = 4 << 20;
        setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &big, sizeof big);
        pthread_t t;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&t, &at, serve, (void *)(intptr_t)fd)) close(fd);
    }
}
