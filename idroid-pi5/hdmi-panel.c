#define _GNU_SOURCE
#include <SDL2/SDL.h>
#include <SDL2/SDL_syswm.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>
#include <poll.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <sys/syscall.h>
#include <time.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include "malum_gpu_proto.h"
#include <unistd.h>

#define TAG_FRAME 0x42464449u
#define TAG_POWER 0x57504449u
#define TAG_KEY   0x594B4449u
#define TAG_WHEEL 0x52434449u
#define TAG_POINTER 0x54504449u
#define TAG_FRAMES 0x504E4449u

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_send_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_sock = -1;
static int g_running = 1;
static uint8_t *g_rgba = NULL;
static uint32_t g_w = 1280, g_h = 800;
static uint64_t g_seq = 0;

// In v3d mode malum_gpud leaves every picture in a shared file and says which part of it is new,
// so nothing has to be converted and sent whole over the panel link.
static uint8_t *g_fb = NULL;
static ino_t g_fb_ino = 0;
static uint32_t g_quiet = 0;  // what the panel link was last told: 2 no pictures, 0 pictures
static int g_quiet_sock = -1;

// The mouse pointer: macOS gives its picture and place apart from the desktop, and it is drawn on top here
#define TAG_CURSOR_ON 0x55434449u
#define TAG_CURSOR_IMAGE 0x42434449u
#define TAG_CURSOR_PLACE 0x50434449u
static uint8_t *g_cur = NULL;  // these under g_lock
static uint32_t g_cur_w = 0, g_cur_h = 0, g_cur_img = 0, g_cur_moves = 0;
static SDL_Rect g_cur_at;
static int g_cur_seen = 0, g_cur_pw = 0, g_cur_ph = 0;

