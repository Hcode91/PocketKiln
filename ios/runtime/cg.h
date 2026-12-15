/* CoreGraphics in software (cg.c): what the compositor needs of images */
#pragma once
#include <stdint.h>
typedef struct CGImg CGImg;
CGImg *cg_image(uint32_t obj);                              /* a CGImage's state, or NULL */
const uint8_t *cg_image_rgba(CGImg *m, int *w, int *h);     /* premultiplied RGBA8, top row first */
int cg_image_live(CGImg *m);                                /* its pixels are the game's memory: read each frame */
unsigned *cg_image_tex(CGImg *m);                           /* the compositor's texture for it */
uint32_t cg_uiimage_cgimage(uint32_t uiimage);
float cg_uiimage_scale(uint32_t uiimage);
uint32_t cg_uiimage_named(const char *name);
uint32_t cg_image_from_rgba(const uint8_t *px, int w, int h);
void cg_setup(void);
