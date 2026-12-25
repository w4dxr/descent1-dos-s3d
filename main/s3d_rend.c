#include <stdio.h>
#include <time.h>
/* === S3D_FPS_STATS === */
static unsigned long s3d_frame_count = 0;
static clock_t s3d_start_clock = 0;

static clock_t s3d_render_ticks = 0;
static clock_t s3d_last_frame_clock = 0;

/* === S3D_EARLY_LOG === */
void s3d_log_msg(const char *msg) {
    FILE *fp = fopen("s3d.log", "a");
    if (fp) {
        fputs(msg, fp);
        fclose(fp);
    }
}
#include <string.h>
#include <conio.h>
#include <math.h>
#include "s3type.h"
#include "s3dtk.h"
#include "s3d_rend.h"

#define S3D_WIDTH       640
#define S3D_HEIGHT      480
#define S3D_BPP         2
#define S3D_MODE_15BIT  0x110
#define S3D_FB_SIZE     ((ULONG)S3D_WIDTH * (ULONG)S3D_HEIGHT * (ULONG)S3D_BPP)

#define S3D_MAX_TEX_SLOTS 256
#define S3D_TEX_DIM       64
#define S3D_TEX_BYTES     (S3D_TEX_DIM * S3D_TEX_DIM * 2UL)

extern ubyte gr_palette[256 * 3];
extern grs_bitmap *rle_expand_texture(grs_bitmap *bmp);

int S3d_enabled = 1;
int S3d_active  = 0;

typedef struct {
    ULONG          src_hash;
    int            bm_w;
    int            bm_h;
    int            bm_rowsize;
    unsigned char  bm_flags;
    S3DTK_SURFACE  surf;
    int            in_use;
} s3d_tex_slot;

static S3DTK_LPFUNCTIONLIST pS3DTK = NULL;
static S3DTK_SURFACE s3d_surf[3];
static S3DTK_SURFACE s3d_white_surf;
static s3d_tex_slot  s3d_tex_cache[S3D_MAX_TEX_SLOTS];
static int   s3d_tex_slots_max = 0;
static int   s3d_tex_next_slot = 0;
static int   s3d_back_buf      = 0;
static int   s3d_lib_inited    = 0;
static int   s3d_mode_set      = 0;
static ULONG s3d_old_mode      = 0x03;
static ULONG s3d_vram_size     = 0;
static char *s3d_vram_linear   = NULL;
static ULONG s3d_tex_base      = 0;

static unsigned short s3d_pal15[256];
static int s3d_pal_ready = 0;
static S3DTK_SURFACE *s3d_last_tex   = NULL;
static ULONG          s3d_last_alpha = 0xFFFFFFFFUL;
static int            s3d_endlevel_active = 0;



static void s3d_build_palette15(void)
{
    int i;
    for (i = 0; i < 255; i++) {
        unsigned short r = (unsigned short)(gr_palette[i * 3 + 0] >> 1);
        unsigned short g = (unsigned short)(gr_palette[i * 3 + 1] >> 1);
        unsigned short b = (unsigned short)(gr_palette[i * 3 + 2] >> 1);
        s3d_pal15[i] = (unsigned short)(0x8000U | (r << 10) | (g << 5) | b);
    }
    /* Index 255 = Descent TRANSPARENCY_COLOR (alpha bit = 0) */
    s3d_pal15[255] = 0x0000U;
    s3d_pal_ready = 1;
}

void s3d_flush_textures(void)
{
    int i;
    for (i = 0; i < S3D_MAX_TEX_SLOTS; i++) {
        s3d_tex_cache[i].in_use = 0;
        s3d_tex_cache[i].src_hash = 0;
    }
    s3d_tex_next_slot = 0;
    s3d_pal_ready = 0;
    s3d_last_tex = NULL;
    s3d_last_alpha = 0xFFFFFFFFUL;
}

static void s3d_wait_idle(void)
{
    ULONG dummy = 0;
    int guard = 0;
    if (!pS3DTK) return;
    {
        int guard = 2000000;
        while (!pS3DTK->S3DTK_GetState(pS3DTK, S3DTK_GRAPHICS_ENGINE_IDLE, (ULONG)&dummy) && --guard > 0) { }
        if (guard <= 0) s3d_log_msg("S3D: TIMEOUT wait_idle\n");
    }
}

static void s3d_wait_flip(void)
{
    ULONG dummy = 0;
    int guard = 0;
    if (!pS3DTK) return;
    {
        int guard = 2000000;
        while (!pS3DTK->S3DTK_GetState(pS3DTK, S3DTK_DISPLAYADDRESSUPDATED, (ULONG)&dummy) && --guard > 0) { }
        if (guard <= 0) s3d_log_msg("S3D: TIMEOUT wait_flip\n");
    }
}

static ULONG s3d_hash_bitmap(grs_bitmap *bp)
{
ULONG h = 2166136261UL;
unsigned char *p = bp->bm_data;
int bw = (bp->bm_w > 0) ? bp->bm_w : S3D_TEX_DIM;
int bh = (bp->bm_h > 0) ? bp->bm_h : S3D_TEX_DIM;
int total = bw * bh;
int i;
if (!p) return 1UL;
if (total < 0) total = 0;
if (total > 262144) total = 262144;
for (i = 0; i < total; i += 29) {
    h ^= (ULONG)p[i];
    h *= 16777619UL;
}
h ^= ((ULONG)bw << 16) ^ (ULONG)bh;
    return h ? h : 1UL;
}