static const struct mg_shown *shared(void) {
    static unsigned turn = 0;
    if (turn++ % 256 == 0) {  // malum_gpud makes the file again when macOS empties /private/tmp
        struct stat st;
        if (stat(MG_FB, &st) != 0 || st.st_size < (off_t)MG_FB_FILE || (g_fb && st.st_ino != g_fb_ino)) {
            if (g_fb) munmap(g_fb, MG_FB_FILE);
            g_fb = NULL;
        }
        if (!g_fb && stat(MG_FB, &st) == 0 && st.st_size >= (off_t)MG_FB_FILE) {
            int fd = open(MG_FB, O_RDWR);
            void *p = fd >= 0 ? mmap(NULL, MG_FB_FILE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
            if (fd >= 0) close(fd);
            if (p != MAP_FAILED) { g_fb = p; g_fb_ino = st.st_ino; }
        }
    }
    const struct mg_shown *s = g_fb ? (const struct mg_shown *)(g_fb + MG_FB_SIZE) : NULL;
    if (!s || s->magic != MG_SHOWN_MAGIC || !s->live || s->w > 4096 || s->h > MG_FB_ROWS) return NULL;
    static uint32_t checked = 0; static int alive = 0;
    if (checked != s->pid || turn % 256 == 0) { checked = s->pid; alive = kill((pid_t)s->pid, 0) == 0 || errno == EPERM; }
    return alive ? s : NULL;
}

// The frames as they lie on the GPU: malum_gpud's three buffers, drawn from in place.
static SDL_Texture *g_gtex[MG_GPU_BUFS];
static uint32_t g_ggen = 0, g_gpid = 0;

static void gpu_drop(void) {
    for (unsigned i = 0; i < MG_GPU_BUFS; i++) {
        if (g_gtex[i]) SDL_DestroyTexture(g_gtex[i]);
        g_gtex[i] = NULL;
    }
}

static SDL_Texture *gpu_texture(SDL_Renderer *ren, const struct mg_shown *s, int fd) {
    PFNEGLCREATEIMAGEKHRPROC create = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
    PFNEGLDESTROYIMAGEKHRPROC destroy = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC target =
        (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    EGLDisplay d = eglGetCurrentDisplay();
    if (!create || !destroy || !target || d == EGL_NO_DISPLAY) return NULL;
    const EGLint at[] = { EGL_WIDTH, (EGLint)s->w, EGL_HEIGHT, (EGLint)s->h,
        EGL_LINUX_DRM_FOURCC_EXT,
        s->gpu_mod ? 0x34324258 /* XB24: red first, as the copy leaves it */ : 0x34325258 /* XR24 */, EGL_DMA_BUF_PLANE0_FD_EXT, fd,
        EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0, EGL_DMA_BUF_PLANE0_PITCH_EXT, (EGLint)s->gpu_stride,
        EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, (EGLint)(s->gpu_mod & 0xffffffffu),
        EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, (EGLint)(s->gpu_mod >> 32), EGL_NONE };
    EGLImageKHR img = create(d, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, at);
    if (img == EGL_NO_IMAGE_KHR) { fprintf(stderr, "[hdmi-panel] shared buffer: EGL error %#x\n", eglGetError()); return NULL; }
    SDL_Texture *t = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STATIC, (int)s->w, (int)s->h);
    GLenum err = 1;
    if (t && SDL_GL_BindTexture(t, NULL, NULL) == 0) {
        while (glGetError() != GL_NO_ERROR) {}
        target(GL_TEXTURE_2D, (GLeglImageOES)img);
        err = glGetError();
        SDL_GL_UnbindTexture(t);
    }
    destroy(d, img);
    if (err != GL_NO_ERROR) {
        fprintf(stderr, "[hdmi-panel] shared buffer: GL error %#x\n", err);
        if (t) SDL_DestroyTexture(t);
        return NULL;
    }
    SDL_SetTextureBlendMode(t, SDL_BLENDMODE_NONE);
    return t;
}

// 1 when the frames can be drawn from malum_gpud's own buffers
static int gpu_ready(SDL_Renderer *ren, const struct mg_shown *s) {
    static int gles = -1;
    if (gles < 0) {
        SDL_RendererInfo ri;
        gles = SDL_GetRendererInfo(ren, &ri) == 0 && !strcmp(ri.name, "opengles2") && !getenv("HDMI_PANEL_COPY");
    }
    const uint32_t gen = s->gpu_gen;
    if (!gles || !gen) return 0;
    if (gen == g_ggen && s->pid == g_gpid) return g_gtex[0] != NULL;
    gpu_drop();
    g_ggen = gen; g_gpid = s->pid;
    int pfd = (int)syscall(SYS_pidfd_open, (pid_t)s->pid, 0), ok = pfd >= 0;
    for (unsigned i = 0; ok && i < MG_GPU_BUFS; i++) {
        int fd = (int)syscall(SYS_pidfd_getfd, pfd, i < 3 ? s->gpu_fd[i] : s->gpu_fd3, 0);
        ok = fd >= 0 && (g_gtex[i] = gpu_texture(ren, s, fd)) != NULL;
        if (fd >= 0) close(fd);
    }
    if (pfd >= 0) close(pfd);
    if (!ok) gpu_drop();
    fprintf(stderr, "[hdmi-panel] frames %s\n", ok ? "straight from the GPU" : "through memory");
    return ok;
}

// ---- the display hardware reads the frame by itself ----
// The Pi 5's display hardware (vc4) puts layers on the screen straight from memory: one is the frame malum_gpud left
// (gpu_mod 0), another the mouse pointer. The GPU is not asked at all; drawing both with it took 23% of its time.
// SDL has set the screen up and keeps doing keyboard and mouse; its own drawing stays as the way out.
static struct {
    int fd, state;  // state: 0 not tried, 1 ready, -1 not possible
    uint32_t crtc, w, h;
    struct plane { uint32_t id, fb, crtc, sx, sy, sw, sh, x, y, w, h; } pic, ptr;
    uint32_t gen, pid, fb[MG_GPU_BUFS];
    struct { uint32_t fb, handle; } cur[3];
    unsigned cur_at;
    uint32_t sdl_fb;  // SDL's own last picture, for the way back
    int pending, live;  // pending: a change is under way; live: this is what the screen shows
    unsigned next;
} k = { .fd = -1 };

static uint32_t prop(uint32_t obj, uint32_t type, const char *name, uint64_t *value) {
    uint32_t id = 0;
    drmModeObjectPropertiesPtr ps = drmModeObjectGetProperties(k.fd, obj, type);
    for (uint32_t i = 0; ps && i < ps->count_props && !id; i++) {
        drmModePropertyPtr p = drmModeGetProperty(k.fd, ps->props[i]);
        if (p && !strcmp(p->name, name)) { id = p->prop_id; if (value) *value = ps->prop_values[i]; }
        if (p) drmModeFreeProperty(p);
    }
    if (ps) drmModeFreeObjectProperties(ps);
    return id;
}

static int layer_find(int crtc_at, uint64_t want, struct plane *o) {
    drmModePlaneResPtr r = drmModeGetPlaneResources(k.fd);
    o->id = 0;
    for (uint32_t i = 0; r && i < r->count_planes && !o->id; i++) {
        drmModePlanePtr p = drmModeGetPlane(k.fd, r->planes[i]);
        uint64_t type = ~0ull;
        if (p && (p->possible_crtcs & (1u << crtc_at)) && prop(p->plane_id, DRM_MODE_OBJECT_PLANE, "type", &type) && type == want &&
            (!p->crtc_id || p->crtc_id == k.crtc)) o->id = p->plane_id;
        if (p) drmModeFreePlane(p);
    }
    if (r) drmModeFreePlaneResources(r);
    if (!o->id) return 0;
    const char *n[] = { "FB_ID", "CRTC_ID", "SRC_X", "SRC_Y", "SRC_W", "SRC_H", "CRTC_X", "CRTC_Y", "CRTC_W", "CRTC_H" };
    uint32_t *to[] = { &o->fb, &o->crtc, &o->sx, &o->sy, &o->sw, &o->sh, &o->x, &o->y, &o->w, &o->h };
    for (unsigned i = 0; i < 10; i++) if (!(*to[i] = prop(o->id, DRM_MODE_OBJECT_PLANE, n[i], NULL))) return 0;
    return 1;
}

static int scan_open(SDL_Window *win) {
    if (k.state) return k.state > 0;
    k.state = -1;
    SDL_SysWMinfo wm;
    SDL_VERSION(&wm.version);
    if (getenv("HDMI_PANEL_GPU") || !SDL_GetWindowWMInfo(win, &wm) || wm.subsystem != SDL_SYSWM_KMSDRM) return 0;
    k.fd = wm.info.kmsdrm.drm_fd;
    if (drmSetClientCap(k.fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) || drmSetClientCap(k.fd, DRM_CLIENT_CAP_ATOMIC, 1)) return 0;
    int at = -1;
    drmModeResPtr r = drmModeGetResources(k.fd);
    for (int i = 0; r && i < r->count_crtcs && at < 0; i++) {
        drmModeCrtcPtr c = drmModeGetCrtc(k.fd, r->crtcs[i]);
        if (c && c->mode_valid && c->buffer_id) { at = i; k.crtc = c->crtc_id; k.w = c->mode.hdisplay; k.h = c->mode.vdisplay; }
        if (c) drmModeFreeCrtc(c);
    }
    if (r) drmModeFreeResources(r);
    if (at < 0 || !layer_find(at, DRM_PLANE_TYPE_PRIMARY, &k.pic) || !layer_find(at, DRM_PLANE_TYPE_CURSOR, &k.ptr)) return 0;
    k.state = 1;
    return 1;
}

static uint32_t framebuffer(int fd, uint32_t w, uint32_t h, uint32_t pitch) {
    uint32_t handle = 0, fb = 0;
    if (drmPrimeFDToHandle(k.fd, fd, &handle)) return 0;
    uint32_t hs[4] = { handle }, ps[4] = { pitch }, os[4] = { 0 };
    if (drmModeAddFB2(k.fd, w, h, DRM_FORMAT_XRGB8888 /* blue first in memory */, hs, ps, os, &fb, 0)) fb = 0;
    drmCloseBufferHandle(k.fd, handle);  // the framebuffer keeps the memory
    return fb;
}

// 1 when the frames lie where the display hardware can read them
static int scan_ready(SDL_Window *win, const struct mg_shown *s) {
    const uint32_t gen = s->gpu_gen;
    if (!gen || s->gpu_mod || !scan_open(win)) return 0;
    if (gen == k.gen && s->pid == k.pid) return k.fb[0] != 0;
    uint32_t old[MG_GPU_BUFS];
    memcpy(old, k.fb, sizeof old);
    memset(k.fb, 0, sizeof k.fb);
    k.gen = gen; k.pid = s->pid;
    int pfd = (int)syscall(SYS_pidfd_open, (pid_t)s->pid, 0), ok = pfd >= 0;
    for (unsigned i = 0; ok && i < MG_GPU_BUFS; i++) {
        int fd = (int)syscall(SYS_pidfd_getfd, pfd, i < 3 ? s->gpu_fd[i] : s->gpu_fd3, 0);
        ok = fd >= 0 && (k.fb[i] = framebuffer(fd, s->w, s->h, s->gpu_stride)) != 0;
        if (fd >= 0) close(fd);
    }
    if (pfd >= 0) close(pfd);
    if (!ok) for (unsigned i = 0; i < MG_GPU_BUFS; i++) { if (k.fb[i]) drmModeRmFB(k.fd, k.fb[i]); k.fb[i] = 0; }
    if (!k.live) for (unsigned i = 0; i < MG_GPU_BUFS; i++) if (old[i]) drmModeRmFB(k.fd, old[i]);
    fprintf(stderr, "[hdmi-panel] frames %s\n", ok ? "read by the display hardware" : "not readable for the display hardware");
    return ok;
}

static void flipped(int fd, unsigned frame, unsigned sec, unsigned usec, void *data) {
    (void)fd; (void)frame; (void)sec; (void)usec;
    if (data == &k) k.pending = 0;
    else if (data) *(bool *)data = false;  // SDL's own last change: this is what its handler does
}
static void scan_events(int ms) {
    struct pollfd p = { k.fd, POLLIN, 0 };
    drmEventContext e = { .version = 2, .page_flip_handler = flipped };
    if (poll(&p, 1, ms) > 0) drmHandleEvent(k.fd, &e);
}

// the pointer's picture (RGBA, colours already multiplied by the opacity) into memory for its layer
static void scan_pointer(const uint8_t *px, uint32_t w, uint32_t h) {
    struct drm_mode_create_dumb d = { .width = w, .height = h, .bpp = 32 };
    struct drm_mode_map_dumb m = { 0 };
    const unsigned at = (k.cur_at + 1) % 3;
    if (drmIoctl(k.fd, DRM_IOCTL_MODE_CREATE_DUMB, &d)) return;
    m.handle = d.handle;
    uint8_t *to = drmIoctl(k.fd, DRM_IOCTL_MODE_MAP_DUMB, &m) ? MAP_FAILED : mmap(NULL, d.size, PROT_WRITE, MAP_SHARED, k.fd, (off_t)m.offset);
    uint32_t hs[4] = { d.handle }, ps[4] = { d.pitch }, os[4] = { 0 }, fb = 0;
    if (to != MAP_FAILED) {
        for (uint32_t y = 0; y < h; y++) memcpy(to + (size_t)y * d.pitch, px + (size_t)y * w * 4, (size_t)w * 4);
        munmap(to, d.size);
        if (drmModeAddFB2(k.fd, w, h, DRM_FORMAT_ABGR8888, hs, ps, os, &fb, 0)) fb = 0;
    }
    drmCloseBufferHandle(k.fd, d.handle);
    if (!fb) return;
    if (k.cur[at].fb) drmModeRmFB(k.fd, k.cur[at].fb);  // two pointers ago: no longer on the screen
    k.cur[at].fb = fb;
    k.cur_at = at;
}

static void layer(drmModeAtomicReq *q, const struct plane *p, uint32_t fb, uint32_t sw, uint32_t sh, SDL_Rect at) {
    drmModeAtomicAddProperty(q, p->id, p->fb, fb);
    drmModeAtomicAddProperty(q, p->id, p->crtc, fb ? k.crtc : 0);
    if (!fb) return;
    drmModeAtomicAddProperty(q, p->id, p->sx, 0);
    drmModeAtomicAddProperty(q, p->id, p->sy, 0);
    drmModeAtomicAddProperty(q, p->id, p->sw, (uint64_t)sw << 16);
    drmModeAtomicAddProperty(q, p->id, p->sh, (uint64_t)sh << 16);
    drmModeAtomicAddProperty(q, p->id, p->x, (uint64_t)(int64_t)at.x);
    drmModeAtomicAddProperty(q, p->id, p->y, (uint64_t)(int64_t)at.y);
    drmModeAtomicAddProperty(q, p->id, p->w, (uint64_t)at.w);
    drmModeAtomicAddProperty(q, p->id, p->h, (uint64_t)at.h);
}

// both layers from the next refresh of the screen on; 0 when the hardware would not
static int scan_show(struct mg_shown *s, SDL_Rect cat, uint32_t cw, uint32_t ch) {
    unsigned i;
    do {  // malum_gpud keeps away from scan_next once it is said, unless it had passed already
        i = __atomic_load_n(&s->gpu_now, __ATOMIC_SEQ_CST) % MG_GPU_BUFS;
        __atomic_store_n(&s->scan_next, i + 1, __ATOMIC_SEQ_CST);
    } while (i != __atomic_load_n(&s->gpu_now, __ATOMIC_SEQ_CST) % MG_GPU_BUFS);
    const SDL_Rect all = { 0, 0, (int)k.w, (int)k.h };
    drmModeAtomicReq *q = drmModeAtomicAlloc();
    if (!q) return 0;
    layer(q, &k.pic, k.fb[i], s->w, s->h, all);
    const int seen = cat.w > 0 && cat.h > 0 && k.cur[k.cur_at].fb && cat.x < all.w && cat.y < all.h && cat.x + cat.w > 0 && cat.y + cat.h > 0;
    layer(q, &k.ptr, seen ? k.cur[k.cur_at].fb : 0, cw, ch, cat);
    const int rc = drmModeAtomicCommit(k.fd, q, DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT, &k), why = errno;
    drmModeAtomicFree(q);
    if (rc && why == EBUSY) return 2;  // the change before is not done: again in a moment
    if (rc) {
        fprintf(stderr, "[hdmi-panel] display hardware: %s; the GPU draws the picture again\n", strerror(why));
        return 0;
    }
    k.pending = k.live = 1;
    k.next = i + 1;
    return 1;
}
static void scan_stop(void) {
    if (!k.live) return;
    for (unsigned i = 0; i < 50 && k.pending; i++) scan_events(2);
    drmModeAtomicReq *q = drmModeAtomicAlloc();
    if (q) {
        layer(q, &k.ptr, 0, 0, 0, (SDL_Rect){ 0 });
        // SDL changes pictures with a call that refuses another pixel format than the one shown (-22, for good, and the
        // screen kept macOS's last frame): so its own picture goes back first.
        if (k.sdl_fb) layer(q, &k.pic, k.sdl_fb, k.w, k.h, (SDL_Rect){ 0, 0, (int)k.w, (int)k.h });
        const int rc = drmModeAtomicCommit(k.fd, q, 0, NULL);
        drmModeAtomicFree(q);
        if (rc || !k.sdl_fb) {
            fprintf(stderr, "[hdmi-panel] the screen could not be given back; starting again\n");
            exit(1);  // systemd starts it anew
        }
    }
    k.live = 0;
}

// the pixels in the file are only written while somebody asks for them
static void want_pixels(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    __atomic_store_n(&((struct mg_shown *)(g_fb + MG_FB_SIZE))->want, (uint32_t)ts.tv_sec + 1, __ATOMIC_RELEASE);
}

static int recv_exact(int fd, void *buf, size_t n) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < n) {
        ssize_t r = recv(fd, p + got, n - got, 0);
        if (r <= 0) return -1;
        got += (size_t)r;
    }
    return 0;
}

