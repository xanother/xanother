// Copyright (c) lezginskiy <xanother-x12@proton.me>
// SPDX-License-Identifier: MIT

#ifndef X12_GLAMOR_H
#define X12_GLAMOR_H

#include <epoxy/egl.h>
#include <regionstr.h>
#include <screenint.h>

extern int x12_glamor_active;

EGLDisplay x12_glamor_display(void);

int x12_glamor_init(ScreenPtr pScreen);
// the primary node path of the card the egl display rides, NULL when
// the surfaceless fallback carries the display; the dri3 probe
// matches render nodes against it
const char *x12_glamor_card(void);
int x12_glamor_pump(PixmapPtr pix, RegionPtr rgn, unsigned char *pool);
void x12_glamor_close(void);
void x12_glamor_make_current(void);


// dmabuf export of the screen backing: the fd belongs to the caller
// unless the export failed, then nothing was opened
int x12_glamor_export_screen(ScreenPtr pScreen, int *fd, uint32_t *stride,
                             uint64_t *modifier, uint32_t *w, uint32_t *h);
// gl pipeline flush before a scanout handoff
int x12_glamor_fence(void);
int x12_glamor_single_plane(uint32_t format, uint64_t modifier);
// arbitrary pixmap export for the dri3 glue
int x12_glamor_export_pixmap(PixmapPtr pixmap, int *fd, uint32_t *stride,
                             uint64_t *modifier, uint32_t *w, uint32_t *h);
// the scanout target of the pump: a GBM allocation on the
// render node imported as a texture, the pump blits the screen into it
// flipped; the dmabuf fd travels to the server, the target dies with
// the destroy call
int x12_glamor_target_create(ScreenPtr pScreen, uint32_t w, uint32_t h,
                             int *fd, uint32_t *stride, uint64_t *modifier);
void x12_glamor_target_destroy(void);
int x12_glamor_target_blit(ScreenPtr pScreen, RegionPtr rgn);
// the blit destination hops to the buffer the server stopped scanning
void x12_glamor_target_flip(RegionPtr submitted);
int x12_glamor_target_current(void);
// cpu readback of a glamor texture pixmap, dix top down bgrx rows
int x12_glamor_read_texture(PixmapPtr pixmap, int x, int y, int w, int h,
                            unsigned char *out);

#endif
