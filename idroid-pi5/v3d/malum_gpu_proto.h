/*
 * Project Malum -- wire protocol between the WindowServer Metal plug-in (RavynV3DMetal, arm64e, freestanding) and the
 * GPU daemon (malum_gpud, arm64, Mesa v3d + the HakiOS/DarwinTV Metal-over-Gallium library).
 *
 * The plug-in sends rendering commands to one daemon. PRESENT replies with the damaged rectangle written
 * into MG_FB in the drawable's pixel format and at the shared row stride MG_FB_STRIDE. The plug-in copies it
 * back into the drawable.
 *
 * Everything is little-endian and naturally aligned; every payload begins with its struct, then the byte runs the
 * struct's *_len fields announce, in the order of the fields.
 * SPDX-License-Identifier: MIT
 */
#ifndef MALUM_GPU_PROTO_H
#define MALUM_GPU_PROTO_H
#include <stdint.h>

#define MG_SOCK                                                                                              \
    "/opt/idroid/root/private/tmp/malum-gpu.sock" /* unused: WindowServer's sandbox refuses unix-socket connects (EPERM) */
/* The transport: two FIFOs, which the sandbox treats as files. The daemon keeps MG_REQ open read-write (so a client's
 * non-blocking write open succeeds exactly when the daemon runs) and answers on MG_REP. Every client begins with MG_HELLO,
 * which resets the daemon's state. */
#define MG_REQ "/opt/idroid/root/private/tmp/malum-gpu.req"
#define MG_REP "/opt/idroid/root/private/tmp/malum-gpu.rep"
#define MG_FB "/opt/idroid/root/private/tmp/malum-gpu.fb"
#define MG_FB_STRIDE (4096u * 8u) /* bytes per row of the shared frame */
#define MG_FB_ROWS 2304u
#define MG_FB_SIZE ((size_t)MG_FB_STRIDE * MG_FB_ROWS)
/* After the shared frame, for the program that puts it on the HDMI screen: which part of it changed, and when */
#define MG_SHOWN_MAGIC 0x4e574853u /* 'SHWN' */
#define MG_SHOWN_RECTS 32u
struct mg_shown {
    uint32_t magic, live, pid; /* live: the frame is what macOS shows now */
    uint32_t w, h, fmt;
    uint32_t seq; /* the last frame's number; its rectangle is r[seq % MG_SHOWN_RECTS] */
    uint32_t pad;
    struct {
        uint32_t seq, x, y, w, h;
    } r[MG_SHOWN_RECTS];
    /* The frame as it lies on the GPU: MG_GPU_BUFS shared buffers (dmabuf descriptors of process pid) used in turn.
     * A reader that draws from them needs no pixels in this file, and those cost 20 ms a frame: they are only written
     * while somebody has set want (CLOCK_MONOTONIC, seconds) within the last MG_WANT_SECONDS. */
    uint32_t want, behind; /* behind: the pixels in the file are older than the frame shown */
    uint32_t gpu_gen;      /* another number when the buffers are other ones; 0: none */
    int32_t gpu_fd[3];
    uint32_t gpu_stride, gpu_now, gpu_seq;
    uint64_t gpu_mod;
    /* A small copy of the frame for the web panel's quick mode, made by the GPU while want_small is recent (as want):
     * MG_SMALL_W pixels wide, BGRX rows without gaps, in two places after this page used in turn. */
    uint32_t want_small, small_w, small_h;
    uint32_t small_seq; /* the gpu_seq it was made from; its place is small_now */
    uint32_t small_now;
    /* gpu_mod 0: the buffers are rows without tiling in memory the display hardware can read, and the HDMI program
     * puts them on the screen as they are, without the GPU. The two numbers are the buffer (1 and up) that is on the
     * screen and the one that will be next: neither may be drawn into. 0: none. */
    uint32_t scan_now, scan_next;
    int32_t gpu_fd3; /* the fourth buffer; the first three are gpu_fd */
};
#define MG_SMALL_W 1280u
#define MG_SMALL_BYTES ((size_t)MG_SMALL_W * MG_SMALL_W * 4u)
#define MG_GPU_BUFS 4u /* shown, next to be shown, the newest, and one to draw into */
#define MG_WANT_SECONDS 2u
#define MG_FB_FILE (MG_FB_SIZE + 4096u + 2 * MG_SMALL_BYTES)
#define MG_MAGIC 0x4d475055u /* 'MGPU' */