static S3DTK_SURFACE *s3d_get_texture(grs_bitmap *bp, void *tex_key)
{
    int i, slot;
    unsigned short *dst;
    unsigned char  *src;
    int count;

    if (!bp || !bp->bm_data || !s3d_vram_linear || s3d_tex_slots_max <= 0)
        return NULL;
    if (bp->bm_flags & BM_FLAG_RLE)
        return NULL;

    if (!s3d_pal_ready)
        s3d_build_palette15();

    {
        ULONG key_hash = s3d_hash_bitmap(bp);
        (void)tex_key;

        /* Fast hit check (guard against hash aliasing) */
        for (i = 0; i < s3d_tex_slots_max; i++) {
            if (s3d_tex_cache[i].in_use &&
                s3d_tex_cache[i].src_hash == key_hash &&
                s3d_tex_cache[i].bm_w == bp->bm_w &&
                s3d_tex_cache[i].bm_h == bp->bm_h &&
                s3d_tex_cache[i].bm_rowsize == bp->bm_rowsize &&
                s3d_tex_cache[i].bm_flags == bp->bm_flags) {
                return &s3d_tex_cache[i].surf;
            }
        }

        /* Round-robin slot allocation in VRAM */
        slot = s3d_tex_next_slot;
        if (slot < 0 || slot >= s3d_tex_slots_max) slot = 0;
        s3d_tex_next_slot = (slot + 1) % s3d_tex_slots_max;
        if (s3d_tex_next_slot == 0 || (s3d_tex_next_slot % 64) == 0) {
            char tbuf[96];
            sprintf(tbuf, "S3D: tex slot=%d next=%d frame=%lu\n", slot, s3d_tex_next_slot, s3d_frame_count);
            s3d_log_msg(tbuf);
        }

        s3d_tex_cache[slot].in_use   = 1;
        if (s3d_last_tex == &s3d_tex_cache[slot].surf)
            s3d_last_tex = NULL;
        s3d_tex_cache[slot].src_hash   = key_hash;
        s3d_tex_cache[slot].bm_w       = bp->bm_w;
        s3d_tex_cache[slot].bm_h       = bp->bm_h;
        s3d_tex_cache[slot].bm_rowsize = bp->bm_rowsize;
        s3d_tex_cache[slot].bm_flags   = bp->bm_flags;
    }

    memset(&s3d_tex_cache[slot].surf, 0, sizeof(S3DTK_SURFACE));
    s3d_tex_cache[slot].surf.sfOffset = s3d_tex_base + (ULONG)slot * S3D_TEX_BYTES;
    if (s3d_vram_size > 0 && s3d_tex_cache[slot].surf.sfOffset + S3D_TEX_BYTES > s3d_vram_size) return NULL;
    s3d_tex_cache[slot].surf.sfWidth  = S3D_TEX_DIM;
    s3d_tex_cache[slot].surf.sfHeight = S3D_TEX_DIM;
    s3d_tex_cache[slot].surf.sfFormat = S3DTK_TEXARGB1555 | S3DTK_TEXTURE | S3DTK_VIDEO;

    s3d_wait_idle();
    dst = (unsigned short *)(s3d_vram_linear + s3d_tex_cache[slot].surf.sfOffset);
    src = bp->bm_data;
    {
        int bw = (bp->bm_w > 0) ? bp->bm_w : S3D_TEX_DIM;
        int bh = (bp->bm_h > 0) ? bp->bm_h : S3D_TEX_DIM;
        int rowsize = (bp->bm_rowsize > 0) ? bp->bm_rowsize : bw;
        int x, y;
        if (bw == S3D_TEX_DIM && bh == S3D_TEX_DIM && rowsize == S3D_TEX_DIM) {
            count = S3D_TEX_DIM * S3D_TEX_DIM;
            for (i = 0; i < count; i++) {
                dst[i] = s3d_pal15[src[i]];
            }
        } else {
            for (y = 0; y < S3D_TEX_DIM; y++) {
                int sy = (y * bh) / S3D_TEX_DIM;
                unsigned char *srow = src + sy * rowsize;
                unsigned short *drow = dst + y * S3D_TEX_DIM;
                for (x = 0; x < S3D_TEX_DIM; x++) {
                    int sx = (x * bw) / S3D_TEX_DIM;
                    drow[x] = s3d_pal15[srow[sx]];
                }
            }
        }
    }

    return &s3d_tex_cache[slot].surf;
}

int s3d_init(void)
{
    S3DTK_LIB_INIT lib_init;
    S3DTK_RENDERER_INITSTRUCT rend_init;
    ULONG avail_vram;
    int i;

    if (S3d_active) return 0;

    memset(&lib_init, 0, sizeof(lib_init));
    lib_init.libFlags = S3DTK_INITPIO;

    if (S3DTK_InitLib((S3DTK_LPLIB_INIT)&lib_init) != S3DTK_OK) {
        return -1;
    }
    s3d_lib_inited = 1;

    s3d_log_msg("S3D: enter s3d_init\n");
    memset(&rend_init, 0, sizeof(rend_init));
    rend_init.initFlags = S3DTK_FORMAT_FLOAT |
                          S3DTK_VERIFY_UVRANGE |
                          S3DTK_VERIFY_XYRANGE;

    if (S3DTK_CreateRenderer((S3DTK_LPRENDERER_INITSTRUCT)&rend_init,
                             (S3DTK_LPFUNCTIONLIST *)&pS3DTK) != S3DTK_OK || !pS3DTK) {
        s3d_log_msg("S3D: fail -2 (S3DTK_CreateRenderer)\n");
        s3d_close();
        return -2;
    }

    pS3DTK->S3DTK_GetState(pS3DTK, S3DTK_VIDEOMODE, (ULONG)&s3d_old_mode);
    pS3DTK->S3DTK_GetState(pS3DTK, S3DTK_VIDEOMEMORYSIZE, (ULONG)&s3d_vram_size);
    pS3DTK->S3DTK_GetState(pS3DTK, S3DTK_VIDEOMEMORYADDRESS, (ULONG)&s3d_vram_linear);

    if (!s3d_vram_linear) {
        s3d_log_msg("S3D: fail -3a (s3d_vram_linear == NULL)\n");
        s3d_close();
        return -3;
    }
    if (!s3d_init_with_vram()) {
        s3d_log_msg("S3D: fail -3b (s3d_init_with_vram returned 0)\n");
        s3d_close();
        return -3;
    }

    {
        int bufs = (s3d_cfg.buffer_count >= 2 && s3d_cfg.buffer_count <= 3) ? s3d_cfg.buffer_count : 2;
        int w    = (s3d_cfg.width  > 0) ? s3d_cfg.width  : S3D_WIDTH;
        int h    = (s3d_cfg.height > 0) ? s3d_cfg.height : S3D_HEIGHT;
        int bpp  = (s3d_cfg.bpp_bytes > 0) ? s3d_cfg.bpp_bytes : 2;
        ULONG fb_size = (ULONG)w * (ULONG)h * (ULONG)bpp;
        ULONG mode_id = S3DTK_MODE640x480x15;
        if      (w == 320  && h == 200) mode_id = S3DTK_MODE320x200x15;
        else if (w == 512  && h == 384) mode_id = S3DTK_MODE512x384x15;
        else if (w == 640  && h == 480) mode_id = S3DTK_MODE640x480x15;
        else if (w == 800  && h == 600) mode_id = S3DTK_MODE800x600x15;
        else if (w == 1024 && h == 768) mode_id = S3DTK_MODE1024x768x15;
        else { w = 640; h = 480; mode_id = S3DTK_MODE640x480x15; }
        fb_size = (ULONG)w * (ULONG)h * (ULONG)bpp;

        if (s3d_vram_size < fb_size * (ULONG)bufs + S3D_TEX_BYTES * 16UL) {
            s3d_log_msg("S3D: fail -3c (not enough VRAM for buffers+textures)\n");
            s3d_close();
            return -3;
        }

        if (pS3DTK->S3DTK_SetState(pS3DTK, S3DTK_VIDEOMODE, mode_id) != S3DTK_OK) {
            s3d_log_msg("S3D: fail -4 (S3DTK_SetState VIDEOMODE failed)\n");
            s3d_close();
            return -4;
        }
        s3d_mode_set = 1;

        for (i = 0; i < bufs; i++) {
            memset(&s3d_surf[i], 0, sizeof(S3DTK_SURFACE));
            s3d_surf[i].sfOffset = (ULONG)i * fb_size;
            s3d_surf[i].sfWidth  = w;
            s3d_surf[i].sfHeight = h;
            s3d_surf[i].sfFormat = S3DTK_VIDEORGB15 | S3DTK_VIDEO;
        }

        /* Reserve 1 solid-white texture for flat-shaded polys (lasers), then dynamic cache */
        {
            ULONG white_off = (fb_size * (ULONG)bufs + 0xFFFUL) & ~0xFFFUL;
            unsigned short *wp = (unsigned short *)(s3d_vram_linear + white_off);
            int k;
            memset(&s3d_white_surf, 0, sizeof(S3DTK_SURFACE));
            s3d_white_surf.sfOffset = white_off;
            s3d_white_surf.sfWidth  = S3D_TEX_DIM;
            s3d_white_surf.sfHeight = S3D_TEX_DIM;
            s3d_white_surf.sfFormat = S3DTK_TEXARGB1555 | S3DTK_TEXTURE | S3DTK_VIDEO;
            for (k = 0; k < S3D_TEX_DIM * S3D_TEX_DIM; k++) wp[k] = 0xFFFFU;
            s3d_tex_base = white_off + S3D_TEX_BYTES;
        }
        avail_vram = s3d_vram_size - s3d_tex_base;
        s3d_tex_slots_max = (int)(avail_vram / S3D_TEX_BYTES);
        if (s3d_cfg.tex_slots > 0 && s3d_tex_slots_max > s3d_cfg.tex_slots)
            s3d_tex_slots_max = s3d_cfg.tex_slots;
        if (s3d_tex_slots_max > S3D_MAX_TEX_SLOTS)
            s3d_tex_slots_max = S3D_MAX_TEX_SLOTS;
    }

    s3d_flush_textures();

    s3d_back_buf = 1;
    pS3DTK->S3DTK_SetState(pS3DTK, S3DTK_ZBUFFERENABLE, 0);
    pS3DTK->S3DTK_SetState(pS3DTK, S3DTK_RENDERINGTYPE, S3DTK_LITTEXTUREPERSPECT);
    pS3DTK->S3DTK_SetState(pS3DTK, S3DTK_TEXFILTERINGMODE, s3d_cfg.no_filter ? S3DTK_TEX1TPP : S3DTK_TEX4TPP);
    pS3DTK->S3DTK_SetState(pS3DTK, S3DTK_TEXBLENDINGMODE, S3DTK_TEXMODULATE);
    pS3DTK->S3DTK_SetState(pS3DTK, S3DTK_ALPHABLENDING, S3DTK_ALPHAOFF);
    pS3DTK->S3DTK_SetState(pS3DTK, S3DTK_DISPLAYSURFACE, (ULONG)&s3d_surf[0]);
    pS3DTK->S3DTK_SetState(pS3DTK, S3DTK_DRAWSURFACE, (ULONG)&s3d_surf[s3d_back_buf]);
    s3d_last_tex = NULL;
    s3d_last_alpha = 0xFFFFFFFFUL;

    {
        char s3d_log_buf[160];
        FILE *fp;
        sprintf(s3d_log_buf,
                "S3D: PCI=0x%04X VRAM=%luKB Mode=%dx%dx%d Buf=%d Filter=%s TexSlots=%d\n",
                (unsigned)s3d_cfg.pci.device_id,
                (unsigned long)(s3d_vram_size / 1024UL),
                s3d_cfg.width, s3d_cfg.height, s3d_cfg.bpp_bytes * 8,
                s3d_cfg.buffer_count,
                s3d_cfg.no_filter ? "nearest" : "bilinear",
                s3d_tex_slots_max);
        fputs(s3d_log_buf, stdout);
        fflush(stdout);
        fp = fopen("s3d.log", "a");
        if (fp) {
            fputs(s3d_log_buf, fp);
            fclose(fp);
        }
    }

    {
        static int atexit_done = 0;
        if (!atexit_done) { atexit(s3d_close); atexit_done = 1; }
    }
    S3d_active = 1;
    return 0;
}

