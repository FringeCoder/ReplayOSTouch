// dsi-mirror: mirror the HDMI picture of a Raspberry Pi 5 onto a DSI touchscreen.
// Reads the planes shown on the HDMI (vc4) device and draws a scaled, rotated copy on the
// DSI (drm-rp1-dsi) device. It never changes anything on the HDMI device: no mode set,
// no master, no plane updates. Part of ReplayOSTouch.
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <poll.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <drm/drm_fourcc.h>
#include <linux/dma-buf.h>

#define MAXP 128
static volatile sig_atomic_t stop_req = 0;
static void on_sig(int s) { (void)s; stop_req = 1; }

static int xioctl(int fd, unsigned long req, void *arg) {
    int r;
    do r = ioctl(fd, req, arg); while (r == -1 && (errno == EINTR || errno == EAGAIN));
    return r;
}

/* ---------- options ---------- */
static const char *src_path = NULL, *dst_path = NULL;
static char src_buf[32], dst_buf[32];

/* find /dev/dri/cardN whose kernel driver name equals want */
static int find_card(const char *want, char *out, size_t outlen) {
    for (int i = 0; i < 16; i++) {
        char path[32]; snprintf(path, sizeof path, "/dev/dri/card%d", i);
        int fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;
        char name[64] = {0};
        struct drm_version v = { .name = name, .name_len = sizeof name - 1 };
        int ok = ioctl(fd, DRM_IOCTL_VERSION, &v) == 0;
        close(fd);
        if (!ok) continue;
        name[v.name_len < sizeof name ? v.name_len : sizeof name - 1] = 0;
        if (!strcmp(name, want)) { snprintf(out, outlen, "%s", path); return 0; }
    }
    return -1;
}
static int rot = 90, fps = 60, aspect_n = 4, aspect_d = 3, verbose = 0;

/* ---------- source fb cache ---------- */
typedef struct { uint32_t fb_id, handle, fmt, w, h, pitch, offset; int dmafd; uint8_t *map; size_t maplen; int used; unsigned age; } fbent;
static fbent cache[16];
static unsigned tick = 0;

static void fb_release(int sfd, fbent *e) {
    if (e->map) munmap(e->map, e->maplen);
    if (e->dmafd >= 0) close(e->dmafd);
    if (e->handle) { struct drm_gem_close gc = { .handle = e->handle }; xioctl(sfd, DRM_IOCTL_GEM_CLOSE, &gc); }
    memset(e, 0, sizeof *e); e->dmafd = -1;
}

static fbent *fb_get(int sfd, uint32_t fb_id) {
    fbent *slot = NULL;
    for (int i = 0; i < 16; i++) if (cache[i].used && cache[i].fb_id == fb_id) { cache[i].age = tick; return &cache[i]; }
    for (int i = 0; i < 16; i++) if (!cache[i].used) { slot = &cache[i]; break; }
    if (!slot) { slot = &cache[0]; for (int i = 1; i < 16; i++) if (cache[i].age < slot->age) slot = &cache[i]; fb_release(sfd, slot); }
    memset(slot, 0, sizeof *slot); slot->dmafd = -1;
    struct drm_mode_fb_cmd2 f = { .fb_id = fb_id };
    if (xioctl(sfd, DRM_IOCTL_MODE_GETFB2, &f) || !f.handles[0]) { if (verbose) perror("GETFB2"); return NULL; }
    slot->handle = f.handles[0];
    for (int i = 1; i < 4; i++) if (f.handles[i] && f.handles[i] != f.handles[0]) { struct drm_gem_close gc = { .handle = f.handles[i] }; xioctl(sfd, DRM_IOCTL_GEM_CLOSE, &gc); }
    if ((f.flags & DRM_MODE_FB_MODIFIERS) && f.modifier[0] != DRM_FORMAT_MOD_LINEAR) {
        if (verbose) fprintf(stderr, "fb %u: non-linear modifier 0x%llx, skipped\n", fb_id, (unsigned long long)f.modifier[0]);
        fb_release(sfd, slot); return NULL;
    }
    slot->fmt = f.pixel_format; slot->w = f.width; slot->h = f.height; slot->pitch = f.pitches[0]; slot->offset = f.offsets[0];
    slot->maplen = (size_t)f.offsets[0] + (size_t)f.pitches[0] * f.height;
    struct drm_prime_handle ph = { .handle = slot->handle, .flags = DRM_CLOEXEC };
    if (xioctl(sfd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &ph) == 0) {
        slot->dmafd = ph.fd;
        void *p = mmap(NULL, slot->maplen, PROT_READ, MAP_SHARED, ph.fd, 0);
        if (p != MAP_FAILED) slot->map = p;
    }
    if (!slot->map) { // fallback: dumb map on source fd (read-only use)
        struct drm_mode_map_dumb md = { .handle = slot->handle };
        if (xioctl(sfd, DRM_IOCTL_MODE_MAP_DUMB, &md) == 0) {
            void *p = mmap(NULL, slot->maplen, PROT_READ, MAP_SHARED, sfd, md.offset);
            if (p != MAP_FAILED) slot->map = p;
        }
    }
    if (!slot->map) { if (verbose) fprintf(stderr, "fb %u: cannot map\n", fb_id); fb_release(sfd, slot); return NULL; }
    slot->fb_id = fb_id; slot->used = 1; slot->age = tick;
    if (verbose) fprintf(stderr, "mapped fb %u %ux%u fmt %.4s pitch %u\n", fb_id, f.width, f.height, (char *)&f.pixel_format, f.pitches[0]);
    return slot;
}