static void send_all(const void *buf, size_t n) {
    pthread_mutex_lock(&g_send_lock);
    int fd = g_sock;
    if (fd >= 0) {
        const uint8_t *p = (const uint8_t *)buf;
        size_t sent = 0;
        while (sent < n) {
            ssize_t r = send(fd, p + sent, n - sent, MSG_NOSIGNAL);
            if (r <= 0) break;
            sent += (size_t)r;
        }
    }
    pthread_mutex_unlock(&g_send_lock);
}

// A real mouse: the buttons held now, and a relative move in panel pixels. Holding a
// button across moves is what macOS sees as a drag. Every packet must be 20 bytes.
static uint32_t g_buttons = 0;  // 1 left, 2 right, 4 middle

static void send_pointer(float dx, float dy) {
    struct __attribute__((packed)) {
        uint32_t tag, buttons, flags;
        float dx, dy;
    } pkt = { TAG_POINTER, g_buttons, 0, dx, dy };
    send_all(&pkt, sizeof(pkt));
}

static void send_key(uint32_t usage, uint32_t down) {
    uint32_t pkt[5] = { TAG_KEY, 0x07u, usage, down ? 1u : 0u, 0u };
    send_all(pkt, sizeof(pkt));
}

static void send_wheel(float dy) {
    struct __attribute__((packed)) {
        uint32_t tag;
        float dy, dx;
        uint32_t zero[2];
    } pkt = { TAG_WHEEL, dy, 0.0f, { 0, 0 } };
    send_all(&pkt, sizeof(pkt));
}