enum {
    MG_HELLO = 1, /* empty for legacy clients or uint32_t feature mask; accepted bits in mg_reply.draws */
    MG_PASS = 2,  /* a render pass begins on a target */
    MG_TEX = 3,   /* texture contents (new or changed) */
    MG_DRAW = 4,
    MG_PRESENT = 5, /* finish the queued work, answer with the damage rectangle */
    MG_REPLY = 6,
    MG_COMPUTE = 8,      /* struct mg_compute, then the bytes of each buffer; no reply */
    MG_COMPUTE_INFO = 9, /* char[96] kernel name; reply: status 0 when it can run, draws = mask of written textures */
    MG_NEEDS = 11,       /* char[160] pipeline label, uint32_t format of its target; reply: status 0 and in x, y, w, h 4 bits for
                          * each of the 16 vertex and 16 fragment buffer slots: 0 not read, n: read as far as 8 << n bytes,
                          * 15: anywhere. Without it every bound buffer went over with 4 KB, 17 KB a draw. */
    MG_COPY = 10,        /* struct mg_copy: texture to texture on the GPU */
    MG_TEX_RELEASE = 7, /* uint64_t texture ID, when MG_CAP_TEX_RELEASE was accepted */
};

#define MG_CAP_TEX_RELEASE (1u << 0)
#define MG_CAP_COMPUTE (1u << 1)
#define MG_CAP_NEEDS (1u << 2)

/* A sampler in 8 bytes, lowest first: 1 when set, address s, t, r, min, mag, mip filter, normalized (Metal's numbers). */

struct mg_hdr {
    uint32_t magic, type, len, seq;
};

struct mg_pass {
    uint64_t id;
    uint32_t w, h, fmt, pitch;
    uint32_t load; /* MTLLoadAction: 0 dont care, 1 load, 2 clear */
    float clear[4];
    uint32_t
        init_len; /* bytes of initial contents that follow: only when the daemon has no such target and load == 1 */
    uint32_t pad;
};

struct mg_tex {
    uint64_t id;
    uint32_t w, h, fmt, pitch;
    uint32_t sw; /* MTLTextureSwizzleChannels, 0 for none */
    uint32_t len;
    uint32_t pad;
};

struct mg_draw {
    char label[160];
    uint32_t prim, start, count, indexed, itype, inst;
    int32_t base_vertex;
    uint32_t has_vp, has_sc;
    float vp[6];
    uint32_t sc[4];
    uint32_t vb_len[16], fb_len[16]; /* bytes of each bound buffer, from its bound offset; 0: nothing bound */
    uint32_t ft_kind[32]; /* 0 none, 1 a render target the daemon has, 2 a texture sent with MG_TEX */
    uint64_t ft_id[32];
    uint64_t rt_id; /* the render target the draw is for */
    uint64_t fs_samp[16];
    uint32_t ib_len;
    uint32_t pad;
};

struct mg_compute {
    char name[96];
    uint32_t grid[3], tg[3];
    uint32_t threads[3]; /* zeros: whole groups */
    uint32_t tgmem;
    uint32_t buf_len[16];
    uint32_t tex_w[16], tex_h[16], tex_fmt[16]; /* w == 0: nothing bound */
    uint64_t tex_id[16];
    uint64_t samp[16];
};

struct mg_copy {
    uint64_t src, dst;
    uint32_t sx, sy, w, h, dx, dy;
};

struct mg_present {
    uint64_t id;
    uint32_t w, h;         /* of the target */
    uint32_t x, y, dw, dh; /* rectangle wanted; dw == 0: all of it */
};

struct mg_reply {
    uint32_t status;     /* 0 ok */
    uint32_t x, y, w, h; /* what was written to MG_FB */
    uint32_t draws, drawn, refused;
};

#endif