/* ---------- source plane state ---------- */
typedef struct { uint32_t id; uint32_t p_type, p_zpos, p_crtc_x, p_crtc_y, p_crtc_w, p_crtc_h, p_src_x, p_src_y, p_src_w, p_src_h; } planeinfo;
static planeinfo planes[MAXP]; static int nplanes = 0;

typedef struct { fbent *fb; int64_t cx, cy, cw, ch; uint32_t sx, sy, sw, sh; int64_t z; } active_t;

static int get_props(int fd, uint32_t obj, uint32_t type, uint32_t *ids, uint64_t *vals, int max) {
    struct drm_mode_obj_get_properties op = { .obj_id = obj, .obj_type = type };
    if (xioctl(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &op)) return -1;
    if (op.count_props > (uint32_t)max) op.count_props = max;
    op.props_ptr = (uintptr_t)ids; op.prop_values_ptr = (uintptr_t)vals;
    uint32_t asked = op.count_props;
    if (xioctl(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &op)) return -1;
    return op.count_props < asked ? (int)op.count_props : (int)asked;
}

static void plane_init(int sfd) {
    struct drm_mode_get_plane_res pr = {0}; uint32_t ids[MAXP];
    xioctl(sfd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pr);
    if (pr.count_planes > MAXP) pr.count_planes = MAXP;
    pr.plane_id_ptr = (uintptr_t)ids;
    if (xioctl(sfd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pr)) { perror("GETPLANERESOURCES"); exit(1); }
    nplanes = pr.count_planes > MAXP ? MAXP : (int)pr.count_planes;
    if (verbose) fprintf(stderr, "source has %u planes\n", pr.count_planes);
    for (int i = 0; i < nplanes; i++) {
        planeinfo *p = &planes[i]; memset(p, 0, sizeof *p); p->id = ids[i];
        uint32_t pid[64]; uint64_t pv[64];
        int n = get_props(sfd, p->id, DRM_MODE_OBJECT_PLANE, pid, pv, 64);
        for (int k = 0; k < n; k++) {
            struct drm_mode_get_property gp = { .prop_id = pid[k] };
            if (xioctl(sfd, DRM_IOCTL_MODE_GETPROPERTY, &gp)) continue;
            const char *nm = gp.name;
#define M(s, f) if (!strcmp(nm, s)) p->f = pid[k];
            M("type", p_type) M("zpos", p_zpos) M("CRTC_X", p_crtc_x) M("CRTC_Y", p_crtc_y) M("CRTC_W", p_crtc_w) M("CRTC_H", p_crtc_h)
            M("SRC_X", p_src_x) M("SRC_Y", p_src_y) M("SRC_W", p_src_w) M("SRC_H", p_src_h)
#undef M
        }
    }
}

