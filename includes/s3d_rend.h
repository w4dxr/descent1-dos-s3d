#ifndef _S3D_REND_H
#define _S3D_REND_H

#include "gr.h"
#include "3d.h"

extern int S3d_enabled;
extern int S3d_active;

int  s3d_init(void);
void s3d_begin_frame(void);
void s3d_end_frame(void);
void s3d_flush_textures(void);
void s3d_draw_tmap(grs_bitmap *bp, void *tex_key, int nverts, g3s_point **vertbuf);
void s3d_draw_sprite(grs_bitmap *bp, int x0, int y0, int x1, int y1);
void s3d_draw_flat(int color_idx, int nverts, g3s_point **vertbuf);
void s3d_draw_flat_2d(int color_idx, int nverts, int *vert);
extern unsigned char s3d_cockpit_buf[320 * 200];
extern int s3d_cockpit_active;
void s3d_close(void);

#endif

/* === W4DXR_S3D_VRAM_ALLOCATOR_V1 === */
#ifndef W4DXR_S3D_VRAM_H
#define W4DXR_S3D_VRAM_H

typedef enum {
    S3D_CHIP_NONE = 0,
    S3D_CHIP_VIRGE_325,   /* 5333:5631 */
    S3D_CHIP_VIRGE_DX_GX,  /* 5333:8A01 */
    S3D_CHIP_VIRGE_GX2,    /* 5333:8A10 */
    S3D_CHIP_VIRGE_VX,     /* 5333:883D */
    S3D_CHIP_OTHER_S3
} s3d_chip_t;

typedef struct {
    int found;
    unsigned short vendor_id;
    unsigned short device_id;
    unsigned char bus;
    unsigned char devfn;
    s3d_chip_t chip;
} s3d_pci_info_t;

typedef struct {
    int width;
    int height;
    int bpp_bytes;
    int buffer_count;      /* 2 or 3 */
    int ui_resident;       /* 1 = cockpit/HUD/font surfaces in VRAM */
    int tex_slots;         /* active texture cache slots */
    int no_filter;         /* 1 = point/nearest sampling */
    unsigned long vram_total;
    s3d_pci_info_t pci;
} s3d_cfg_t;

typedef struct {
    int req_width;         /* 0 = auto */
    int req_height;        /* 0 = auto */
    int req_buffers;       /* 0 = auto, 2 = double, 3 = triple */
    int req_ui_cache;      /* -1 = auto, 0 = off, 1 = on */
    int req_no_filter;     /* -1 = auto, 0 = filtered, 1 = unfiltered */
    int user_override;     /* 1 = explicit resolution flag passed */
} s3d_cli_opts_t;

extern s3d_cfg_t s3d_cfg;
extern s3d_cli_opts_t s3d_cli_opts;

void s3d_set_res_override(int w, int h);
int  s3d_probe_virge_pci(s3d_pci_info_t *out);
int  s3d_init_with_vram(void);

#endif

