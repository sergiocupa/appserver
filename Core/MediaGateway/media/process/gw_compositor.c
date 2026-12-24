//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  gw_compositor: ver o cabecalho.

#include "gw_compositor.h"
#include "libyuv/scale.h"
#include <string.h>

#define C_MAX 16

struct GwCompositor
{
    int      w, h, columns, rows;
    uint8_t* y, *u, *v;            // a tela
    struct { int x, y, w, h; } area[C_MAX];
};

static void paint_black(uint8_t* y, int sy, uint8_t* u, uint8_t* v, int suv, int x, int yy, int w, int h)
{
    for (int r = 0; r < h; r++) memset(y + (size_t)(yy + r) * sy + x, 16, (size_t)w);
    for (int r = 0; r < h / 2; r++)
    {
        memset(u + (size_t)(yy / 2 + r) * suv + x / 2, 128, (size_t)(w / 2));
        memset(v + (size_t)(yy / 2 + r) * suv + x / 2, 128, (size_t)(w / 2));
    }
}

GwCompositor* gw_compositor_open(int width, int height, int columns, int rows)
{
    if (width <= 0 || height <= 0 || (width & 1) || (height & 1) || columns < 1 || rows < 1 || columns * rows > C_MAX) return NULL;
    if (width / columns < 2 || height / rows < 2) return NULL;
    GwCompositor* c = (GwCompositor*)GW_CALLOC(1, sizeof(GwCompositor));
    if (!c) return NULL;
    c->w = width; c->h = height; c->columns = columns; c->rows = rows;
    size_t ny = (size_t)width * height, nuv = ny / 4;
    c->y = (uint8_t*)GW_ALLOC(ny + 2 * nuv);
    if (!c->y) { GW_FREE(c); return NULL; }
    c->u = c->y + ny; c->v = c->u + nuv;
    paint_black(c->y, width, c->u, c->v, width / 2, 0, 0, width, height);
    return c;
}

int gw_compositor_put(GwCompositor* c, int cell, const GwImage* img)
{
    if (!c || !img || cell < 0 || cell >= c->columns * c->rows || img->Width < 2 || img->Height < 2 || !img->Planes[0]) return -1;
    /* a celula, em coordenadas pares (o croma e meia resolucao) */
    int cw = (c->w / c->columns) & ~1, ch = (c->h / c->rows) & ~1;
    int cx = ((cell % c->columns) * cw) & ~1, cy = ((cell / c->columns) * ch) & ~1;
    /* cabe com a proporcao da fonte */
    int w = cw, h = (int)((long long)cw * img->Height / img->Width);
    if (h > ch) { h = ch; w = (int)((long long)ch * img->Width / img->Height); }
    w &= ~1; h &= ~1;
    if (w < 2 || h < 2) return -1;
    int x = cx + ((cw - w) / 2 & ~1), y = cy + ((ch - h) / 2 & ~1);
    /* o que sobra da celula fica preto (a fonte pode ter mudado de tamanho) */
    paint_black(c->y, c->w, c->u, c->v, c->w / 2, cx, cy, cw, ch);
    size_t suv = (size_t)(c->w / 2);
    I420Scale(img->Planes[0], img->Strides[0], img->Planes[1], img->Strides[1], img->Planes[2], img->Strides[2], img->Width, img->Height,
              c->y + (size_t)y * c->w + x, c->w, c->u + (size_t)(y / 2) * suv + x / 2, (int)suv, c->v + (size_t)(y / 2) * suv + x / 2, (int)suv,
              w, h, kFilterBilinear);
    c->area[cell].x = x; c->area[cell].y = y; c->area[cell].w = w; c->area[cell].h = h;
    return 0;
}

void gw_compositor_canvas(GwCompositor* c, GwImage* out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!c) return;
    out->Planes[0] = c->y; out->Planes[1] = c->u; out->Planes[2] = c->v;
    out->Strides[0] = c->w; out->Strides[1] = out->Strides[2] = c->w / 2;
    out->Width = c->w; out->Height = c->h;
}

int gw_compositor_area(const GwCompositor* c, int cell, int* x, int* y, int* w, int* h)
{
    if (!c || cell < 0 || cell >= c->columns * c->rows) return -1;
    if (x) *x = c->area[cell].x;
    if (y) *y = c->area[cell].y;
    if (w) *w = c->area[cell].w;
    if (h) *h = c->area[cell].h;
    return 0;
}

void gw_compositor_close(GwCompositor* c)
{
    if (!c) return;
    GW_FREE(c->y);
    GW_FREE(c);
}
