#ifdef S3D_PROFILE
#define S3D_PROF_TIME() timer_get_fixed_seconds()
#else
#define S3D_PROF_TIME() (0L)
#endif

#include "timer.h"
#include <stdio.h>
#include <time.h>
/* === S3D_FPS_STATS === */
static unsigned long s3d_frame_count = 0;
static clock_t s3d_start_clock = 0;

static clock_t s3d_render_ticks = 0;
static clock_t s3d_last_frame_clock = 0;

/* === S3D_EARLY_LOG === */
void s3d_log_msg(const char *msg) {
#ifdef S3D_PROFILE
    FILE *fp = fopen("s3d.log", "a");
    if (fp) {
        fputs(msg, fp);
        fclose(fp);
    }
#else
    (void)msg;
#endif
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
#define S3D_HTAB_SIZE 512
#define S3D_HTAB_MASK (S3D_HTAB_SIZE - 1)
static s3d_tex_slot  s3d_tex_cache[S3D_MAX_TEX_SLOTS];
static short         s3d_htab_head[S3D_HTAB_SIZE];
static short         s3d_htab_next[S3D_MAX_TEX_SLOTS];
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
static int            s3d_flip_pending    = 0;
static long           s3d_prof_frames     = 0;
static fix            s3d_prof_t_last_end = 0;
static fix            s3d_prof_t_begin    = 0;
static fix            s3d_prof_t_draw0    = 0;
static double         s3d_prof_game_ms    = 0.0;
static double         s3d_prof_clear_ms   = 0.0;
static double         s3d_prof_draw_ms    = 0.0;
static double         s3d_prof_flip_ms    = 0.0;
static double         s3d_prof_tri_ms     = 0.0;
static double         s3d_prof_blit_ms    = 0.0;
static long           s3d_prof_tri_calls  = 0;
static double         s3d_prof_tex_ms     = 0.0;
static long           s3d_prof_tex_calls  = 0;
static long           s3d_prof_tex_up     = 0;
static double         s3d_prof_hud_ms     = 0.0;
static double         s3d_prof_cp_ms      = 0.0;



static void s3d_build_palette15(void)
{
    int i;
    for (i = 0; i < 255; i++) {
        unsigned short r = (unsigned short)(gr_palette[i * 3 + 0] >> 1);
        unsigned short g = (unsigned short)(gr_palette[i * 3 + 1] >> 1);
        unsigned short b = (unsigned short)(gr_palette[i * 3 + 2] >> 1);
        s3d_pal15[i] = (unsigned short)(0x8000U | (r << 10) | (g << 5) | b);
    }
    /* Index 254 (SUPER_TRANSPARENT) & 255 (TRANSPARENCY_COLOR): alpha bit = 0 */
    s3d_pal15[254] = 0x0000U;
    s3d_pal15[255] = 0x0000U;
    s3d_pal_ready = 1;
}

void s3d_flush_textures(void)
{
    int i;
    for (i = 0; i < S3D_HTAB_SIZE; i++) {
        s3d_htab_head[i] = -1;
    }
    for (i = 0; i < S3D_MAX_TEX_SLOTS; i++) {
        s3d_tex_cache[i].in_use = 0;
        s3d_tex_cache[i].src_hash = 0;
        s3d_htab_next[i] = -1;
    }
    s3d_tex_next_slot = 0;
    s3d_pal_ready = 0;
    s3d_last_tex = NULL;
    s3d_last_alpha = 0xFFFFFFFFUL;
}

static double s3d_prof_wait_ms = 0.0;

static void s3d_wait_idle(void)
{
    ULONG dummy = 0;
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
for (i = 0; i < total; i += 13) {
    h ^= (ULONG)p[i];
    h *= 16777619UL;
}
h ^= ((ULONG)bw << 16) ^ (ULONG)bh;
    return h ? h : 1UL;
}

static S3DTK_SURFACE * s3d_get_texture_impl(grs_bitmap *bp, void *tex_key) {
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
        if (tex_key)
            key_hash ^= ((ULONG)tex_key * 2654435761UL);

        /* O(1) hash-bucket hit check (guard against hash aliasing) */
        {
            unsigned int bucket = (unsigned int)(key_hash & S3D_HTAB_MASK);
            for (i = s3d_htab_head[bucket]; i >= 0; i = s3d_htab_next[i]) {
                if (s3d_tex_cache[i].in_use &&
                    s3d_tex_cache[i].src_hash == key_hash &&
                    s3d_tex_cache[i].bm_w == bp->bm_w &&
                    s3d_tex_cache[i].bm_h == bp->bm_h &&
                    s3d_tex_cache[i].bm_rowsize == bp->bm_rowsize &&
                    s3d_tex_cache[i].bm_flags == bp->bm_flags) {
                    return &s3d_tex_cache[i].surf;
                }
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

        if (s3d_tex_cache[slot].in_use) {
            unsigned int old_b = (unsigned int)(s3d_tex_cache[slot].src_hash & S3D_HTAB_MASK);
            short *pp = &s3d_htab_head[old_b];
            while (*pp >= 0) {
                if (*pp == slot) {
                    *pp = s3d_htab_next[slot];
                    break;
                }
                pp = &s3d_htab_next[*pp];
            }
        }
        s3d_tex_cache[slot].in_use   = 1;
        s3d_prof_tex_up++;
        if (s3d_last_tex == &s3d_tex_cache[slot].surf)
            s3d_last_tex = NULL;
        s3d_tex_cache[slot].src_hash   = key_hash;
        {
            unsigned int new_b = (unsigned int)(key_hash & S3D_HTAB_MASK);
            s3d_htab_next[slot] = s3d_htab_head[new_b];
            s3d_htab_head[new_b] = (short)slot;
        }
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

static S3DTK_SURFACE * s3d_get_texture(grs_bitmap *bp, void *tex_key)
{
    return s3d_get_texture_impl(bp, tex_key);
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
    rend_init.initFlags = S3DTK_FORMAT_FLOAT;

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
    s3d_flip_pending = 0;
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
    {
        fix t0 = S3D_PROF_TIME();
        if (s3d_prof_t_last_end != 0)
            s3d_prof_game_ms += ((double)(t0 - s3d_prof_t_last_end) / 65536.0) * 1000.0;
        s3d_prof_t_begin = t0;
    }
    if (s3d_endlevel_active || s3d_cockpit_hole_x > 0 || s3d_cockpit_hole_y > 0 || (grd_curcanv && grd_curcanv->cv_bitmap.bm_y > 0)) {
        S3DTK_RECTAREA rc;
        rc.left   = 0;
        rc.top    = 0;
        rc.right  = (s3d_cfg.width  > 0) ? s3d_cfg.width  : S3D_WIDTH;
        rc.bottom = (s3d_cfg.height > 0) ? s3d_cfg.height : S3D_HEIGHT;
        pS3DTK->S3DTK_RectFill(pS3DTK, &s3d_surf[s3d_back_buf], &rc, 0UL);
    }
    {
        fix t1 = S3D_PROF_TIME();
        s3d_prof_clear_ms += ((double)(t1 - s3d_prof_t_begin) / 65536.0) * 1000.0;
        s3d_prof_t_draw0 = t1;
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
extern int Rear_view;
static void s3d_get_xform(float *ox, float *oy, float *sx, float *sy)
{
    float dw = (float)(s3d_cfg.width  > 0 ? s3d_cfg.width  : S3D_WIDTH);
    float dh = (float)(s3d_cfg.height > 0 ? s3d_cfg.height : S3D_HEIGHT);
    {
        extern int Cockpit_mode;
        if ((s3d_endlevel_active || (Rear_view && Cockpit_mode == 2)) && grd_curcanv && grd_curcanv->cv_bitmap.bm_w > 0 && grd_curcanv->cv_bitmap.bm_h > 0) {
            *ox = 0.0f;
            *oy = 0.0f;
            *sx = dw / (float)grd_curcanv->cv_bitmap.bm_w;
            *sy = dh / (float)grd_curcanv->cv_bitmap.bm_h;
            return;
        }
    }
    if (0) {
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

static int s3d_cp_solid_top_y = 0;
static int s3d_cp_drawn_this_frame = 0;
static int s3d_cp_invalidate = 1;

static int s3d_clip_edge(const s3d_clip_vtx *in, int nin, s3d_clip_vtx *out, int edge)
{
    int i, nout = 0;
    if (nin < 3) return 0;

    for (i = 0; i < nin; i++) {
        const s3d_clip_vtx *a = &in[i];
        const s3d_clip_vtx *b = &in[(i + 1) % nin];
        float da, db;

        {
            float max_x = (float)(s3d_cfg.width  > 0 ? s3d_cfg.width  : S3D_WIDTH)  - 0.01f;
            float max_y = (float)((!Rear_view && s3d_cp_solid_top_y > 0) ? s3d_cp_solid_top_y : (s3d_cfg.height > 0 ? s3d_cfg.height : S3D_HEIGHT)) - 0.01f;
            switch (edge) {
                case 0: da = a->x;          db = b->x;          break; /* X >= 0 */
                case 1: da = max_x - a->x;  db = max_x - b->x;  break; /* X <= max_x */
                case 2: da = a->y;          db = b->y;          break; /* Y >= 0 */
                default: da = max_y - a->y; db = max_y - b->y;  break; /* Y <= max_y */
            }
        }

        {
            float max_x = (float)(s3d_cfg.width  > 0 ? s3d_cfg.width  : S3D_WIDTH)  - 0.01f;
            float max_y = (float)((!Rear_view && s3d_cp_solid_top_y > 0) ? s3d_cp_solid_top_y : (s3d_cfg.height > 0 ? s3d_cfg.height : S3D_HEIGHT)) - 0.01f;
            if (da >= 0.0f) {
                if (nout < 32) out[nout++] = *a;
                if (db < 0.0f && nout < 32) {
                    float t = da / (da - db);
                    float nx = a->x + t * (b->x - a->x);
                    float ny = a->y + t * (b->y - a->y);
                    if (edge == 0) nx = 0.0f;
                    else if (edge == 1) nx = max_x;
                    else if (edge == 2) ny = 0.0f;
                    else ny = max_y;
                    out[nout].x  = nx;
                    out[nout].y  = ny;
                    out[nout].q  = a->q  + t * (b->q  - a->q);
                    out[nout].uq = a->uq + t * (b->uq - a->uq);
                    out[nout].vq = a->vq + t * (b->vq - a->vq);
                    out[nout].l  = a->l  + t * (b->l  - a->l);
                    nout++;
                }
            } else if (db >= 0.0f && nout < 32) {
                float t = da / (da - db);
                float nx = a->x + t * (b->x - a->x);
                float ny = a->y + t * (b->y - a->y);
                if (edge == 0) nx = 0.0f;
                else if (edge == 1) nx = max_x;
                else if (edge == 2) ny = 0.0f;
                else ny = max_y;
                out[nout].x  = nx;
                out[nout].y  = ny;
                out[nout].q  = a->q  + t * (b->q  - a->q);
                out[nout].uq = a->uq + t * (b->uq - a->uq);
                out[nout].vq = a->vq + t * (b->vq - a->vq);
                out[nout].l  = a->l  + t * (b->l  - a->l);
                nout++;
            }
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

    /* Integer pre-pass: reject behind-camera polygons and find 16.16 UV floor */
    {
        fix min_u_fix = vertbuf[0]->p3_u;
        fix min_v_fix = vertbuf[0]->p3_v;
        fix base_u_fix, base_v_fix;
        float ox, oy, sx, sy;
        float max_x = (float)(s3d_cfg.width  > 0 ? s3d_cfg.width  : S3D_WIDTH)  - 0.01f;
        float max_y = (float)((!Rear_view && s3d_cp_solid_top_y > 0) ? s3d_cp_solid_top_y : (s3d_cfg.height > 0 ? s3d_cfg.height : S3D_HEIGHT)) - 0.01f;
        int need_clip = 0;
        int no_light = (bp->bm_flags & BM_FLAG_NO_LIGHTING) != 0;
        const float inv65536 = (1.0f / 65536.0f);
        const float inv1024  = (64.0f / 65536.0f);

        int need_zclip = 0;
        for (i = 0; i < nverts; i++) {
            g3s_point *p = vertbuf[i];
            if (p->p3_vec.z < 3277 ||
                p->p3_sx > (2048 << 16) || p->p3_sx < -(2048 << 16) ||
                p->p3_sy > (2048 << 16) || p->p3_sy < -(2048 << 16))
                need_zclip = 1;
            if (p->p3_u < min_u_fix) min_u_fix = p->p3_u;
            if (p->p3_v < min_v_fix) min_v_fix = p->p3_v;
        }

        base_u_fix = min_u_fix & ~0xFFFF;
        base_v_fix = min_v_fix & ~0xFFFF;
        (void)min_u; (void)min_v; (void)base_u; (void)base_v;

        s3d_get_xform(&ox, &oy, &sx, &sy);

        if (need_zclip) {
            /* 3D near-plane clip against z = 0.25f so close corners never vanish or overflow */
            float cx[32], cy[32], cz[32], cu[32], cv[32], cl[32];
            int nz = 0;
            const float znear = 0.05f;
            float cw2 = (grd_curcanv ? (float)grd_curcanv->cv_bitmap.bm_w * 0.5f : 160.0f);
            float ch2 = (grd_curcanv ? (float)grd_curcanv->cv_bitmap.bm_h * 0.5f : 100.0f);

            for (i = 0; i < nverts; i++) {
                g3s_point *p0 = vertbuf[i];
                g3s_point *p1 = vertbuf[(i + 1 == nverts) ? 0 : (i + 1)];
                float z0 = (float)p0->p3_vec.z * inv65536;
                float z1 = (float)p1->p3_vec.z * inv65536;
                int in0 = (z0 >= znear);
                int in1 = (z1 >= znear);
                float x0 = (float)p0->p3_vec.x * inv65536;
                float y0 = (float)p0->p3_vec.y * inv65536;
                float u0 = (float)(p0->p3_u - base_u_fix) * inv1024;
                float v0 = (float)(p0->p3_v - base_v_fix) * inv1024;
                float l0 = no_light ? 255.0f : (float)(p0->p3_l >> 8);
                if (l0 < 0.0f) l0 = 0.0f; else if (l0 > 255.0f) l0 = 255.0f;

                if (in0 && nz < 30) {
                    cx[nz] = x0; cy[nz] = y0; cz[nz] = z0;
                    cu[nz] = u0; cv[nz] = v0; cl[nz] = l0;
                    nz++;
                }
                if (in0 != in1 && nz < 30) {
                    float t = (znear - z0) / (z1 - z0);
                    float x1 = (float)p1->p3_vec.x * inv65536;
                    float y1 = (float)p1->p3_vec.y * inv65536;
                    float u1 = (float)(p1->p3_u - base_u_fix) * inv1024;
                    float v1 = (float)(p1->p3_v - base_v_fix) * inv1024;
                    float l1 = no_light ? 255.0f : (float)(p1->p3_l >> 8);
                    if (l1 < 0.0f) l1 = 0.0f; else if (l1 > 255.0f) l1 = 255.0f;
                    cx[nz] = x0 + t * (x1 - x0);
                    cy[nz] = y0 + t * (y1 - y0);
                    cz[nz] = znear;
                    cu[nz] = u0 + t * (u1 - u0);
                    cv[nz] = v0 + t * (v1 - v0);
                    cl[nz] = l0 + t * (l1 - l0);
                    nz++;
                }
            }
            if (nz < 3) return;
            for (i = 0; i < nz; i++) {
                float iz = 1.0f / cz[i];
                float fx = cw2 + (cx[i] * cw2) * iz;
                float fy = ch2 - (cy[i] * ch2) * iz;
                buf_a[i].x  = (fx + ox) * sx;
                buf_a[i].y  = (fy + oy) * sy;
                buf_a[i].q  = iz;
                buf_a[i].uq = cu[i] * iz;
                buf_a[i].vq = cv[i] * iz;
                buf_a[i].l  = cl[i];
            }
            nverts = nz;
            need_clip = 2; /* already populated buf_a q/uq/vq/l */
        } else {
            for (i = 0; i < nverts; i++) {
                g3s_point *p = vertbuf[i];
                float vx = ((float)p->p3_sx * inv65536 + ox) * sx;
                float vy = ((float)p->p3_sy * inv65536 + oy) * sy;
                buf_a[i].x = vx;
                buf_a[i].y = vy;
                if (vx < 0.0f || vx > max_x || vy < 0.0f || vy > max_y)
                    need_clip = 1;
            }
        }

        if (!need_clip) {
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

            nout = nverts;
            for (i = 0; i < nout; i++) {
                g3s_point *p = vertbuf[i];
                float w  = (float)p->p3_vec.z * inv65536;
                float uu = (float)(p->p3_u - base_u_fix) * inv1024;
                float vv = (float)(p->p3_v - base_v_fix) * inv1024;
                if (w < 0.05f) w = 0.05f;
                else if (w > 4096.0f) w = 4096.0f;
                if (uu < -2048.0f) uu = -2048.0f;
                else if (uu > 2048.0f) uu = 2048.0f;
                if (vv < -2048.0f) vv = -2048.0f;
                else if (vv > 2048.0f) vv = 2048.0f;

                if (no_light) {
                    light = 255;
                } else {
                    light = (int)(p->p3_l >> 8);
                    if (light < 0)   light = 0;
                    else if (light > 255) light = 255;
                }

                verts[i].X = buf_a[i].x;
                verts[i].Y = buf_a[i].y;
                verts[i].Z = 0.0f;
                verts[i].W = w;
                verts[i].U = uu;
                verts[i].V = vv;
                verts[i].D = 0.0f;
                verts[i].R = (BYTE)light;
                verts[i].G = (BYTE)light;
                verts[i].B = (BYTE)light;
                verts[i].A = 255;
                vptrs[i] = &verts[i];
            }
        } else {
            if (need_clip == 1) for (i = 0; i < nverts; i++) {
                g3s_point *p = vertbuf[i];
                float q, u, v;
                zf = (float)p->p3_vec.z * inv65536;
                if (zf < 0.05f) zf = 0.05f;
                else if (zf > 4096.0f) zf = 4096.0f;
                q  = 1.0f / zf;
                u  = (float)(p->p3_u - base_u_fix) * inv1024;
                v  = (float)(p->p3_v - base_v_fix) * inv1024;
                if (no_light) {
                    light = 255;
                } else {
                    light = (int)(p->p3_l >> 8);
                    if (light < 0)   light = 0;
                    else if (light > 255) light = 255;
                }
                buf_a[i].q  = q;
                buf_a[i].uq = u * q;
                buf_a[i].vq = v * q;
                buf_a[i].l  = (float)light;
            }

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
                if (w < 0.05f) w = 0.05f;
                else if (w > 4096.0f) w = 4096.0f;
                if (lv < 0) lv = 0;
                else if (lv > 255) lv = 255;

                verts[i].X = buf_a[i].x;
                verts[i].Y = buf_a[i].y;
                verts[i].Z = 0.0f;
                {
                    float uu = buf_a[i].uq * w;
                    float vv = buf_a[i].vq * w;
                    if (w < 0.05f) w = 0.05f;
                    else if (w > 4096.0f) w = 4096.0f;
                    if (uu < -2048.0f) uu = -2048.0f;
                    else if (uu >  2048.0f) uu =  2048.0f;
                    if (vv < -2048.0f) vv = -2048.0f;
                    else if (vv >  2048.0f) vv =  2048.0f;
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
        }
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
        float max_x = (float)(s3d_cfg.width  > 0 ? s3d_cfg.width  : S3D_WIDTH)  - 0.01f;
        float max_y = (float)((!Rear_view && s3d_cp_solid_top_y > 0) ? s3d_cp_solid_top_y : (s3d_cfg.height > 0 ? s3d_cfg.height : S3D_HEIGHT)) - 0.01f;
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


static void s3d_blit_cockpit_hud_msgs(unsigned short *fb, int dw, int dh)
{
    extern int HUD_nmessages, hud_first;
    extern char HUD_messages[4][155];
    extern grs_font *Gamefonts[];
    static unsigned char msg_buf[640 * 64];
    grs_canvas c, *prev = grd_curcanv;
    grs_font *fnt = Gamefonts[4] ? Gamefonts[4] : Gamefonts[0];
    int i, y = 2, max_y = 0, bw = (dw < 640) ? dw : 640;
    int y_off = 12;

    if (!fb || HUD_nmessages < 1 || !fnt || dh < 80) return;
    if (HUD_nmessages > 4) HUD_nmessages = 4;

    memset(msg_buf, 255, sizeof(msg_buf));
    gr_init_canvas(&c, msg_buf, BM_LINEAR, bw, 64);
    gr_set_current_canvas(&c);
    gr_set_curfont(fnt);
    gr_set_fontcolor(1, 255);

    for (i = 0; i < HUD_nmessages; i++) {
        int n = (hud_first + i) % 4;
        int w = 0, h = 0, aw = 0;
        const char *msg = HUD_messages[n];
        if (!msg || !msg[0]) continue;
        gr_get_string_size((char *)msg, &w, &h, &aw);
        if (w <= 0) w = (int)strlen(msg) * 6;
        if (y + (h > 0 ? h : 7) >= 64) break;
        gr_printf((bw - w) / 2, y, "%s", msg);
        y += (h > 0 ? h : 7) + 1;
        max_y = y;
    }
    gr_set_current_canvas(prev);

    if (max_y > 64) max_y = 64;
    for (y = 0; y < max_y; y++) {
        unsigned char *sr = msg_buf + y * bw;
        unsigned short *dr = fb + (y + y_off) * dw;
        int x;
        for (x = 0; x < bw; x++) {
            if (sr[x] != 255) dr[x] = 0x03E0; /* crisp RGB555 green */
        }
    }
}

static void s3d_blit_cockpit(void)
{
    unsigned short *fb;
    int y, x;
    static int cached_dw = 0, cached_dh = 0;
    static int x_scale_cp[2048];
    static int y_scale_cp[2048];

    if (!pS3DTK || !s3d_vram_linear || !s3d_cockpit_active || s3d_endlevel_active) return;
    if (!s3d_pal_ready)
        s3d_build_palette15();

    s3d_wait_idle();
    fb = (unsigned short *)(s3d_vram_linear + s3d_surf[s3d_back_buf].sfOffset);

    {
        int dw = (s3d_cfg.width  > 0) ? s3d_cfg.width  : S3D_WIDTH;
        int dh = (s3d_cfg.height > 0) ? s3d_cfg.height : S3D_HEIGHT;
        if (dw > 2048) dw = 2048;
        if (dh > 2048) dh = 2048;

        if (dw != cached_dw || dh != cached_dh) {
            for (x = 0; x < dw; x++)
                x_scale_cp[x] = (x * 320) / dw;
            for (y = 0; y < dh; y++)
                y_scale_cp[y] = (y * 200) / dh;
            cached_dw = dw;
            cached_dh = dh;
        }

        {
        static ULONG linebuf[320];
        static unsigned char cp_shadow[320 * 200];
        static unsigned char cp_buf_dirty[3][200];
        static int cp_shadow_valid = 0;
        static int cp_solid_top_sy = 200;

        int bidx = (s3d_back_buf >= 0 && s3d_back_buf < 3) ? s3d_back_buf : 0;
        int last_sy = -1;
        int last_sy_empty = 0;
        int last_sy_solid = 0;
        int last_sy_skip  = 0;



        if (dw == 640 && !Rear_view) {
            int sy_scan, new_top_sy = 200;
            for (sy_scan = 199; sy_scan >= 0; sy_scan--) {
                ULONG *r32 = (ULONG *)(s3d_cockpit_buf + sy_scan * 320);
                int k, has_t = 0;
                for (k = 0; k < 80; k++) {
                    ULONG v = r32[k];
                    ULONG inv = ~v;
                    if (v == 0xFFFFFFFFUL || (((inv - 0x01010101UL) & ~inv & 0x80808080UL) != 0)) {
                        has_t = 1;
                        break;
                    }
                }
                if (has_t) break;
                new_top_sy = sy_scan;
            }
            s3d_cp_drawn_this_frame = 1;
            if (!cp_shadow_valid || s3d_cp_invalidate || new_top_sy != cp_solid_top_sy) {
                s3d_cp_invalidate = 0;
                cp_solid_top_sy = new_top_sy;
                if (new_top_sy < 200) {
                    int ty = dh;
                    for (y = 0; y < dh; y++) {
                        if (y_scale_cp[y] >= new_top_sy) { ty = y; break; }
                    }
                    s3d_cp_solid_top_y = ty;
                } else {
                    s3d_cp_solid_top_y = 0;
                }
                memset(cp_buf_dirty, 1, sizeof(cp_buf_dirty));
                memcpy(cp_shadow, s3d_cockpit_buf, 320 * 200);
                cp_shadow_valid = 1;
            } else if (cp_solid_top_sy < 200) {
                for (sy_scan = cp_solid_top_sy; sy_scan < 200; sy_scan++) {
                    if (memcmp(s3d_cockpit_buf + sy_scan * 320, cp_shadow + sy_scan * 320, 320) != 0) {
                        memcpy(cp_shadow + sy_scan * 320, s3d_cockpit_buf + sy_scan * 320, 320);
                        cp_buf_dirty[0][sy_scan] = 1;
                        cp_buf_dirty[1][sy_scan] = 1;
                        cp_buf_dirty[2][sy_scan] = 1;
                    }
                }
            }
        } else {
            s3d_cp_solid_top_y = 0;
            cp_solid_top_sy = 200;
            s3d_cp_invalidate = 1;
        }

        for (y = 0; y < dh; y++) {
            int sy = y_scale_cp[y];
            unsigned char  *srow = s3d_cockpit_buf + sy * 320;
            unsigned short *drow = fb + y * dw;
            int has_opaque = 0;

            /* always blit solid rows to prevent multi-buffer black bands */

            if (sy == last_sy) {
                if (last_sy_empty || last_sy_skip)
                    continue;
                if (dw == 640 && last_sy_solid) {
                    memcpy(drow, linebuf, 1280);
                    continue;
                }
            }

            if (dw == 640) {
                ULONG *srow32 = (ULONG *)srow;
                ULONG *drow32 = (ULONG *)drow;

                if (sy != last_sy) {
                    int any_opaque = 0;
                    int any_transp = 0;
                    for (x = 0; x < 80; x++) {
                        ULONG v = srow32[x];
                        if (v == 0xFFFFFFFFUL) {
                            any_transp = 1;
                        } else {
                            ULONG inv = ~v;
                            any_opaque = 1;
                            if (((inv - 0x01010101UL) & ~inv & 0x80808080UL) != 0)
                                any_transp = 1;
                        }
                    }
                    last_sy = sy;
                    last_sy_empty = !any_opaque;
                    last_sy_solid = (any_opaque && !any_transp);
                    if (last_sy_empty)
                        continue;
                    if (last_sy_solid) {
                        for (x = 0; x < 320; x++) {
                            ULONG p15 = (ULONG)s3d_pal15[srow[x]];
                            linebuf[x] = (p15 << 16) | p15;
                        }
                        memcpy(drow, linebuf, 1280);
                        continue;
                    }
                }

                for (x = 0; x < 80; x++) {
                    ULONG v = srow32[x];
                    if (v != 0xFFFFFFFFUL) {
                        int base = x << 2;
                        unsigned char c0 = (unsigned char)(v & 0xFFU);
                        unsigned char c1 = (unsigned char)((v >> 8) & 0xFFU);
                        unsigned char c2 = (unsigned char)((v >> 16) & 0xFFU);
                        unsigned char c3 = (unsigned char)(v >> 24);
                        if (c0 != 255 && c1 != 255 && c2 != 255 && c3 != 255) {
                            ULONG p0 = (ULONG)s3d_pal15[c0];
                            ULONG p1 = (ULONG)s3d_pal15[c1];
                            ULONG p2 = (ULONG)s3d_pal15[c2];
                            ULONG p3 = (ULONG)s3d_pal15[c3];
                            drow32[base + 0] = (p0 << 16) | p0;
                            drow32[base + 1] = (p1 << 16) | p1;
                            drow32[base + 2] = (p2 << 16) | p2;
                            drow32[base + 3] = (p3 << 16) | p3;
                        } else {
                            if (c0 != 255) { ULONG p15 = (ULONG)s3d_pal15[c0]; drow32[base + 0] = (p15 << 16) | p15; }
                            if (c1 != 255) { ULONG p15 = (ULONG)s3d_pal15[c1]; drow32[base + 1] = (p15 << 16) | p15; }
                            if (c2 != 255) { ULONG p15 = (ULONG)s3d_pal15[c2]; drow32[base + 2] = (p15 << 16) | p15; }
                            if (c3 != 255) { ULONG p15 = (ULONG)s3d_pal15[c3]; drow32[base + 3] = (p15 << 16) | p15; }
                        }
                    }
                }
            } else if (dw == 512) {
                ULONG *srow32 = (ULONG *)srow;
                for (x = 0; x < 80; x++) {
                    if (srow32[x] != 0xFFFFFFFFUL) {
                        has_opaque = 1;
                        break;
                    }
                }
                if (!has_opaque)
                    continue;

                {
                    ULONG *drow32 = (ULONG *)drow;
                    for (x = 0; x < 512; x += 2) {
                        unsigned char c0 = srow[x_scale_cp[x]];
                        unsigned char c1 = srow[x_scale_cp[x + 1]];
                        if (c0 != 255 && c1 != 255) {
                            drow32[x >> 1] = ((ULONG)s3d_pal15[c1] << 16) | (ULONG)s3d_pal15[c0];
                        } else {
                            if (c0 != 255) drow[x]     = s3d_pal15[c0];
                            if (c1 != 255) drow[x + 1] = s3d_pal15[c1];
                        }
                    }
                }
            } else {
                ULONG *srow32 = (ULONG *)srow;
                for (x = 0; x < 80; x++) {
                    if (srow32[x] != 0xFFFFFFFFUL) {
                        has_opaque = 1;
                        break;
                    }
                }
                if (!has_opaque)
                    continue;

                for (x = 0; x < dw; x++) {
                    unsigned char c = srow[x_scale_cp[x]];
                    if (c != 255)
                        drow[x] = s3d_pal15[c];
                }
            }
        }
        if (dw == 640 && cp_solid_top_sy < 200)
            memset(&cp_buf_dirty[bidx][cp_solid_top_sy], 0, (size_t)(200 - cp_solid_top_sy));
        }
    }
}

static void s3d_blit_hud(void)
{
    grs_bitmap *bm;
    unsigned short *fb;
    int sw, sh, rs, y, x;
    static int cached_sw = 0, cached_sh = 0, cached_dw = 0, cached_dh = 0;
    static int x_scale_hud[2048];
    static int y_scale_hud[2048];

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
        if (dw > 2048) dw = 2048;
        if (dh > 2048) dh = 2048;

        if (sw == dw && sh == dh) {
            int dw4 = dw >> 2;
            for (y = 0; y < dh; y++) {
                unsigned char  *srow = bm->bm_data + y * rs;
                unsigned short *drow = fb + y * dw;
                ULONG *srow32 = (ULONG *)srow;
                for (x = 0; x < dw4; x++) {
                    ULONG v = srow32[x];
                    if (v != 0xFFFFFFFFUL) {
                        int base = x << 2;
                        unsigned char c0 = (unsigned char)(v & 0xFFU);
                        unsigned char c1 = (unsigned char)((v >> 8) & 0xFFU);
                        unsigned char c2 = (unsigned char)((v >> 16) & 0xFFU);
                        unsigned char c3 = (unsigned char)(v >> 24);
                        if (c0 != 255) drow[base + 0] = s3d_pal15[c0];
                        if (c1 != 255) drow[base + 1] = s3d_pal15[c1];
                        if (c2 != 255) drow[base + 2] = s3d_pal15[c2];
                        if (c3 != 255) drow[base + 3] = s3d_pal15[c3];
                    }
                }
                for (x = dw4 << 2; x < dw; x++) {
                    unsigned char c = srow[x];
                    if (c != 255)
                        drow[x] = s3d_pal15[c];
                }
            }
        } else {
            int last_sy = -1;
            int last_sy_empty = 0;
            int sw4 = sw >> 2;

            if (sw != cached_sw || sh != cached_sh || dw != cached_dw || dh != cached_dh) {
                for (x = 0; x < dw; x++)
                    x_scale_hud[x] = (x * sw) / dw;
                for (y = 0; y < dh; y++)
                    y_scale_hud[y] = (y * sh) / dh;
                cached_sw = sw;
                cached_sh = sh;
                cached_dw = dw;
                cached_dh = dh;
            }

            if (sw == 320 && dw == 640) {
                int msg_rows = (sh < 35) ? sh : 35;
                int sy_m;
                for (sy_m = 0; sy_m < msg_rows; sy_m++) {
                    unsigned char  *srow = bm->bm_data + sy_m * rs;
                    unsigned short *drow = fb + (6 + sy_m) * dw;
                    ULONG *srow32 = (ULONG *)srow;
                    int gx;
                    for (gx = 0; gx < 80; gx++) {
                        ULONG v = srow32[gx];
                        if (v != 0xFFFFFFFFUL) {
                            int b = gx << 2;
                            int k;
                            for (k = 0; k < 4; k++) {
                                unsigned char c = (unsigned char)((v >> (k << 3)) & 0xFFU);
                                if (c != 255) {
                                    int sx = b + k;
                                    int dx = (sx < 56) ? (6 + sx) : ((sx >= 264) ? (314 + sx) : (160 + sx));
                                    drow[dx] = s3d_pal15[c];
                                }
                            }
                        }
                    }
                }
            }

            for (y = 0; y < dh; y++) {
                int sy = y_scale_hud[y];
                unsigned char  *srow = bm->bm_data + sy * rs;
                unsigned short *drow = fb + y * dw;

                if (sw == 320 && dw == 640 && sy < 35)
                    continue;

                if (sy == last_sy && last_sy_empty)
                    continue;

                if (sw == 320 && dw == 640) {
                    ULONG *srow32 = (ULONG *)srow;
                    ULONG *drow32 = (ULONG *)drow;
                    int any_opaque = 0;
                    for (x = 0; x < 80; x++) {
                        ULONG v = srow32[x];
                        if (v != 0xFFFFFFFFUL) {
                            int base = x << 2;
                            unsigned char c0 = (unsigned char)(v & 0xFFU);
                            unsigned char c1 = (unsigned char)((v >> 8) & 0xFFU);
                            unsigned char c2 = (unsigned char)((v >> 16) & 0xFFU);
                            unsigned char c3 = (unsigned char)(v >> 24);
                            any_opaque = 1;
                            if (c0 != 255) { ULONG p15 = (ULONG)s3d_pal15[c0]; drow32[base + 0] = (p15 << 16) | p15; }
                            if (c1 != 255) { ULONG p15 = (ULONG)s3d_pal15[c1]; drow32[base + 1] = (p15 << 16) | p15; }
                            if (c2 != 255) { ULONG p15 = (ULONG)s3d_pal15[c2]; drow32[base + 2] = (p15 << 16) | p15; }
                            if (c3 != 255) { ULONG p15 = (ULONG)s3d_pal15[c3]; drow32[base + 3] = (p15 << 16) | p15; }
                        }
                    }
                    last_sy = sy;
                    last_sy_empty = !any_opaque;
                } else {
                    int has_opaque = 0;
                    if (sy != last_sy) {
                        ULONG *srow32 = (ULONG *)srow;
                        for (x = 0; x < sw4; x++) {
                            if (srow32[x] != 0xFFFFFFFFUL) {
                                has_opaque = 1;
                                break;
                            }
                        }
                        if (!has_opaque) {
                            for (x = sw4 << 2; x < sw; x++) {
                                if (srow[x] != 255) {
                                    has_opaque = 1;
                                    break;
                                }
                            }
                        }
                        last_sy = sy;
                        last_sy_empty = !has_opaque;
                        if (last_sy_empty)
                            continue;
                    }

                    for (x = 0; x < dw; x++) {
                        unsigned char c = srow[x_scale_hud[x]];
                        if (c != 255)
                            drow[x] = s3d_pal15[c];
                    }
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
    extern int Cockpit_mode;
    int hide_panel_rv = (Rear_view && Cockpit_mode == 2);
    if (!S3d_active || !pS3DTK) return;
    if (!s3d_cockpit_active && !hide_panel_rv && !s3d_endlevel_active)
        {
            fix tb0 = S3D_PROF_TIME();
            double dt;
            s3d_blit_hud();
            dt = ((double)(S3D_PROF_TIME() - tb0) / 65536.0) * 1000.0;
            s3d_prof_blit_ms += dt;
            s3d_prof_hud_ms  += dt;
        }
    if (!s3d_endlevel_active && hide_panel_rv && s3d_vram_linear) {
        int dw = (s3d_cfg.width > 0) ? s3d_cfg.width : S3D_WIDTH;
        int dh = (s3d_cfg.height > 0) ? s3d_cfg.height : S3D_HEIGHT;
        {
            unsigned short *fb = (unsigned short *)(s3d_vram_linear + s3d_surf[s3d_back_buf].sfOffset);
            extern grs_font *Gamefonts[];
            static unsigned char rv_buf[160 * 16];
            grs_canvas rvc, *prev = grd_curcanv;
            grs_font *fnt = Gamefonts[4] ? Gamefonts[4] : Gamefonts[0];
            s3d_blit_cockpit_hud_msgs(fb, dw, dh);
            if (fnt && dw >= 160 && dh >= 24) {
                int w = 0, h = 0, aw = 0, ry, rx, x0, y0;
                memset(rv_buf, 255, sizeof(rv_buf));
                gr_init_canvas(&rvc, rv_buf, BM_LINEAR, 160, 16);
                gr_set_current_canvas(&rvc);
                gr_set_curfont(fnt);
                gr_set_fontcolor(1, 255);
                gr_get_string_size("REAR VIEW", &w, &h, &aw);
                if (w <= 0) w = 54;
                gr_printf((160 - w) / 2, 2, "REAR VIEW");
                gr_set_current_canvas(prev);
                x0 = (dw - 160) / 2;
                y0 = dh - 18;
                for (ry = 0; ry < 16; ry++) {
                    unsigned char *sr = rv_buf + ry * 160;
                    unsigned short *dr = fb + (y0 + ry) * dw + x0;
                    for (rx = 0; rx < 160; rx++) {
                        if (sr[rx] != 255) dr[rx] = 0x03E0;
                    }
                }
            }
        }
    }
    if (!s3d_endlevel_active && !hide_panel_rv)
        {
            fix tb0 = S3D_PROF_TIME();
            double dt;
            s3d_blit_cockpit();
            if (s3d_cockpit_active && s3d_vram_linear) {
                int dw = (s3d_cfg.width > 0) ? s3d_cfg.width : S3D_WIDTH;
                int dh = (s3d_cfg.height > 0) ? s3d_cfg.height : S3D_HEIGHT;
                s3d_blit_cockpit_hud_msgs((unsigned short *)(s3d_vram_linear + s3d_surf[s3d_back_buf].sfOffset), dw, dh);
            }
            dt = ((double)(S3D_PROF_TIME() - tb0) / 65536.0) * 1000.0;
            s3d_prof_blit_ms += dt;
            s3d_prof_cp_ms   += dt;
        }
    {
        fix tf0 = S3D_PROF_TIME();
        int nbufs = (s3d_cfg.buffer_count >= 2 && s3d_cfg.buffer_count <= 3) ? s3d_cfg.buffer_count : 2;
        if (s3d_prof_t_draw0 != 0)
            s3d_prof_draw_ms += ((double)(tf0 - s3d_prof_t_draw0) / 65536.0) * 1000.0;
        if (nbufs >= 3) {
            if (!s3d_cp_drawn_this_frame) {
        s3d_cp_solid_top_y = 0;
        s3d_cp_invalidate = 1;
    }
    s3d_cp_drawn_this_frame = 0;
    s3d_wait_idle();
    pS3DTK->S3DTK_SetState(pS3DTK, S3DTK_DISPLAYSURFACE, (ULONG)&s3d_surf[s3d_back_buf]);
            s3d_flip_pending = 1;
        } else {
            s3d_wait_idle();
    pS3DTK->S3DTK_SetState(pS3DTK, S3DTK_DISPLAYSURFACE, (ULONG)&s3d_surf[s3d_back_buf]);
            s3d_wait_flip();
            s3d_flip_pending = 0;
        }
        s3d_back_buf = (s3d_back_buf + 1) % nbufs;
        {
            fix tf1 = S3D_PROF_TIME();
            s3d_prof_flip_ms += ((double)(tf1 - tf0) / 65536.0) * 1000.0;
            s3d_prof_t_last_end = tf1;
            s3d_prof_frames++;
        }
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
        if (s3d_prof_frames > 0) {
            char pbuf[160];
            sprintf(pbuf, "S3D: Profile (ms/frame) game=%.2f clear=%.2f draw+blit=%.2f (wait_idle=%.2f) flip=%.2f\n",
                s3d_prof_game_ms / s3d_prof_frames,
                s3d_prof_clear_ms / s3d_prof_frames,
                s3d_prof_draw_ms / s3d_prof_frames,
                s3d_prof_wait_ms / s3d_prof_frames,
                s3d_prof_flip_ms / s3d_prof_frames);
            s3d_log_msg(pbuf);
            {
                double tri_avg  = s3d_prof_tri_ms  / s3d_prof_frames;
                double blit_avg = s3d_prof_blit_ms / s3d_prof_frames;
                double rest_avg = (s3d_prof_draw_ms / s3d_prof_frames) - tri_avg - blit_avg;
                sprintf(pbuf, "S3D: DrawSplit (ms/frame) tri_set=%.2f (%ld/f) blit=%.2f mine+setup=%.2f\n",
                    tri_avg, s3d_prof_tri_calls / s3d_prof_frames, blit_avg, rest_avg);
                s3d_log_msg(pbuf);
                sprintf(pbuf, "S3D: Detail (ms/frame) tex_get=%.2f (%ld/f, up=%ld) hud=%.2f cp=%.2f\n",
                    s3d_prof_tex_ms / s3d_prof_frames,
                    s3d_prof_tex_calls / s3d_prof_frames,
                    s3d_prof_tex_up,
                    s3d_prof_hud_ms / s3d_prof_frames,
                    s3d_prof_cp_ms / s3d_prof_frames);
                s3d_log_msg(pbuf);
            }
        }
        s3d_frame_count = 0;
    }
    s3d_flip_pending = 0;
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
    { 512, 384, 0x000, 2UL * 1024UL * 1024UL },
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