static void want_pictures(int want) {
    const uint32_t v = want ? 0 : 2;
    if (g_sock < 0 || (g_quiet == v && g_quiet_sock == g_sock)) return;
    uint32_t pkt[5] = { TAG_FRAMES, v, 0, 0, 0 };
    send_all(pkt, sizeof(pkt));
    g_quiet = v;
    g_quiet_sock = g_sock;
}

// Panel pixels per mouse count; HDMI_PANEL_MOUSE_SPEED overrides it.
static float g_speed = 0.7f;

static uint32_t button_bit(uint8_t b) {
    return b == SDL_BUTTON_LEFT ? 1u : b == SDL_BUTTON_RIGHT ? 2u : b == SDL_BUTTON_MIDDLE ? 4u : 0u;
}

static void handle_mouse(const SDL_Event *ev) {
    if (ev->type == SDL_MOUSEMOTION) {
        send_pointer(ev->motion.xrel * g_speed, ev->motion.yrel * g_speed);
    } else if (ev->type == SDL_MOUSEBUTTONDOWN || ev->type == SDL_MOUSEBUTTONUP) {
        uint32_t bit = button_bit(ev->button.button);
        if (!bit) return;
        if (ev->type == SDL_MOUSEBUTTONDOWN) g_buttons |= bit;
        else g_buttons &= ~bit;
        send_pointer(0.0f, 0.0f);
    } else if (ev->type == SDL_MOUSEWHEEL) {
        send_wheel((float)ev->wheel.y * 1.5f);
    }
}