extern int s3d_cockpit_hole_x;
extern int s3d_cockpit_hole_y;

void s3d_begin_frame(void)
{
    if (!S3d_active || !pS3DTK) return;
    {
        clock_t now = clock();
        if (s3d_last_frame_clock != 0 && now >= s3d_last_frame_clock) {
            clock_t dt = now - s3d_last_frame_clock;
            if (dt < (CLOCKS_PER_SEC * 2))
                s3d_render_ticks += dt;
        }
        s3d_last_frame_clock = now;
    }
s3d_frame_count++;
    pS3DTK->S3DTK_SetState(pS3DTK, S3DTK_DRAWSURFACE, (ULONG)&s3d_surf[s3d_back_buf]);
    s3d_last_tex = NULL;
    s3d_last_alpha = 0xFFFFFFFFUL;
    if ((s3d_endlevel_active || s3d_cockpit_hole_x > 0 || s3d_cockpit_hole_y > 0 || (grd_curcanv && grd_curcanv->cv_bitmap.bm_y > 0)) && s3d_vram_linear) {
        ULONG off = s3d_surf[s3d_back_buf].sfOffset;
        ULONG fb_sz = (s3d_cfg.width > 0 && s3d_cfg.height > 0 && s3d_cfg.bpp_bytes > 0)
            ? (ULONG)s3d_cfg.width * (ULONG)s3d_cfg.height * (ULONG)s3d_cfg.bpp_bytes
            : S3D_FB_SIZE;
        if (s3d_vram_size == 0 || off + fb_sz <= s3d_vram_size) {
            s3d_wait_idle();
            memset(s3d_vram_linear + off, 0, fb_sz);
        }
    }

    /* Clear 8-bit software canvas to transparent (255) so it only collects 2D HUD/reticle */
    if (grd_curcanv && grd_curcanv->cv_bitmap.bm_data &&
        grd_curcanv->cv_bitmap.bm_type == BM_LINEAR) {
        int rows = grd_curcanv->cv_bitmap.bm_h;
        int rs   = grd_curcanv->cv_bitmap.bm_rowsize;
        if (rows > 0 && rs > 0)
            memset(grd_curcanv->cv_bitmap.bm_data, 255, (size_t)(rows * rs));
    }
}

typedef struct {
    float x, y, q, uq, vq, l;
} s3d_clip_vtx;

/* === S3D_COORD_HELPERS === */
static void s3d_get_xform(float *ox, float *oy, float *sx, float *sy)
{
    float dw = (float)(s3d_cfg.width  > 0 ? s3d_cfg.width  : S3D_WIDTH);
    float dh = (float)(s3d_cfg.height > 0 ? s3d_cfg.height : S3D_HEIGHT);
    if (s3d_endlevel_active && grd_curcanv && grd_curcanv->cv_bitmap.bm_w > 0 && grd_curcanv->cv_bitmap.bm_h > 0) {
        *ox = 0.0f;
        *oy = 0.0f;
        *sx = dw / (float)grd_curcanv->cv_bitmap.bm_w;
        *sy = dh / (float)grd_curcanv->cv_bitmap.bm_h;
        return;
    }
    *ox = ((grd_curcanv) ? (float)grd_curcanv->cv_bitmap.bm_x : 0.0f) + (float)s3d_cockpit_hole_x;
    *oy = ((grd_curcanv) ? (float)grd_curcanv->cv_bitmap.bm_y : 0.0f) + (float)s3d_cockpit_hole_y;
    *sx = dw / 320.0f;
    *sy = dh / 200.0f;
}