static uint64_t pv_lookup(uint32_t want, uint32_t *ids, uint64_t *vals, int n, uint64_t def) {
    if (!want) return def;
    for (int i = 0; i < n; i++) if (ids[i] == want) return vals[i];
    return def;
}

/* returns number of active planes for the chosen crtc; fills mode size */
static int collect(int sfd, active_t *act, uint32_t *crtc_sel, int *mw, int *mh) {
    int na = 0; uint32_t crtc = *crtc_sel;
    for (int i = 0; i < nplanes; i++) {
        struct drm_mode_get_plane gp = { .plane_id = planes[i].id };
        if (xioctl(sfd, DRM_IOCTL_MODE_GETPLANE, &gp) || !gp.fb_id || !gp.crtc_id) continue;
        if (!crtc) crtc = gp.crtc_id;
        if (gp.crtc_id != crtc) continue;
        uint32_t pid[64]; uint64_t pv[64];
        int n = get_props(sfd, planes[i].id, DRM_MODE_OBJECT_PLANE, pid, pv, 64);
        if (n < 0) continue;
        fbent *fb = fb_get(sfd, gp.fb_id);
        if (!fb) continue;
        active_t *a = &act[na];
        a->fb = fb;
        a->cx = (int32_t)pv_lookup(planes[i].p_crtc_x, pid, pv, n, 0);
        a->cy = (int32_t)pv_lookup(planes[i].p_crtc_y, pid, pv, n, 0);
        a->cw = pv_lookup(planes[i].p_crtc_w, pid, pv, n, fb->w);
        a->ch = pv_lookup(planes[i].p_crtc_h, pid, pv, n, fb->h);
        a->sx = pv_lookup(planes[i].p_src_x, pid, pv, n, 0) >> 16;
        a->sy = pv_lookup(planes[i].p_src_y, pid, pv, n, 0) >> 16;
        a->sw = pv_lookup(planes[i].p_src_w, pid, pv, n, (uint64_t)fb->w << 16) >> 16;
        a->sh = pv_lookup(planes[i].p_src_h, pid, pv, n, (uint64_t)fb->h << 16) >> 16;
        uint64_t type = pv_lookup(planes[i].p_type, pid, pv, n, 0);
        int64_t zp = (int64_t)pv_lookup(planes[i].p_zpos, pid, pv, n, 0);
        a->z = (type == 1 ? 0 : type == 2 ? 2000000 : 1000000) + zp; // primary < overlay < cursor
        if (a->sw == 0 || a->sh == 0 || a->cw <= 0 || a->ch <= 0) continue;
        if ((uint64_t)a->sx + a->sw > fb->w || (uint64_t)a->sy + a->sh > fb->h) continue;
        na++;
        if (na >= MAXP) break;
    }
    if (!crtc) return 0;
    *crtc_sel = crtc;
    struct drm_mode_crtc gc = { .crtc_id = crtc };
    if (xioctl(sfd, DRM_IOCTL_MODE_GETCRTC, &gc) || !gc.mode_valid) return 0;
    *mw = gc.mode.hdisplay; *mh = gc.mode.vdisplay;
    // sort by z ascending
    for (int i = 1; i < na; i++) { active_t t = act[i]; int j = i - 1; while (j >= 0 && act[j].z > t.z) { act[j + 1] = act[j]; j--; } act[j + 1] = t; }
    return na;
}