static void *net_thread(void *arg) {
    int port = *(int *)arg;
    while (g_running) {
        int s = socket(AF_INET, SOCK_STREAM, 0);
        if (s < 0) { sleep(1); continue; }
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons((uint16_t)port);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        if (connect(s, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
            close(s);
            sleep(1);
            continue;
        }
        int one = 1;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        pthread_mutex_lock(&g_send_lock);
        g_sock = s;
        pthread_mutex_unlock(&g_send_lock);
        uint32_t cur[5] = { TAG_CURSOR_ON, 1, 0, 0, 0 };
        send_all(cur, sizeof(cur));

        uint8_t *tmp = NULL;
        size_t tmp_cap = 0;
        while (g_running) {
            uint32_t hdr[4];
            if (recv_exact(s, hdr, sizeof(hdr)) != 0) break;
            if (hdr[0] == TAG_FRAME) {
                uint32_t w = hdr[1], h = hdr[2];
                size_t sz = (size_t)w * (size_t)h * 4;
                if (sz == 0 || sz > 64 * 1024 * 1024) break;
                if (sz > tmp_cap) {
                    free(tmp);
                    tmp = (uint8_t *)malloc(sz);
                    if (!tmp) break;
                    tmp_cap = sz;
                }
                if (recv_exact(s, tmp, sz) != 0) break;
                pthread_mutex_lock(&g_lock);
                if (!g_rgba || g_w != w || g_h != h) {
                    free(g_rgba);
                    g_rgba = (uint8_t *)malloc(sz);
                    g_w = w; g_h = h;
                }
                if (g_rgba) {
                    memcpy(g_rgba, tmp, sz);
                    g_seq++;
                }
                pthread_mutex_unlock(&g_lock);
            } else if (hdr[0] == TAG_CURSOR_IMAGE) {
                const uint32_t w = hdr[1], h = hdr[2];
                if (!w || !h || w > 1024 || h > 1024) break;
                uint8_t *p = (uint8_t *)malloc((size_t)w * h * 4);
                if (!p) break;
                if (recv_exact(s, p, (size_t)w * h * 4) != 0) { free(p); break; }
                pthread_mutex_lock(&g_lock);
                free(g_cur);
                g_cur = p; g_cur_w = w; g_cur_h = h;
                g_cur_img++; g_cur_moves++;
                pthread_mutex_unlock(&g_lock);
            } else if (hdr[0] == TAG_CURSOR_PLACE) {
                pthread_mutex_lock(&g_lock);
                g_cur_seen = (hdr[3] >> 31) != 0;
                g_cur_at.x = (int16_t)(hdr[1] & 0xffff); g_cur_at.y = (int16_t)(hdr[1] >> 16);
                g_cur_at.w = (int)(hdr[2] & 0xffff); g_cur_at.h = (int)(hdr[2] >> 16);
                g_cur_pw = (int)(hdr[3] & 0xffff); g_cur_ph = (int)(hdr[3] >> 16 & 0x7fff);
                g_cur_moves++;
                pthread_mutex_unlock(&g_lock);
            } else if (hdr[0] == TAG_POWER) {
                // ignore power toggle
            }
        }
        free(tmp);
        pthread_mutex_lock(&g_send_lock);
        g_sock = -1;
        g_quiet_sock = -1;
        pthread_mutex_unlock(&g_send_lock);
        close(s);
        sleep(1);
    }
    return NULL;
}

// Which HDMI connectors have a screen, one bit each. SDL opens the first of them, whichever port it is.
static unsigned screens(void) {
    unsigned bits = 0, n = 0;
    glob_t g;
    if (glob("/sys/class/drm/card*-HDMI-A-*/status", 0, NULL, &g) == 0) {
        for (; n < g.gl_pathc && n < 32; n++) {
            char s[16] = "";
            FILE *f = fopen(g.gl_pathv[n], "r");
            if (!f) continue;
            if (fgets(s, sizeof s, f) && strncmp(s, "connected", 9) == 0) bits |= 1u << n;
            fclose(f);
        }
        globfree(&g);
    }
    return bits;
}

int main(int argc, char **argv) {
    int port = (argc > 1) ? atoi(argv[1]) : 27042;
    setenv("SDL_VIDEODRIVER", "kmsdrm", 0);
    const char *speed = getenv("HDMI_PANEL_MOUSE_SPEED");
    if (speed && atof(speed) > 0.0) g_speed = (float)atof(speed);

    // Wait until an HDMI monitor / DRM display is actually attached
    while (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) {
        fprintf(stderr, "[hdmi-panel] waiting for HDMI display (%s)...\n", SDL_GetError());
        sleep(5);
    }

    SDL_Window *win = SDL_CreateWindow("macOS 27",
        SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, 0, 0,
        SDL_WINDOW_FULLSCREEN_DESKTOP);
    if (!win) {
        fprintf(stderr, "[hdmi-panel] SDL_CreateWindow failed: %s\n", SDL_GetError());
        return 1;
    }
    SDL_SetHint(SDL_HINT_RENDER_DRIVER, "opengles2");
    SDL_Renderer *ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!ren) ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
    SDL_SetRelativeMouseMode(SDL_TRUE);
    SDL_ShowCursor(SDL_DISABLE);
    /* used in every frame: what it touches stays in memory (all but 5 of 66 MB had been swapped out) */
    if (mlockall(MCL_CURRENT | MCL_FUTURE | MCL_ONFAULT)) fprintf(stderr, "[hdmi-panel] staying in memory: %s\n", strerror(errno));

    const unsigned at_start = screens();
    unsigned moved = 0, turn = 0;
    pthread_t th;
    pthread_create(&th, NULL, net_thread, &port);

    SDL_Texture *tex = NULL;
    uint32_t tex_w = 0, tex_h = 0;
    uint64_t last_seq = 0;
    SDL_Texture *stex = NULL;  // the shared picture
    uint32_t stex_w = 0, stex_h = 0, sseq = 0;
    ino_t stex_ino = 0;
    int on_shared = 0;

    while (g_running) {
        // The cable went to the other port: end, and systemd starts this again on that one.
        if (++turn % 600 == 0) {
            unsigned now = screens();
            moved = now && at_start && !(now & (at_start & -at_start)) ? moved + 1 : 0;
            if (moved >= 2) break;
        }
        SDL_Event ev;
        float mx = 0, my = 0;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) {
                g_running = 0;
            } else if (ev.type == SDL_MOUSEMOTION) {
                mx += ev.motion.xrel * g_speed;  // one message for all the moves of a turn
                my += ev.motion.yrel * g_speed;
            } else if (ev.type == SDL_MOUSEBUTTONDOWN ||
                       ev.type == SDL_MOUSEBUTTONUP || ev.type == SDL_MOUSEWHEEL) {
                if (mx != 0 || my != 0) { send_pointer(mx, my); mx = my = 0; }
                handle_mouse(&ev);
            } else if (ev.type == SDL_KEYDOWN || ev.type == SDL_KEYUP) {
                SDL_Keymod mod = SDL_GetModState();
                if (ev.type == SDL_KEYDOWN && (mod & KMOD_CTRL) && (mod & KMOD_ALT) &&
                    ev.key.keysym.scancode == SDL_SCANCODE_Q) {
                    g_running = 0;
                    break;
                }
                uint32_t sc = (uint32_t)ev.key.keysym.scancode;
                if (sc > 0 && sc <= 0xE7) {
                    send_key(sc, ev.type == SDL_KEYDOWN ? 1u : 0u);
                }
            }
        }

        if (mx != 0 || my != 0) send_pointer(mx, my);

        const struct mg_shown *s = shared();
        want_pictures(!s);
        int draw = 0;
        SDL_Texture *gnow = NULL;
        static uint32_t gseq = 0;
        static int on_gpu = 0;
        static uint32_t kimg = 0, kmoves = 0, kw = 0, kh = 0, kseq = 0, ktick = 0;
        if (s && scan_ready(win, s)) {
            struct mg_shown *sw = (struct mg_shown *)s;
            if (!k.live) {  // SDL's last picture is through; which one it is, for the way back
                SDL_Delay(40); scan_events(0);
                drmModePlanePtr p = drmModeGetPlane(k.fd, k.pic.id);
                if (p) { k.sdl_fb = p->fb_id; drmModeFreePlane(p); }
            }
            const int was = k.pending;
            scan_events(k.pending ? 2 : 0);
            if (was && !k.pending) __atomic_store_n(&sw->scan_now, k.next, __ATOMIC_SEQ_CST);
            if (k.pending) continue;
            const uint32_t q = __atomic_load_n(&s->gpu_seq, __ATOMIC_ACQUIRE);
            SDL_Rect at = { 0, 0, 0, 0 };
            pthread_mutex_lock(&g_lock);
            const int moved_ptr = g_cur_moves != kmoves;
            if (g_cur && g_cur_img != kimg) { kimg = g_cur_img; kw = g_cur_w; kh = g_cur_h; scan_pointer(g_cur, kw, kh); }
            kmoves = g_cur_moves;
            if (g_cur_seen && g_cur_pw && g_cur_ph) {
                at.x = g_cur_at.x * (int)k.w / g_cur_pw; at.y = g_cur_at.y * (int)k.h / g_cur_ph;
                at.w = g_cur_at.w * (int)k.w / g_cur_pw; at.h = g_cur_at.h * (int)k.h / g_cur_ph;
            }
            pthread_mutex_unlock(&g_lock);
            if (k.live && q == kseq && !moved_ptr && ++ktick < 500) { SDL_Delay(2); continue; }
            ktick = 0;
            kseq = q;
            const int done = scan_show(sw, at, kw, kh);
            if (done == 2) { kseq = q - 1; SDL_Delay(1); }
            if (done) { on_gpu = on_shared = 0; continue; }
            k.state = -1;
        }
        scan_stop();
        if (s && gpu_ready(ren, s)) {
            const uint32_t q = __atomic_load_n(&s->gpu_seq, __ATOMIC_ACQUIRE);
            gnow = g_gtex[__atomic_load_n(&s->gpu_now, __ATOMIC_ACQUIRE) % MG_GPU_BUFS];
            draw = !on_gpu || q != gseq;
            gseq = q;
            on_gpu = 1;
            on_shared = 0;
        } else if (s) {
            on_gpu = 0;
            want_pixels();
            const uint32_t seq = __atomic_load_n(&s->seq, __ATOMIC_ACQUIRE);
            if (!stex || stex_w != s->w || stex_h != s->h || stex_ino != g_fb_ino) {
                if (stex) SDL_DestroyTexture(stex);
                stex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, (int)s->w, (int)s->h);
                SDL_SetTextureBlendMode(stex, SDL_BLENDMODE_NONE);
                stex_w = s->w; stex_h = s->h; stex_ino = g_fb_ino;
                on_shared = 0;
            }
            if (!on_shared || seq != sseq) {
                SDL_Rect box = { 0, 0, (int)s->w, (int)s->h };
                if (on_shared && seq - sseq < MG_SHOWN_RECTS / 2) {
                    int x1 = 0, y1 = 0;
                    box.x = (int)s->w; box.y = (int)s->h;
                    for (uint32_t n = sseq + 1; n != seq + 1; n++) {
                        int x = (int)s->r[n % MG_SHOWN_RECTS].x, y = (int)s->r[n % MG_SHOWN_RECTS].y;
                        int w = (int)s->r[n % MG_SHOWN_RECTS].w, h = (int)s->r[n % MG_SHOWN_RECTS].h;
                        if (!w || !h) continue;
                        if (x < box.x) box.x = x;
                        if (y < box.y) box.y = y;
                        if (x + w > x1) x1 = x + w;
                        if (y + h > y1) y1 = y + h;
                    }
                    box.w = x1 - box.x; box.h = y1 - box.y;
                }
                if (box.w > 0 && box.h > 0)
                    SDL_UpdateTexture(stex, &box, g_fb + (size_t)box.y * MG_FB_STRIDE + (size_t)box.x * 4, (int)MG_FB_STRIDE);
                draw = !on_shared || (box.w > 0 && box.h > 0);
                sseq = seq;
            }
            on_shared = 1;
        } else {
        if (on_shared || on_gpu) { on_shared = on_gpu = 0; last_seq = 0; }
        pthread_mutex_lock(&g_lock);
        if (g_rgba && g_seq != last_seq) {
            if (!tex || tex_w != g_w || tex_h != g_h) {
                if (tex) SDL_DestroyTexture(tex);
                tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STREAMING, (int)g_w, (int)g_h);
                tex_w = g_w; tex_h = g_h;
            }
            SDL_UpdateTexture(tex, NULL, g_rgba, (int)(g_w * 4));
            last_seq = g_seq;
            draw = 1;
        }
        pthread_mutex_unlock(&g_lock);
        }

        static SDL_Texture *ctex = NULL;
        static uint32_t cimg = 0, cmoves = 0;
        SDL_Rect cat = { 0, 0, 0, 0 };
        pthread_mutex_lock(&g_lock);
        if (g_cur && g_cur_img != cimg) {
            if (ctex) SDL_DestroyTexture(ctex);
            ctex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STATIC, (int)g_cur_w, (int)g_cur_h);
            // its colours are already multiplied by its opacity
            SDL_SetTextureBlendMode(ctex, SDL_ComposeCustomBlendMode(SDL_BLENDFACTOR_ONE, SDL_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
                SDL_BLENDOPERATION_ADD, SDL_BLENDFACTOR_ONE, SDL_BLENDFACTOR_ONE_MINUS_SRC_ALPHA, SDL_BLENDOPERATION_ADD));
            SDL_UpdateTexture(ctex, NULL, g_cur, (int)g_cur_w * 4);
            cimg = g_cur_img;
        }
        if (g_cur_moves != cmoves) { cmoves = g_cur_moves; draw = 1; }
        if (ctex && g_cur_seen && g_cur_pw && g_cur_ph) {
            int ow = g_cur_pw, oh = g_cur_ph;
            SDL_GetRendererOutputSize(ren, &ow, &oh);
            cat.x = g_cur_at.x * ow / g_cur_pw; cat.y = g_cur_at.y * oh / g_cur_ph;
            cat.w = g_cur_at.w * ow / g_cur_pw; cat.h = g_cur_at.h * oh / g_cur_ph;
        }
        pthread_mutex_unlock(&g_lock);

        static unsigned idle = 0;
        if (!draw && ++idle < 500) {  // nothing new: look again soon, and draw once a second all the same
            SDL_Delay(2);
            continue;
        }
        idle = 0;
        SDL_RenderClear(ren);
        SDL_Texture *now_tex = gnow ? gnow : on_shared ? stex : tex;
        if (now_tex) SDL_RenderCopy(ren, now_tex, NULL, NULL);
        if (cat.w > 0 && cat.h > 0) SDL_RenderCopy(ren, ctex, NULL, &cat);
        SDL_RenderPresent(ren);
    }

    if (tex) SDL_DestroyTexture(tex);
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
}