static int s3d_clip_edge(const s3d_clip_vtx *in, int nin, s3d_clip_vtx *out, int edge)
{
    int i, nout = 0;
    if (nin < 3) return 0;

    for (i = 0; i < nin; i++) {
        const s3d_clip_vtx *a = &in[i];
        const s3d_clip_vtx *b = &in[(i + 1) % nin];
        float da, db;

        {
            float max_x = (float)((s3d_cfg.width  > 0 ? s3d_cfg.width  : S3D_WIDTH)  - 1);
            float max_y = (float)((s3d_cfg.height > 0 ? s3d_cfg.height : S3D_HEIGHT) - 1);
            switch (edge) {
                case 0: da = a->x;          db = b->x;          break; /* X >= 0 */
                case 1: da = max_x - a->x;  db = max_x - b->x;  break; /* X <= max_x */
                case 2: da = a->y;          db = b->y;          break; /* Y >= 0 */
                default: da = max_y - a->y; db = max_y - b->y;  break; /* Y <= max_y */
            }
        }

        if (da >= 0.0f) {
            if (nout < 32) out[nout++] = *a;
            if (db < 0.0f && nout < 32) {
                float t = da / (da - db);
                out[nout].x  = a->x  + t * (b->x  - a->x);
                out[nout].y  = a->y  + t * (b->y  - a->y);
                out[nout].q  = a->q  + t * (b->q  - a->q);
                out[nout].uq = a->uq + t * (b->uq - a->uq);
                out[nout].vq = a->vq + t * (b->vq - a->vq);
                out[nout].l  = a->l  + t * (b->l  - a->l);
                nout++;
            }
        } else if (db >= 0.0f && nout < 32) {
            float t = da / (da - db);
            out[nout].x  = a->x  + t * (b->x  - a->x);
            out[nout].y  = a->y  + t * (b->y  - a->y);
            out[nout].q  = a->q  + t * (b->q  - a->q);
            out[nout].uq = a->uq + t * (b->uq - a->uq);
            out[nout].vq = a->vq + t * (b->vq - a->vq);
            out[nout].l  = a->l  + t * (b->l  - a->l);
            nout++;
        }
    }
    return nout;
}

void s3d_draw_tmap(grs_bitmap *bp, void *tex_key, int nverts, g3s_point **vertbuf)
{
    S3DTK_VERTEX_TEX  verts[32];
    S3DTK_VERTEX_TEX *vptrs[32];
    s3d_clip_vtx      buf_a[32], buf_b[32];
    S3DTK_SURFACE    *tex;
    int i, light, nout;
    float zf, min_u = 1e30f, min_v = 1e30f, base_u, base_v;

    if (!S3d_active || !pS3DTK || nverts < 3) return;
    if (nverts > 24) nverts = 24;

    /* Pre-pass: reject behind-camera polygons and find UV base */
    for (i = 0; i < nverts; i++) {
        g3s_point *p = vertbuf[i];
        float uu = (float)p->p3_u / 65536.0f;
        float vv = (float)p->p3_v / 65536.0f;
        zf = (float)p->p3_vec.z / 65536.0f;
        if (zf <= 0.25f) return;
        if (uu < min_u) min_u = uu;
        if (vv < min_v) min_v = vv;
    }

    base_u = (float)floor((double)min_u);
    base_v = (float)floor((double)min_v);

    for (i = 0; i < nverts; i++) {
        g3s_point *p = vertbuf[i];
        float q, u, v;

        zf = (float)p->p3_vec.z / 65536.0f;
        q  = 1.0f / zf;
        u  = (((float)p->p3_u / 65536.0f) - base_u) * 64.0f;
        v  = (((float)p->p3_v / 65536.0f) - base_v) * 64.0f;

        if (bp->bm_flags & BM_FLAG_NO_LIGHTING) {
            light = 255;
        } else {
            light = (int)(p->p3_l >> 8);
            if (light < 0)   light = 0;
            if (light > 255) light = 255;
        }

        {
            float ox, oy, sx, sy;
            s3d_get_xform(&ox, &oy, &sx, &sy);
            buf_a[i].x  = (((float)p->p3_sx / 65536.0f) + ox) * sx;
            buf_a[i].y  = (((float)p->p3_sy / 65536.0f) + oy) * sy;
        }
        buf_a[i].q  = q;
        buf_a[i].uq = u * q;
        buf_a[i].vq = v * q;
        buf_a[i].l  = (float)light;
    }

    /* Clip strictly against [0, 639] x [0, 479] */
    nout = s3d_clip_edge(buf_a, nverts, buf_b, 0);
    nout = s3d_clip_edge(buf_b, nout,   buf_a, 1);
    nout = s3d_clip_edge(buf_a, nout,   buf_b, 2);
    nout = s3d_clip_edge(buf_b, nout,   buf_a, 3);
    if (nout < 3) return;

    tex = s3d_get_texture(bp, tex_key);
    if (!tex) return;

    if (tex != s3d_last_tex) {
        pS3DTK->S3DTK_SetState(pS3DTK, S3DTK_TEXTUREACTIVE, (ULONG)tex);
        s3d_last_tex = tex;
    }
    {
        ULONG want_alpha = (bp->bm_flags & BM_FLAG_TRANSPARENT) ? S3DTK_ALPHATEXTURE : S3DTK_ALPHAOFF;
        if (want_alpha != s3d_last_alpha) {
            pS3DTK->S3DTK_SetState(pS3DTK, S3DTK_ALPHABLENDING, want_alpha);
            s3d_last_alpha = want_alpha;
        }
    }

    for (i = 0; i < nout; i++) {
        float w = (buf_a[i].q > 1e-6f) ? (1.0f / buf_a[i].q) : 1.0f;
        int lv = (int)buf_a[i].l;
        if (lv < 0) lv = 0;
        if (lv > 255) lv = 255;

        verts[i].X = buf_a[i].x;
        verts[i].Y = buf_a[i].y;
        verts[i].Z = 0.0f;
        {
            float uu = buf_a[i].uq * w;
            float vv = buf_a[i].vq * w;
            if (w < 0.25f) w = 0.25f;
            if (w > 4096.0f) w = 4096.0f;
            if (uu < -2048.0f) uu = -2048.0f;
            if (uu >  2048.0f) uu =  2048.0f;
            if (vv < -2048.0f) vv = -2048.0f;
            if (vv >  2048.0f) vv =  2048.0f;
            verts[i].W = w;
            verts[i].U = uu;
            verts[i].V = vv;
        }
        verts[i].D = 0.0f;
        verts[i].R = (BYTE)lv;
        verts[i].G = (BYTE)lv;
        verts[i].B = (BYTE)lv;
        verts[i].A = 255;

        vptrs[i] = &verts[i];
    }

    if (nout > 32) nout = 32;
    {
        int vi;
        float max_x = (float)(s3d_cfg.width  > 0 ? s3d_cfg.width  : S3D_WIDTH);
        float max_y = (float)(s3d_cfg.height > 0 ? s3d_cfg.height : S3D_HEIGHT);
        for (vi = 0; vi < nout; vi++) {
            float vx = verts[vi].X, vy = verts[vi].Y, vw = verts[vi].W;
            if (!(vx >= 0.0f && vx <= max_x) || !(vy >= 0.0f && vy <= max_y) || !(vw > 0.0f))
                return;
        }
    }
    pS3DTK->S3DTK_TriangleSet(pS3DTK, (ULONG *)vptrs, (ULONG)nout, S3DTK_TRIFAN);
}