static inline uint32_t px_conv(const uint8_t *p, uint32_t fmt, int *alpha) {
    uint32_t v;
    switch (fmt) {
    case DRM_FORMAT_XRGB8888: *alpha = 255; return *(const uint32_t *)p & 0xffffff;
    case DRM_FORMAT_ARGB8888: v = *(const uint32_t *)p; *alpha = v >> 24; return v & 0xffffff;
    case DRM_FORMAT_XBGR8888: case DRM_FORMAT_ABGR8888:
        v = *(const uint32_t *)p; *alpha = fmt == DRM_FORMAT_ABGR8888 ? (int)(v >> 24) : 255;
        return ((v & 0xff) << 16) | (v & 0xff00) | ((v >> 16) & 0xff);
    case DRM_FORMAT_RGB565: {
        uint16_t s = *(const uint16_t *)p; *alpha = 255;
        uint32_t r = (s >> 11) & 31, g = (s >> 5) & 63, b = s & 31;
        return ((r << 3 | r >> 2) << 16) | ((g << 2 | g >> 4) << 8) | (b << 3 | b >> 2);
    }
    default: *alpha = 0; return 0;
    }
}
static int fmt_bpp(uint32_t fmt) {
    switch (fmt) { case DRM_FORMAT_XRGB8888: case DRM_FORMAT_ARGB8888: case DRM_FORMAT_XBGR8888: case DRM_FORMAT_ABGR8888: return 4; case DRM_FORMAT_RGB565: return 2; default: return 0; }
}

