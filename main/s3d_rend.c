#include <stdio.h>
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

int S3d_enabled = 0;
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
static S3DTK_SURFACE s3d_surf[2];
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
    while (!pS3DTK->S3DTK_GetState(pS3DTK, S3DTK_GRAPHICS_ENGINE_IDLE, (ULONG)&dummy)) {
        if (++guard >= 100000) break;
    }
}

static void s3d_wait_flip(void)
{
    ULONG dummy = 0;
    int guard = 0;
    if (!pS3DTK) return;
    while (!pS3DTK->S3DTK_GetState(pS3DTK, S3DTK_DISPLAYADDRESSUPDATED, (ULONG)&dummy)) {
        if (++guard >= 100000) break;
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

    memset(&rend_init, 0, sizeof(rend_init));
    rend_init.initFlags = S3DTK_FORMAT_FLOAT |
                          S3DTK_VERIFY_UVRANGE |
                          S3DTK_VERIFY_XYRANGE;

    if (S3DTK_CreateRenderer((S3DTK_LPRENDERER_INITSTRUCT)&rend_init,
                             (S3DTK_LPFUNCTIONLIST *)&pS3DTK) != S3DTK_OK || !pS3DTK) {
        s3d_close();
        return -2;
    }

    pS3DTK->S3DTK_GetState(pS3DTK, S3DTK_VIDEOMODE, (ULONG)&s3d_old_mode);
    pS3DTK->S3DTK_GetState(pS3DTK, S3DTK_VIDEOMEMORYSIZE, (ULONG)&s3d_vram_size);
    pS3DTK->S3DTK_GetState(pS3DTK, S3DTK_VIDEOMEMORYADDRESS, (ULONG)&s3d_vram_linear);

    if (s3d_vram_size < S3D_FB_SIZE * 2UL + S3D_TEX_BYTES * 16UL || !s3d_vram_linear) {
        s3d_close();
        return -3;
    }

    if (pS3DTK->S3DTK_SetState(pS3DTK, S3DTK_VIDEOMODE, S3D_MODE_15BIT) != S3DTK_OK) {
        s3d_close();
        return -4;
    }
    s3d_mode_set = 1;

    for (i = 0; i < 2; i++) {
        memset(&s3d_surf[i], 0, sizeof(S3DTK_SURFACE));
        s3d_surf[i].sfOffset = (ULONG)i * S3D_FB_SIZE;
        s3d_surf[i].sfWidth  = S3D_WIDTH;
        s3d_surf[i].sfHeight = S3D_HEIGHT;
        s3d_surf[i].sfFormat = S3DTK_VIDEORGB15 | S3DTK_VIDEO;
    }

    /* Reserve 1 solid-white texture for flat-shaded polys (lasers), then dynamic cache */
    {
        ULONG white_off = (S3D_FB_SIZE * 2UL + 0xFFFUL) & ~0xFFFUL;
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
    avail_vram   = s3d_vram_size - s3d_tex_base;
    s3d_tex_slots_max = (int)(avail_vram / S3D_TEX_BYTES);
    if (s3d_tex_slots_max > S3D_MAX_TEX_SLOTS)
        s3d_tex_slots_max = S3D_MAX_TEX_SLOTS;

    s3d_flush_textures();

    s3d_back_buf = 1;
    pS3DTK->S3DTK_SetState(pS3DTK, S3DTK_ZBUFFERENABLE, 0);
    pS3DTK->S3DTK_SetState(pS3DTK, S3DTK_RENDERINGTYPE, S3DTK_LITTEXTUREPERSPECT);
    pS3DTK->S3DTK_SetState(pS3DTK, S3DTK_TEXFILTERINGMODE, S3DTK_TEX4TPP);
    pS3DTK->S3DTK_SetState(pS3DTK, S3DTK_TEXBLENDINGMODE, S3DTK_TEXMODULATE);
    pS3DTK->S3DTK_SetState(pS3DTK, S3DTK_ALPHABLENDING, S3DTK_ALPHAOFF);
    pS3DTK->S3DTK_SetState(pS3DTK, S3DTK_DISPLAYSURFACE, (ULONG)&s3d_surf[0]);
    pS3DTK->S3DTK_SetState(pS3DTK, S3DTK_DRAWSURFACE, (ULONG)&s3d_surf[s3d_back_buf]);
    s3d_last_tex = NULL;
    s3d_last_alpha = 0xFFFFFFFFUL;

    S3d_active = 1;
    return 0;
}

void s3d_begin_frame(void)
{
    if (!S3d_active || !pS3DTK) return;
    pS3DTK->S3DTK_SetState(pS3DTK, S3DTK_DRAWSURFACE, (ULONG)&s3d_surf[s3d_back_buf]);
    s3d_last_tex = NULL;
    s3d_last_alpha = 0xFFFFFFFFUL;
    if (s3d_endlevel_active && s3d_vram_linear) {
        ULONG off = s3d_surf[s3d_back_buf].sfOffset;
        if (s3d_vram_size == 0 || off + S3D_FB_SIZE <= s3d_vram_size) {
            s3d_wait_idle();
            memset(s3d_vram_linear + off, 0, S3D_FB_SIZE);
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

static int s3d_clip_edge(const s3d_clip_vtx *in, int nin, s3d_clip_vtx *out, int edge)
{
    int i, nout = 0;
    if (nin < 3) return 0;

    for (i = 0; i < nin; i++) {
        const s3d_clip_vtx *a = &in[i];
        const s3d_clip_vtx *b = &in[(i + 1) % nin];
        float da, db;

        switch (edge) {
            case 0: da = a->x;          db = b->x;          break; /* X >= 0 */
            case 1: da = 639.0f - a->x; db = 639.0f - b->x; break; /* X <= 639 */
            case 2: da = a->y;          db = b->y;          break; /* Y >= 0 */
            default: da = 479.0f - a->y; db = 479.0f - b->y; break; /* Y <= 479 */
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
        if (zf <= 0.05f) return;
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

        buf_a[i].x  = (float)p->p3_sx / 65536.0f;
        buf_a[i].y  = (float)p->p3_sy / 65536.0f;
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
        verts[i].W = w;
        verts[i].U = buf_a[i].uq * w;
        verts[i].V = buf_a[i].vq * w;
        verts[i].D = 0.0f;
        verts[i].R = (BYTE)lv;
        verts[i].G = (BYTE)lv;
        verts[i].B = (BYTE)lv;
        verts[i].A = 255;

        vptrs[i] = &verts[i];
    }

    if (nout > 32) nout = 32;
    pS3DTK->S3DTK_TriangleSet(pS3DTK, (ULONG *)vptrs, (ULONG)nout, S3DTK_TRIFAN);
}

unsigned char s3d_cockpit_buf[320 * 200];
int s3d_cockpit_active = 0;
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
        int is_big = 0;
        unsigned char *len_tbl = src + 4;
        unsigned char *data_start = len_tbl + (is_big ? (bh * 2) : bh);
        unsigned char *row_ptrs[512];
        unsigned char *cur = data_start;

        for (y = 0; y < bh; y++) {
            int rlen = is_big ? (int)(*(unsigned short *)(len_tbl + y * 2)) : (int)len_tbl[y];
            row_ptrs[y] = cur;
            cur += rlen;
        }

        for (y = 0; y < S3D_TEX_DIM; y++) {
            int sy = (y * bh) / S3D_TEX_DIM;
            unsigned char *rp = row_ptrs[sy];
            int dx = 0;
            unsigned char *drow = out64 + y * S3D_TEX_DIM;

            if (!rp || bw <= 0 || bw > (int)sizeof(s3d_rle_row)) {
                memset(drow, 255, S3D_TEX_DIM);
                continue;
            }
            memset(s3d_rle_row, 255, (size_t)bw);
            while (dx < bw) {
                unsigned char c = *rp++;
                if ((c & 0xE0) == 0xE0) {
                    int cnt = c & 0x1F;
                    if (cnt == 0) break;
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
    if (x1 < 0 || x0 > 639 || y1 < 0 || y0 > 479) return;

    if (!s3d_decode_sprite_64(bp, s3d_sprite_tmp))
        return;

    memset(&tmp_bm, 0, sizeof(tmp_bm));
    tmp_bm.bm_w       = S3D_TEX_DIM;
    tmp_bm.bm_h       = S3D_TEX_DIM;
    tmp_bm.bm_rowsize = S3D_TEX_DIM;
    tmp_bm.bm_data    = s3d_sprite_tmp;

    tex = s3d_get_texture(&tmp_bm, bp);
    if (!tex) return;

    fx0 = (float)x0; fy0 = (float)y0;
    fx1 = (float)x1; fy1 = (float)y1;
    w = fx1 - fx0;
    h = fy1 - fy0;

    if (fx0 < 0.0f)   { u0 += (-fx0 / w) * 63.0f;        fx0 = 0.0f; }
    if (fx1 > 639.0f) { u1 -= ((fx1 - 639.0f) / w) * 63.0f; fx1 = 639.0f; }
    if (fy0 < 0.0f)   { v0 += (-fy0 / h) * 63.0f;        fy0 = 0.0f; }
    if (fy1 > 479.0f) { v1 -= ((fy1 - 479.0f) / h) * 63.0f; fy1 = 479.0f; }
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
        if (zf <= 0.05f) return;
        buf_a[i].x  = (float)p->p3_sx / 65536.0f;
        buf_a[i].y  = (float)p->p3_sy / 65536.0f;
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
        buf_a[i].x  = (float)vert[i * 2 + 0] / 65536.0f;
        buf_a[i].y  = (float)vert[i * 2 + 1] / 65536.0f;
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

    for (y = 0; y < 480; y++) {
        int sy = (y * 200) / 480;
        unsigned char  *srow = s3d_cockpit_buf + sy * 320;
        unsigned short *drow = fb + y * 640;
        for (x = 0; x < 640; x++) {
            unsigned char c = srow[(x * 320) / 640];
            if (c != 255)
                drow[x] = s3d_pal15[c];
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

    if (sw == 640 && sh == 480) {
        for (y = 0; y < 480; y++) {
            unsigned char  *srow = bm->bm_data + y * rs;
            unsigned short *drow = fb + y * 640;
            for (x = 0; x < 640; x++) {
                unsigned char c = srow[x];
                if (c != 255)
                    drow[x] = s3d_pal15[c];
            }
        }
    } else {
        for (y = 0; y < 480; y++) {
            int sy = (y * sh) / 480;
            unsigned char  *srow = bm->bm_data + sy * rs;
            unsigned short *drow = fb + y * 640;
            for (x = 0; x < 640; x++) {
                unsigned char c = srow[(x * sw) / 640];
                if (c != 255)
                    drow[x] = s3d_pal15[c];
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
    s3d_blit_cockpit();
    pS3DTK->S3DTK_SetState(pS3DTK, S3DTK_DISPLAYSURFACE, (ULONG)&s3d_surf[s3d_back_buf]);
    s3d_wait_flip();
    s3d_back_buf = 1 - s3d_back_buf;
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
    S3d_active = 0;
}