unsigned char s3d_cockpit_buf[320 * 200];
int s3d_cockpit_active = 0;
int s3d_cockpit_hole_x = 0;
int s3d_cockpit_hole_y = 0;
static unsigned char s3d_sprite_tmp[S3D_TEX_DIM * S3D_TEX_DIM];
static unsigned char s3d_rle_row[512];

static int s3d_decode_sprite_64(grs_bitmap *bp, unsigned char *out64)
{
    int bw = bp->bm_w;
    int bh = bp->bm_h;
    int y, x;

    if (!bp->bm_data || bw <= 0 || bh <= 0 || bw > 512 || bh > 512)
        return 0;

    if (bp->bm_flags & BM_FLAG_RLE) {
        unsigned char *src = bp->bm_data;
#ifdef BM_FLAG_RLE_BIG
        int is_big = (bp->bm_flags & BM_FLAG_RLE_BIG) ? 1 : 0;
#else
        int is_big = 0;
#endif
        unsigned char *len_tbl = src + 4;
        unsigned char *data_start = len_tbl + (is_big ? (bh * 2) : bh);
        unsigned char *row_ptrs[512];
        unsigned char *row_ends[512];
        unsigned char *cur = data_start;

        for (y = 0; y < bh; y++) {
            int rlen = is_big ? (int)(*(unsigned short *)(len_tbl + y * 2)) : (int)len_tbl[y];
            row_ptrs[y] = cur;
            cur += (rlen > 0) ? rlen : 0;
            row_ends[y] = cur;
        }

        for (y = 0; y < S3D_TEX_DIM; y++) {
            int sy = (y * bh) / S3D_TEX_DIM;
            unsigned char *rp = row_ptrs[sy];
            unsigned char *re = row_ends[sy];
            int dx = 0;
            unsigned char *drow = out64 + y * S3D_TEX_DIM;

            if (!rp || rp >= re || bw <= 0 || bw > (int)sizeof(s3d_rle_row)) {
                memset(drow, 255, S3D_TEX_DIM);
                continue;
            }
            memset(s3d_rle_row, 255, (size_t)bw);
            while (dx < bw && rp < re) {
                unsigned char c = *rp++;
                if ((c & 0xE0) == 0xE0) {
                    int cnt = c & 0x1F;
                    if (cnt == 0 || rp >= re) break;
                    {
                        unsigned char val = *rp++;
                        while (cnt-- > 0 && dx < bw)
                            s3d_rle_row[dx++] = val;
                    }
                } else {
                    s3d_rle_row[dx++] = c;
                }
            }
            for (x = 0; x < S3D_TEX_DIM; x++) {
                drow[x] = s3d_rle_row[(x * bw) / S3D_TEX_DIM];
            }
        }
    } else {
        int rowsize = (bp->bm_rowsize > 0) ? bp->bm_rowsize : bw;
        for (y = 0; y < S3D_TEX_DIM; y++) {
            int sy = (y * bh) / S3D_TEX_DIM;
            unsigned char *srow = bp->bm_data + sy * rowsize;
            unsigned char *drow = out64 + y * S3D_TEX_DIM;
            for (x = 0; x < S3D_TEX_DIM; x++) {
                drow[x] = srow[(x * bw) / S3D_TEX_DIM];
            }
        }
    }
    return 1;
}

void s3d_draw_sprite(grs_bitmap *bp, int x0, int y0, int x1, int y1)
{
    S3DTK_VERTEX_TEX  verts[4];
    S3DTK_VERTEX_TEX *vptrs[4];
    S3DTK_SURFACE    *tex;
    grs_bitmap        tmp_bm;
    float fx0, fy0, fx1, fy1;
    float u0 = 0.0f, v0 = 0.0f, u1 = 63.0f, v1 = 63.0f;
    float w, h;
    int i;

    if (!S3d_active || !pS3DTK || !bp) return;
    if (x1 <= x0 || y1 <= y0) return;
    if (x1 < -320 || x0 > 640 || y1 < -200 || y0 > 400) return;

    if (!s3d_decode_sprite_64(bp, s3d_sprite_tmp))
        return;

    memset(&tmp_bm, 0, sizeof(tmp_bm));
    tmp_bm.bm_w       = S3D_TEX_DIM;
    tmp_bm.bm_h       = S3D_TEX_DIM;
    tmp_bm.bm_rowsize = S3D_TEX_DIM;
    tmp_bm.bm_data    = s3d_sprite_tmp;

    tex = s3d_get_texture(&tmp_bm, bp);
    if (!tex) return;

    {
        float ox, oy, sx, sy;
        float max_x = (float)((s3d_cfg.width  > 0 ? s3d_cfg.width  : S3D_WIDTH)  - 1);
        float max_y = (float)((s3d_cfg.height > 0 ? s3d_cfg.height : S3D_HEIGHT) - 1);
        s3d_get_xform(&ox, &oy, &sx, &sy);
        fx0 = ((float)x0 + ox) * sx; fy0 = ((float)y0 + oy) * sy;
        fx1 = ((float)x1 + ox) * sx; fy1 = ((float)y1 + oy) * sy;
        w = fx1 - fx0;
        h = fy1 - fy0;
        if (w <= 0.0f || h <= 0.0f) return;

        if (fx0 < 0.0f)  { u0 += (-fx0 / w) * 63.0f;         fx0 = 0.0f; }
        if (fx1 > max_x) { u1 -= ((fx1 - max_x) / w) * 63.0f; fx1 = max_x; }
        if (fy0 < 0.0f)  { v0 += (-fy0 / h) * 63.0f;         fy0 = 0.0f; }
        if (fy1 > max_y) { v1 -= ((fy1 - max_y) / h) * 63.0f; fy1 = max_y; }
    }
    if (fx1 <= fx0 || fy1 <= fy0) return;

    if (tex != s3d_last_tex) {
        pS3DTK->S3DTK_SetState(pS3DTK, S3DTK_TEXTUREACTIVE, (ULONG)tex);
        s3d_last_tex = tex;
    }
    if (s3d_last_alpha != S3DTK_ALPHATEXTURE) {
        pS3DTK->S3DTK_SetState(pS3DTK, S3DTK_ALPHABLENDING, S3DTK_ALPHATEXTURE);
        s3d_last_alpha = S3DTK_ALPHATEXTURE;
    }

    verts[0].X = fx0; verts[0].Y = fy0; verts[0].U = u0; verts[0].V = v0;
    verts[1].X = fx1; verts[1].Y = fy0; verts[1].U = u1; verts[1].V = v0;
    verts[2].X = fx1; verts[2].Y = fy1; verts[2].U = u1; verts[2].V = v1;
    verts[3].X = fx0; verts[3].Y = fy1; verts[3].U = u0; verts[3].V = v1;

    for (i = 0; i < 4; i++) {
        verts[i].Z = 0.0f;
        verts[i].W = 1.0f;
        verts[i].D = 0.0f;
        verts[i].R = 255;
        verts[i].G = 255;
        verts[i].B = 255;
        verts[i].A = 255;
        vptrs[i] = &verts[i];
    }

    pS3DTK->S3DTK_TriangleSet(pS3DTK, (ULONG *)vptrs, 4UL, S3DTK_TRIFAN);
}