/* ---------- destination ---------- */
typedef struct { uint32_t handle, fb, pitch; uint8_t *map; size_t size; } dbuf;

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        if (!strncmp(argv[i], "--src=", 6)) src_path = argv[i] + 6;
        else if (!strncmp(argv[i], "--dst=", 6)) dst_path = argv[i] + 6;
        else if (!strncmp(argv[i], "--rotate=", 9)) rot = atoi(argv[i] + 9);
        else if (!strncmp(argv[i], "--fps=", 6)) fps = atoi(argv[i] + 6);
        else if (!strncmp(argv[i], "--aspect=", 9)) {
            const char *a = argv[i] + 9;
            if (!strcmp(a, "stretch")) aspect_n = 0, aspect_d = 0;
            else if (!strcmp(a, "source")) aspect_n = -1, aspect_d = -1;
            else if (sscanf(a, "%d:%d", &aspect_n, &aspect_d) != 2) { fprintf(stderr, "bad aspect\n"); return 2; }
        } else if (!strcmp(argv[i], "-v")) verbose = 1;
        else { fprintf(stderr, "usage: %s [--src=/dev/dri/cardN] [--dst=/dev/dri/cardN] [--rotate=0|90|180|270] [--fps=N] [--aspect=4:3|stretch|source] [-v]\n", argv[0]); return 2; }
    }
    if (rot != 0 && rot != 90 && rot != 180 && rot != 270) { fprintf(stderr, "bad rotate\n"); return 2; }
    if (fps < 1) fps = 1;
    if (!src_path) {
        if (find_card("vc4", src_buf, sizeof src_buf)) { fprintf(stderr, "dsi-mirror: no HDMI (vc4) display device found\n"); return 1; }
        src_path = src_buf;
    }
    if (!dst_path) {
        if (find_card("drm-rp1-dsi", dst_buf, sizeof dst_buf)) { fprintf(stderr, "dsi-mirror: no DSI display device found (is the display overlay enabled in config.user.txt?)\n"); return 1; }
        dst_path = dst_buf;
    }
    signal(SIGTERM, on_sig); signal(SIGINT, on_sig);
    for (int i = 0; i < 16; i++) cache[i].dmafd = -1;

    int sfd = open(src_path, O_RDWR | O_CLOEXEC);
    if (sfd < 0) { perror(src_path); return 1; }
    { struct drm_set_client_cap cc = { .capability = DRM_CLIENT_CAP_UNIVERSAL_PLANES, .value = 1 }; xioctl(sfd, DRM_IOCTL_SET_CLIENT_CAP, &cc); }
    // make sure we never hold master on the source device
    xioctl(sfd, DRM_IOCTL_DROP_MASTER, NULL);
    plane_init(sfd);

    int dfd = open(dst_path, O_RDWR | O_CLOEXEC);
    if (dfd < 0) { perror(dst_path); return 1; }
    if (xioctl(dfd, DRM_IOCTL_SET_MASTER, NULL)) { perror("SET_MASTER on destination"); }

    struct drm_mode_card_res res = {0};
    xioctl(dfd, DRM_IOCTL_MODE_GETRESOURCES, &res);
    uint32_t crtcs[8], conns[8], encs[8], fbs[8];
    if (res.count_crtcs > 8 || res.count_connectors > 8 || res.count_encoders > 8) { fprintf(stderr, "too many objects\n"); return 1; }
    res.crtc_id_ptr = (uintptr_t)crtcs; res.connector_id_ptr = (uintptr_t)conns; res.encoder_id_ptr = (uintptr_t)encs; res.fb_id_ptr = (uintptr_t)fbs;
    if (res.count_fbs > 8) res.count_fbs = 8;
    { uint32_t c1 = res.count_crtcs, c2 = res.count_connectors, c3 = res.count_encoders, c4 = res.count_fbs;
      if (xioctl(dfd, DRM_IOCTL_MODE_GETRESOURCES, &res)) { perror("GETRESOURCES"); return 1; }
      if (res.count_crtcs > c1) res.count_crtcs = c1; if (res.count_connectors > c2) res.count_connectors = c2;
      if (res.count_encoders > c3) res.count_encoders = c3; if (res.count_fbs > c4) res.count_fbs = c4; }

    uint32_t conn_id = 0, crtc_id = 0; struct drm_mode_modeinfo mode;
    for (uint32_t i = 0; i < res.count_connectors && !conn_id; i++) {
        struct drm_mode_get_connector gc = { .connector_id = conns[i] };
        if (xioctl(dfd, DRM_IOCTL_MODE_GETCONNECTOR, &gc)) continue;
        if (gc.connection != 1 || !gc.count_modes) continue;
        struct drm_mode_modeinfo *modes = calloc(gc.count_modes, sizeof *modes);
        uint32_t *ce = calloc(gc.count_encoders ? gc.count_encoders : 1, 4);
        uint32_t nm = gc.count_modes, ne = gc.count_encoders;
        struct drm_mode_get_connector g2 = { .connector_id = conns[i], .count_modes = nm, .modes_ptr = (uintptr_t)modes, .count_encoders = ne, .encoders_ptr = (uintptr_t)ce };
        if (xioctl(dfd, DRM_IOCTL_MODE_GETCONNECTOR, &g2)) { free(modes); free(ce); continue; }
        if (g2.count_modes < nm) nm = g2.count_modes;
        if (g2.count_encoders < ne) ne = g2.count_encoders;
        if (!nm) { free(modes); free(ce); continue; }
        int mi = 0; for (uint32_t m = 0; m < nm; m++) if (modes[m].type & DRM_MODE_TYPE_PREFERRED) { mi = m; break; }
        mode = modes[mi];
        uint32_t enc_id = g2.encoder_id ? g2.encoder_id : (ne ? ce[0] : 0);
        struct drm_mode_get_encoder ge = { .encoder_id = enc_id };
        if (enc_id && !xioctl(dfd, DRM_IOCTL_MODE_GETENCODER, &ge)) {
            if (ge.crtc_id) crtc_id = ge.crtc_id;
            else for (uint32_t c = 0; c < res.count_crtcs; c++) if (ge.possible_crtcs & (1u << c)) { crtc_id = crtcs[c]; break; }
        }
        if (!crtc_id && res.count_crtcs) crtc_id = crtcs[0];
        conn_id = conns[i];
        free(modes); free(ce);
    }
    if (!conn_id || !crtc_id) { fprintf(stderr, "no connected display on %s\n", dst_path); return 1; }
    int PW = mode.hdisplay, PH = mode.vdisplay;
    fprintf(stderr, "dsi-mirror: %s -> %s %dx%d rotate=%d fps=%d\n", src_path, dst_path, PW, PH, rot, fps);

    dbuf db[2];
    for (int b = 0; b < 2; b++) {
        struct drm_mode_create_dumb cd = { .width = PW, .height = PH, .bpp = 32 };
        if (xioctl(dfd, DRM_IOCTL_MODE_CREATE_DUMB, &cd)) { perror("CREATE_DUMB"); return 1; }
        db[b].handle = cd.handle; db[b].pitch = cd.pitch; db[b].size = cd.size;
        struct drm_mode_fb_cmd2 af = { .width = PW, .height = PH, .pixel_format = DRM_FORMAT_XRGB8888, .handles = { cd.handle }, .pitches = { cd.pitch } };
        if (xioctl(dfd, DRM_IOCTL_MODE_ADDFB2, &af)) { perror("ADDFB2"); return 1; }
        db[b].fb = af.fb_id;
        struct drm_mode_map_dumb md = { .handle = cd.handle };
        if (xioctl(dfd, DRM_IOCTL_MODE_MAP_DUMB, &md)) { perror("MAP_DUMB"); return 1; }
        db[b].map = mmap(NULL, cd.size, PROT_READ | PROT_WRITE, MAP_SHARED, dfd, md.offset);
        if (db[b].map == MAP_FAILED) { perror("mmap dst"); return 1; }
        memset(db[b].map, 0, cd.size);
    }
    struct drm_mode_crtc sc = { .crtc_id = crtc_id, .fb_id = db[0].fb, .set_connectors_ptr = (uintptr_t)&conn_id, .count_connectors = 1, .mode = mode, .mode_valid = 1 };
    if (xioctl(dfd, DRM_IOCTL_MODE_SETCRTC, &sc)) { perror("SETCRTC"); return 1; }

    // logical (landscape) canvas size
    int LW = (rot == 90 || rot == 270) ? PH : PW, LH = (rot == 90 || rot == 270) ? PW : PH;
    uint32_t *canvas = calloc((size_t)LW * LH, 4);
    int *colmap = malloc(sizeof(int) * LW);
    int cur = 0; long frame_ns = 1000000000L / fps; struct timespec last; clock_gettime(CLOCK_MONOTONIC, &last);
    uint32_t src_crtc = 0; int flip_pending = 0;
    active_t act[MAXP];

    while (!stop_req) {
        tick++;
        int mw = 0, mh = 0;
        int na = collect(sfd, act, &src_crtc, &mw, &mh);
        memset(canvas, 0, (size_t)LW * LH * 4);
        if (na > 0 && mw > 0 && mh > 0) {
            // destination rect in canvas
            int dw = LW, dh = LH;
            if (aspect_n > 0) { if ((int64_t)LW * aspect_d > (int64_t)LH * aspect_n) dw = (int)((int64_t)LH * aspect_n / aspect_d); else dh = (int)((int64_t)LW * aspect_d / aspect_n); }
            else if (aspect_n < 0) { if ((int64_t)LW * mh > (int64_t)LH * mw) dw = (int)((int64_t)LH * mw / mh); else dh = (int)((int64_t)LW * mh / mw); }
            int dx = (LW - dw) / 2, dy = (LH - dh) / 2;
            for (int a = 0; a < na; a++) {
                active_t *p = &act[a]; fbent *f = p->fb; int bpp = fmt_bpp(f->fmt);
                if (!bpp) continue;
                // canvas region covered by this plane
                int64_t ox0 = dx + p->cx * dw / mw, ox1 = dx + (p->cx + p->cw) * dw / mw;
                int64_t oy0 = dy + p->cy * dh / mh, oy1 = dy + (p->cy + p->ch) * dh / mh;
                if (ox0 < dx) ox0 = dx; if (oy0 < dy) oy0 = dy; if (ox1 > dx + dw) ox1 = dx + dw; if (oy1 > dy + dh) oy1 = dy + dh;
                if (ox1 <= ox0 || oy1 <= oy0) continue;
                for (int64_t x = ox0; x < ox1; x++) {
                    int64_t crx = ((x - dx) * mw + mw / 2) / dw;            // crtc x
                    int64_t sx = p->sx + (crx - p->cx) * p->sw / p->cw;     // src x
                    if (sx < p->sx) sx = p->sx; if (sx >= p->sx + p->sw) sx = p->sx + p->sw - 1;
                    colmap[x] = (int)sx;
                }
                struct dma_buf_sync sy = { .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ };
                if (f->dmafd >= 0) ioctl(f->dmafd, DMA_BUF_IOCTL_SYNC, &sy);
                int64_t prev_sy = -1; int64_t prev_y = -1;
                for (int64_t y = oy0; y < oy1; y++) {
                    int64_t cry = ((y - dy) * mh + mh / 2) / dh;
                    int64_t syy = p->sy + (cry - p->cy) * p->sh / p->ch;
                    if (syy < p->sy) syy = p->sy; if (syy >= p->sy + p->sh) syy = p->sy + p->sh - 1;
                    uint32_t *drow = canvas + y * LW;
                    if (syy == prev_sy && a == 0) { memcpy(drow + ox0, canvas + prev_y * LW + ox0, (ox1 - ox0) * 4); continue; }
                    const uint8_t *srow = f->map + f->offset + (size_t)syy * f->pitch;
                    for (int64_t x = ox0; x < ox1; x++) {
                        int al; uint32_t c = px_conv(srow + (size_t)colmap[x] * bpp, f->fmt, &al);
                        if (al == 255) drow[x] = c;
                        else if (al > 0) {
                            uint32_t d = drow[x];
                            uint32_t r = (((c >> 16) & 255) * al + ((d >> 16) & 255) * (255 - al)) / 255;
                            uint32_t g = (((c >> 8) & 255) * al + ((d >> 8) & 255) * (255 - al)) / 255;
                            uint32_t b = ((c & 255) * al + (d & 255) * (255 - al)) / 255;
                            drow[x] = (r << 16) | (g << 8) | b;
                        }
                    }
                    prev_sy = syy; prev_y = y;
                }
                sy.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
                if (f->dmafd >= 0) ioctl(f->dmafd, DMA_BUF_IOCTL_SYNC, &sy);
            }
        } else src_crtc = 0;

        // wait for previous flip to finish before touching the back buffer
        if (flip_pending) {
            struct pollfd pf = { .fd = dfd, .events = POLLIN };
            if (poll(&pf, 1, 200) > 0) { char evb[256]; (void)!read(dfd, evb, sizeof evb); }
            flip_pending = 0;
        }
        int back = cur ^ 1; dbuf *B = &db[back];
        // rotate canvas into panel buffer, writing panel rows sequentially
        for (int py = 0; py < PH; py++) {
            uint32_t *out = (uint32_t *)(B->map + (size_t)py * B->pitch);
            if (rot == 0) memcpy(out, canvas + (size_t)py * LW, PW * 4);
            else if (rot == 180) { const uint32_t *in = canvas + (size_t)(LH - 1 - py) * LW; for (int px = 0; px < PW; px++) out[px] = in[LW - 1 - px]; }
            else if (rot == 90) { // panel (px,py) <- canvas (lx=py, ly=PW-1-px)
                for (int px = 0; px < PW; px++) out[px] = canvas[(size_t)(PW - 1 - px) * LW + py];
            } else { // 270: panel (px,py) <- canvas (lx=PH-1-py, ly=px)
                for (int px = 0; px < PW; px++) out[px] = canvas[(size_t)px * LW + (PH - 1 - py)];
            }
        }
        struct drm_mode_crtc_page_flip fl = { .crtc_id = crtc_id, .fb_id = B->fb, .flags = DRM_MODE_PAGE_FLIP_EVENT };
        if (xioctl(dfd, DRM_IOCTL_MODE_PAGE_FLIP, &fl) == 0) { flip_pending = 1; cur = back; }
        else { struct drm_mode_crtc s2 = sc; s2.fb_id = B->fb; xioctl(dfd, DRM_IOCTL_MODE_SETCRTC, &s2); cur = back; }

        // pacing
        struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
        long el = (now.tv_sec - last.tv_sec) * 1000000000L + (now.tv_nsec - last.tv_nsec);
        if (el < frame_ns) { struct timespec ts = { 0, frame_ns - el }; nanosleep(&ts, NULL); }
        clock_gettime(CLOCK_MONOTONIC, &last);
        if (verbose && tick % 120 == 0) fprintf(stderr, "frame %u: %d planes, src mode %dx%d\n", tick, na, mw, mh);
    }
    for (int i = 0; i < 16; i++) if (cache[i].used) fb_release(sfd, &cache[i]);
    fprintf(stderr, "dsi-mirror: stopped\n");
    return 0;
}
