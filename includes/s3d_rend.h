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