void s3d_draw_flat(int color_idx, int nverts, g3s_point **vertbuf)
{
    S3DTK_VERTEX_TEX  verts[32];
    S3DTK_VERTEX_TEX *vptrs[32];
    s3d_clip_vtx      buf_a[32], buf_b[32];
    int i, nout;
    BYTE r, g, b;

    if (!S3d_active || !pS3DTK || nverts < 3) return;
    if (nverts > 24) nverts = 24;
    if (color_idx < 0 || color_idx > 255) color_idx = 0;

    r = (BYTE)(gr_palette[color_idx * 3 + 0] << 2);
    g = (BYTE)(gr_palette[color_idx * 3 + 1] << 2);
    b = (BYTE)(gr_palette[color_idx * 3 + 2] << 2);

    for (i = 0; i < nverts; i++) {
        g3s_point *p = vertbuf[i];
        float zf = (float)p->p3_vec.z / 65536.0f;
        if (zf <= 0.25f) return;
        {
            float ox, oy, sx, sy;
            s3d_get_xform(&ox, &oy, &sx, &sy);
            buf_a[i].x  = (((float)p->p3_sx / 65536.0f) + ox) * sx;
            buf_a[i].y  = (((float)p->p3_sy / 65536.0f) + oy) * sy;
        }
        buf_a[i].q  = 1.0f / zf;
        buf_a[i].uq = 0.0f;
        buf_a[i].vq = 0.0f;
        buf_a[i].l  = 255.0f;
    }

    nout = s3d_clip_edge(buf_a, nverts, buf_b, 0);
    nout = s3d_clip_edge(buf_b, nout,   buf_a, 1);
    nout = s3d_clip_edge(buf_a, nout,   buf_b, 2);
    nout = s3d_clip_edge(buf_b, nout,   buf_a, 3);
    if (nout < 3) return;

    if (s3d_last_tex != &s3d_white_surf) {
        pS3DTK->S3DTK_SetState(pS3DTK, S3DTK_TEXTUREACTIVE, (ULONG)&s3d_white_surf);
        s3d_last_tex = &s3d_white_surf;
    }
    if (s3d_last_alpha != S3DTK_ALPHAOFF) {
        pS3DTK->S3DTK_SetState(pS3DTK, S3DTK_ALPHABLENDING, S3DTK_ALPHAOFF);
        s3d_last_alpha = S3DTK_ALPHAOFF;
    }

    for (i = 0; i < nout; i++) {
        float w = (buf_a[i].q > 1e-6f) ? (1.0f / buf_a[i].q) : 1.0f;
        verts[i].X = buf_a[i].x;
        verts[i].Y = buf_a[i].y;
        verts[i].Z = 0.0f;
        verts[i].W = w;
        verts[i].U = 1.0f;
        verts[i].V = 1.0f;
        verts[i].D = 0.0f;
        verts[i].R = r;
        verts[i].G = g;
        verts[i].B = b;
        verts[i].A = 255;
        vptrs[i] = &verts[i];
    }

    if (nout > 32) nout = 32;
    pS3DTK->S3DTK_TriangleSet(pS3DTK, (ULONG *)vptrs, (ULONG)nout, S3DTK_TRIFAN);
}

void s3d_draw_flat_2d(int color_idx, int nverts, int *vert)
{
    S3DTK_VERTEX_TEX  verts[32];
    S3DTK_VERTEX_TEX *vptrs[32];
    s3d_clip_vtx      buf_a[32], buf_b[32];
    int i, nout;
    BYTE r, g, b;

    if (!S3d_active || !pS3DTK || !vert || nverts < 3) return;
    if (nverts > 24) nverts = 24;
    if (color_idx < 0 || color_idx > 255) color_idx = 0;

    r = (BYTE)(gr_palette[color_idx * 3 + 0] << 2);
    g = (BYTE)(gr_palette[color_idx * 3 + 1] << 2);
    b = (BYTE)(gr_palette[color_idx * 3 + 2] << 2);

    for (i = 0; i < nverts; i++) {
        {
            float ox, oy, sx, sy;
            s3d_get_xform(&ox, &oy, &sx, &sy);
            buf_a[i].x  = (((float)vert[i * 2 + 0] / 65536.0f) + ox) * sx;
            buf_a[i].y  = (((float)vert[i * 2 + 1] / 65536.0f) + oy) * sy;
        }
        buf_a[i].q  = 1.0f;
        buf_a[i].uq = 0.0f;
        buf_a[i].vq = 0.0f;
        buf_a[i].l  = 255.0f;
    }

    nout = s3d_clip_edge(buf_a, nverts, buf_b, 0);
    nout = s3d_clip_edge(buf_b, nout,   buf_a, 1);
    nout = s3d_clip_edge(buf_a, nout,   buf_b, 2);
    nout = s3d_clip_edge(buf_b, nout,   buf_a, 3);
    if (nout < 3) return;

    if (s3d_last_tex != &s3d_white_surf) {
        pS3DTK->S3DTK_SetState(pS3DTK, S3DTK_TEXTUREACTIVE, (ULONG)&s3d_white_surf);
        s3d_last_tex = &s3d_white_surf;
    }
    if (s3d_last_alpha != S3DTK_ALPHAOFF) {
        pS3DTK->S3DTK_SetState(pS3DTK, S3DTK_ALPHABLENDING, S3DTK_ALPHAOFF);
        s3d_last_alpha = S3DTK_ALPHAOFF;
    }

    for (i = 0; i < nout; i++) {
        verts[i].X = buf_a[i].x;
        verts[i].Y = buf_a[i].y;
        verts[i].Z = 0.0f;
        verts[i].W = 1.0f;
        verts[i].U = 1.0f;
        verts[i].V = 1.0f;
        verts[i].D = 0.0f;
        verts[i].R = r;
        verts[i].G = g;
        verts[i].B = b;
        verts[i].A = 255;
        vptrs[i] = &verts[i];
    }

    if (nout > 32) nout = 32;
    pS3DTK->S3DTK_TriangleSet(pS3DTK, (ULONG *)vptrs, (ULONG)nout, S3DTK_TRIFAN);
}


static void s3d_blit_cockpit(void)
{
    unsigned short *fb;
    int y, x;

    if (!pS3DTK || !s3d_vram_linear || !s3d_cockpit_active || s3d_endlevel_active) return;
    if (!s3d_pal_ready)
        s3d_build_palette15();

    s3d_wait_idle();
    fb = (unsigned short *)(s3d_vram_linear + s3d_surf[s3d_back_buf].sfOffset);

    {
        int dw = (s3d_cfg.width  > 0) ? s3d_cfg.width  : S3D_WIDTH;
        int dh = (s3d_cfg.height > 0) ? s3d_cfg.height : S3D_HEIGHT;
        for (y = 0; y < dh; y++) {
            int sy = (y * 200) / dh;
        unsigned char  *srow = s3d_cockpit_buf + sy * 320;
        unsigned short *drow = fb + y * dw;
        for (x = 0; x < dw; x++) {
            unsigned char c = srow[(x * 320) / dw];
            if (c != 255)
                drow[x] = s3d_pal15[c];
        }
    }
    }
}

static void s3d_blit_hud(void)
{
    grs_bitmap *bm;
    unsigned short *fb;
    int sw, sh, rs, y, x;

    if (!pS3DTK || !s3d_vram_linear || !grd_curcanv) return;
    bm = &grd_curcanv->cv_bitmap;
    if (!bm->bm_data || bm->bm_type != BM_LINEAR) return;

    sw = bm->bm_w;
    sh = bm->bm_h;
    rs = bm->bm_rowsize;
    if (sw <= 0 || sh <= 0 || rs < sw) return;

    if (!s3d_pal_ready)
        s3d_build_palette15();
    if (!s3d_pal_ready) return;

    s3d_wait_idle();
    fb = (unsigned short *)(s3d_vram_linear + s3d_surf[s3d_back_buf].sfOffset);

    {
        int dw = (s3d_cfg.width  > 0) ? s3d_cfg.width  : S3D_WIDTH;
        int dh = (s3d_cfg.height > 0) ? s3d_cfg.height : S3D_HEIGHT;
    if (sw == dw && sh == dh) {
        for (y = 0; y < dh; y++) {
            unsigned char  *srow = bm->bm_data + y * rs;
            unsigned short *drow = fb + y * dw;
            for (x = 0; x < dw; x++) {
                unsigned char c = srow[x];
                if (c != 255)
                    drow[x] = s3d_pal15[c];
            }
        }
    } else {
        for (y = 0; y < dh; y++) {
            int sy = (y * sh) / dh;
            unsigned char  *srow = bm->bm_data + sy * rs;
            unsigned short *drow = fb + y * dw;
            for (x = 0; x < dw; x++) {
                unsigned char c = srow[(x * sw) / dw];
                if (c != 255)
                    drow[x] = s3d_pal15[c];
            }
        }
    }
    }
}

static int s3d_endlevel_active;

void s3d_set_endlevel_active(int active)
{
    s3d_endlevel_active = active ? 1 : 0;
    if (s3d_endlevel_active) {
        s3d_cockpit_active = 0;
        s3d_last_tex = NULL;
        s3d_last_alpha = 0xFFFFFFFFUL;
    }
}

void s3d_end_frame(void)
{
    if (!S3d_active || !pS3DTK) return;
    if (!s3d_cockpit_active && !s3d_endlevel_active)
        s3d_blit_hud();
    if (!s3d_endlevel_active)
        s3d_blit_cockpit();
    pS3DTK->S3DTK_SetState(pS3DTK, S3DTK_DISPLAYSURFACE, (ULONG)&s3d_surf[s3d_back_buf]);
    s3d_wait_flip();
    {
        int nbufs = (s3d_cfg.buffer_count >= 2 && s3d_cfg.buffer_count <= 3) ? s3d_cfg.buffer_count : 2;
        s3d_back_buf = (s3d_back_buf + 1) % nbufs;
    }
}

void s3d_close(void)
{
    if (pS3DTK) {
        if (s3d_mode_set) {
            pS3DTK->S3DTK_SetState(pS3DTK, S3DTK_VIDEOMODE, s3d_old_mode);
            s3d_mode_set = 0;
        }
        S3DTK_DestroyRenderer((S3DTK_LPFUNCTIONLIST *)&pS3DTK);
        pS3DTK = NULL;
    }
    if (s3d_lib_inited) {
        S3DTK_ExitLib();
        s3d_lib_inited = 0;
    }
    if (S3d_active && s3d_frame_count > 0) {
        clock_t elapsed = (s3d_render_ticks > 0) ? s3d_render_ticks : (clock() - s3d_start_clock);
        double secs = (elapsed > 0) ? ((double)elapsed / (double)CLOCKS_PER_SEC) : 0.0;
        double fps  = (secs > 0.0) ? ((double)s3d_frame_count / secs) : 0.0;
        char fps_buf[128];
        sprintf(fps_buf, "S3D: Exit Frames=%lu Time=%.2fs AvgFPS=%.2f\n",
                s3d_frame_count, secs, fps);
        s3d_log_msg(fps_buf);
        s3d_frame_count = 0;
    }
    S3d_active = 0;
}

/* === W4DXR_S3D_VRAM_ALLOCATOR_V1 === */
#include <stdio.h>
#include <i86.h>

typedef struct {
    unsigned long total_vram;
    unsigned long reserved_bytes;
    unsigned long fb_bytes;
    unsigned long ui_bytes;
    unsigned long slot_bytes;
    unsigned long min_tex_bytes;
    unsigned long max_tex_bytes;
    int allow_triple_buffer;
} s3d_vram_req_t;

typedef struct {
    int buffer_count;
    int ui_resident;
    int tex_slots;
    unsigned long tex_bytes;
    unsigned long used_bytes;
} s3d_vram_plan_t;

typedef struct {
    int width;
    int height;
    unsigned short vbe_mode;
    unsigned long min_vram_bytes;
} s3d_mode_t;

s3d_cfg_t s3d_cfg = { 640, 480, 2, 2, 0, 256, 0, 0, { 0 } };
s3d_cli_opts_t s3d_cli_opts = { 0, 0, 0, -1, -1, 0 };

static const s3d_mode_t s3d_modes[] = {
    { 800, 600, 0x113, 4UL * 1024UL * 1024UL },
    { 640, 480, 0x110, 2UL * 1024UL * 1024UL },
    { 320, 240, 0x10F, 2UL * 1024UL * 1024UL }
};
#define S3D_NUM_MODES (int)(sizeof(s3d_modes) / sizeof(s3d_modes[0]))

static s3d_chip_t s3d_classify_device(unsigned short dev_id) {
    switch (dev_id) {
        case 0x5631: return S3D_CHIP_VIRGE_325;
        case 0x8A01: return S3D_CHIP_VIRGE_DX_GX;
        case 0x8A10: return S3D_CHIP_VIRGE_GX2;
        case 0x883D: return S3D_CHIP_VIRGE_VX;
        default:     return S3D_CHIP_OTHER_S3;
    }
}

int s3d_probe_virge_pci(s3d_pci_info_t *out) {
    static const unsigned short virge_ids[] = { 0x5631, 0x8A01, 0x8A10, 0x883D };
    union REGS r;
    unsigned i;

    if (!out) return 0;
    out->found = 0;
    out->vendor_id = 0x5333;
    out->device_id = 0;
    out->bus = 0;
    out->devfn = 0;
    out->chip = S3D_CHIP_NONE;

    /* PCI BIOS installation check: AX=B101h, DX='CP' (4350h) */
    r.w.ax = 0xB101;
    r.w.dx = 0x4350;
    int386(0x1A, &r, &r);
    if (r.h.ah != 0 || r.x.edx != 0x20494350UL) {
        return 0;
    }

    for (i = 0; i < sizeof(virge_ids) / sizeof(virge_ids[0]); i++) {
        r.w.ax = 0xB102; /* Find PCI Device */
        r.w.cx = virge_ids[i];
        r.w.dx = 0x5333;
        r.w.si = 0;
        int386(0x1A, &r, &r);
        if (r.h.ah == 0) {
            out->found = 1;
            out->vendor_id = 0x5333;
            out->device_id = virge_ids[i];
            out->bus = r.h.bh;
            out->devfn = r.h.bl;
            out->chip = s3d_classify_device(virge_ids[i]);
            return 1;
        }
    }
    return 0;
}

void s3d_set_res_override(int w, int h) {
    s3d_cli_opts.req_width = w;
    s3d_cli_opts.req_height = h;
    s3d_cli_opts.user_override = 1;
}

static unsigned long s3d_align_up(unsigned long v, unsigned long align) {
    return (v + align - 1UL) & ~(align - 1UL);
}

static int s3d_plan_vram(const s3d_vram_req_t *req, s3d_vram_plan_t *out) {
    const unsigned long align = 4096UL;
    unsigned long fb = s3d_align_up(req->fb_bytes, align);
    unsigned long ui = s3d_align_up(req->ui_bytes, align);
    unsigned long avail;

    if (req->total_vram <= req->reserved_bytes + (2UL * fb)) return 0;

    avail = req->total_vram - req->reserved_bytes - (2UL * fb);
    out->buffer_count = 2;

    if (req->allow_triple_buffer && avail >= fb + req->min_tex_bytes) {
        out->buffer_count = 3;
        avail -= fb;
    }

    if (ui > 0 && avail >= ui + req->min_tex_bytes) {
        out->ui_resident = 1;
        avail -= ui;
    } else {
        out->ui_resident = 0;
    }

    if (req->max_tex_bytes > 0 && avail > req->max_tex_bytes) {
        avail = req->max_tex_bytes;
    }

    out->tex_slots = (req->slot_bytes > 0) ? (int)(avail / req->slot_bytes) : 0;
    out->tex_bytes = (unsigned long)out->tex_slots * req->slot_bytes;
    out->used_bytes = req->reserved_bytes
                    + (unsigned long)out->buffer_count * fb
                    + (out->ui_resident ? ui : 0)
                    + out->tex_bytes;
    return 1;
}

static unsigned long s3d_detect_vram(void) {
    unsigned long vram = 0;
    if (pS3DTK) pS3DTK->S3DTK_GetState(pS3DTK, S3DTK_VIDEOMEMORYSIZE, (ULONG)&vram);
    if (vram > 0 && vram <= 64UL) vram *= 1024UL * 1024UL;
    if (vram < 1024UL * 1024UL || vram > 32UL * 1024UL * 1024UL) {
        vram = 2UL * 1024UL * 1024UL;
    }
    return vram;
}

static int s3d_pick_start_mode(unsigned long vram, const s3d_pci_info_t *pci) {
    int i;
    if (s3d_cli_opts.user_override) {
        for (i = 0; i < S3D_NUM_MODES; i++) {
            if (s3d_modes[i].width == s3d_cli_opts.req_width &&
                s3d_modes[i].height == s3d_cli_opts.req_height) {
                return i;
            }
        }
    }
    if (vram >= 8UL * 1024UL * 1024UL && pci->chip == S3D_CHIP_VIRGE_GX2) {
        return 0; /* 800x600 only auto-promoted on GX2 with 8MB+ */
    }
    for (i = 0; i < S3D_NUM_MODES; i++) {
        if (s3d_modes[i].width == 640 && s3d_modes[i].height == 480) return i;
    }
    return 0;
}

static void s3d_free_partial_surfaces(void) {
    /* Hook your S3DTK surface teardown helpers here and NULL handles. */
}

static int s3d_try_alloc_surfaces(const s3d_mode_t *m, const s3d_vram_plan_t *plan) {
    (void)m;
    (void)plan;
    return 1;
}

int s3d_init_with_vram(void) {
    s3d_pci_info_t pci;
    unsigned long vram;
    int start_idx, allow_triple, want_ui, idx;

    s3d_probe_virge_pci(&pci);
    vram = s3d_detect_vram();
    start_idx = s3d_pick_start_mode(vram, &pci);
    allow_triple = (s3d_cli_opts.req_buffers == 3) ||
                   (s3d_cli_opts.req_buffers == 0 && vram >= 4UL * 1024UL * 1024UL);
    want_ui = (s3d_cli_opts.req_ui_cache != 0);
    s3d_cfg.no_filter = (s3d_cli_opts.req_no_filter == 1) ? 1 : 0;

    for (idx = start_idx; idx < S3D_NUM_MODES; idx++) {
        const s3d_mode_t *m = &s3d_modes[idx];
        int triple_pass;
        for (triple_pass = allow_triple ? 1 : 0; triple_pass >= 0; triple_pass--) {
            int ui_pass;
            for (ui_pass = want_ui ? 1 : 0; ui_pass >= 0; ui_pass--) {
                s3d_vram_req_t req;
                s3d_vram_plan_t plan;

                req.total_vram          = vram;
                req.reserved_bytes      = 64UL * 1024UL;
                req.fb_bytes            = (unsigned long)m->width * m->height * 2UL;
                req.ui_bytes            = ui_pass ? (128UL * 1024UL) : 0UL;
                req.slot_bytes          = 64UL * 64UL * 2UL;
                req.min_tex_bytes       = 16UL * req.slot_bytes;
                req.max_tex_bytes       = 256UL * req.slot_bytes;
                req.allow_triple_buffer = triple_pass;

                if (!s3d_plan_vram(&req, &plan)) continue;
                if (s3d_cli_opts.req_buffers == 2 && plan.buffer_count != 2) continue;
                if (s3d_try_alloc_surfaces(m, &plan)) {
                    s3d_cfg.width        = m->width;
                    s3d_cfg.height       = m->height;
                    s3d_cfg.bpp_bytes    = 2;
                    s3d_cfg.buffer_count = plan.buffer_count;
                    s3d_cfg.ui_resident  = plan.ui_resident;
                    s3d_cfg.tex_slots    = plan.tex_slots;
                    s3d_cfg.vram_total   = vram;
                    s3d_cfg.pci          = pci;
                    printf("S3D: PCI %04X:%04X (%dx%dx15, %d buf, ui=%d, slots=%d)\n",
                           pci.vendor_id, pci.device_id, m->width, m->height,
                           plan.buffer_count, plan.ui_resident, plan.tex_slots);
                    return 1;
                }
                s3d_free_partial_surfaces();
            }
        }
    }
    return 0;
}

