/*
 * Drawing into the game's small picture (RGB565). All functions clip to the canvas.
 * The pixel font is our own 5 x 7 design (uppercase, digits, a few signs).
 */
#include <string.h>
#include "pd.h"

static inline int imin(int a, int b) { return a < b ? a : b; }
static inline int imax(int a, int b) { return a > b ? a : b; }

void gfx_fill(canvas_t *c, int x, int y, int w, int h, px_t col)
{
    y -= c->oy;
    int x0 = imax(x, 0), y0 = imax(y, 0), x1 = imin(x + w, c->w), y1 = imin(y + h, c->h);
    for (int yy = y0; yy < y1; yy++) {
        px_t *p = c->px + yy * c->w;
        for (int xx = x0; xx < x1; xx++) {
            p[xx] = col;
        }
    }
}

void gfx_darken(canvas_t *c, int x, int y, int w, int h)
{
    y -= c->oy;
    int x0 = imax(x, 0), y0 = imax(y, 0), x1 = imin(x + w, c->w), y1 = imin(y + h, c->h);
    for (int yy = y0; yy < y1; yy++) {
        px_t *p = c->px + yy * c->w;
        for (int xx = x0; xx < x1; xx++) {
            p[xx] = ((p[xx] >> 1) & 0x7BEF) + RGB(8, 12, 40);
        }
    }
}

void gfx_frame(canvas_t *c, int x, int y, int w, int h, px_t col)
{
    gfx_fill(c, x, y, w, 1, col);
    gfx_fill(c, x, y + h - 1, w, 1, col);
    gfx_fill(c, x, y, 1, h, col);
    gfx_fill(c, x + w - 1, y, 1, h, col);
}

/* Shadow: blend toward a cool blue-grey, inside an ellipse. */
void gfx_shadow(canvas_t *c, int cx, int cy, int rx, int ry)
{
    cy -= c->oy;
    if (rx <= 0 || ry <= 0 || cy + ry < 0 || cy - ry >= c->h) {
        return;
    }
    for (int dy = -ry; dy <= ry; dy++) {
        int y = cy + dy;
        if (y < 0 || y >= c->h) {
            continue;
        }
        /* half-width of the ellipse at this row */
        float f = 1.0f - (float)(dy * dy) / (float)(ry * ry);
        int hw = 0;
        while ((hw + 1) * (hw + 1) <= f * rx * rx) {
            hw++;
        }
        px_t *p = c->px + y * c->w;
        for (int x = imax(cx - hw, 0); x <= imin(cx + hw, c->w - 1); x++) {
            px_t q = p[x];
            /* 3/4 of the colour + a bit of blue */
            p[x] = (((q >> 1) & 0x7BEF) + ((q >> 2) & 0x39E7)) + RGB(0, 4, 24);
        }
    }
}

void gfx_sprite(canvas_t *c, const sprite_t *s, int x, int y, bool flip)
{
    if (!s->px) {
        return;
    }
    int ox = flip ? x - (s->w - 1 - s->ax) : x - s->ax;
    int oy = y - c->oy - s->ay;
    int y0 = imax(oy, 0), y1 = imin(oy + s->h, c->h);
    int x0 = imax(ox, 0), x1 = imin(ox + s->w, c->w);
    if (x0 >= x1 || y0 >= y1) {
        return;
    }
    for (int yy = y0; yy < y1; yy++) {
        const px_t *src = s->px + (yy - oy) * s->w;
        px_t *dst = c->px + yy * c->w;
        if (!flip) {
            for (int xx = x0; xx < x1; xx++) {
                px_t v = src[xx - ox];
                if (v != PD_KEY) {
                    dst[xx] = v;
                }
            }
        } else {
            for (int xx = x0; xx < x1; xx++) {
                px_t v = src[s->w - 1 - (xx - ox)];
                if (v != PD_KEY) {
                    dst[xx] = v;
                }
            }
        }
    }
}

/* Sprite scaled (nearest pixel), x and y separately; x,y = where the anchor lands. */
void gfx_sprite_scaled(canvas_t *c, const sprite_t *s, int x, int y, float scale, float scale_y, bool flip)
{
    if (!s->px || scale <= 0.05f || scale_y <= 0.05f) {
        return;
    }
    int dw = (int)(s->w * scale + 0.5f), dh = (int)(s->h * scale_y + 0.5f);
    if (dw < 1 || dh < 1) {
        return;
    }
    int ox = x - (int)((flip ? s->w - 1 - s->ax : s->ax) * scale);
    int oy = y - c->oy - (int)(s->ay * scale_y);
    int y0 = imax(oy, 0), y1 = imin(oy + dh, c->h);
    int x0 = imax(ox, 0), x1 = imin(ox + dw, c->w);
    if (x0 >= x1 || y0 >= y1) {
        return;
    }
    int step = (int)(65536.0f / scale);              /* source pixels per screen pixel, 16.16 */
    int ystep = (int)(65536.0f / scale_y);
    for (int yy = y0; yy < y1; yy++) {
        int sy = ((yy - oy) * ystep) >> 16;
        if (sy >= s->h) {
            sy = s->h - 1;
        }
        const px_t *src = s->px + sy * s->w;
        px_t *dst = c->px + yy * c->w;
        int sx = (x0 - ox) * step;
        for (int xx = x0; xx < x1; xx++, sx += step) {
            int u = sx >> 16;
            if (u >= s->w) {
                u = s->w - 1;
            }
            px_t v = src[flip ? s->w - 1 - u : u];
            if (v != PD_KEY) {
                dst[xx] = v;
            }
        }
    }
}

void gfx_line(canvas_t *c, int x0, int y0, int x1, int y1, px_t col)
{
    y0 -= c->oy;
    y1 -= c->oy;
    if ((y0 < 0 && y1 < 0) || (y0 >= c->h && y1 >= c->h)) {
        return;
    }
    int dx = x1 > x0 ? x1 - x0 : x0 - x1, sx = x0 < x1 ? 1 : -1;
    int dy = y1 > y0 ? y0 - y1 : y1 - y0, sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (int guard = 0; guard < 2000; guard++) {
        if ((unsigned)x0 < (unsigned)c->w && (unsigned)y0 < (unsigned)c->h) {
            c->px[y0 * c->w + x0] = col;
        }
        if (x0 == x1 && y0 == y1) {
            break;
        }
        int e2 = 2 * err;
        if (e2 >= dy) {
            err += dy;
            x0 += sx;
        }
        if (e2 <= dx) {
            err += dx;
            y0 += sy;
        }
    }
}

/* ---- pixel font: 5 x 7, one string of 35 characters per glyph ('#' = ink) ---- */
/* Each glyph: its character, then seven rows of five ('#' = ink). Easy to edit. */
static const char *const s_font[][8] = {
    { "A", ".###.", "#...#", "#...#", "#####", "#...#", "#...#", "#...#" },
    { "B", "####.", "#...#", "#...#", "####.", "#...#", "#...#", "####." },
    { "C", ".###.", "#...#", "#....", "#....", "#....", "#...#", ".###." },
    { "D", "####.", "#...#", "#...#", "#...#", "#...#", "#...#", "####." },
    { "E", "#####", "#....", "#....", "####.", "#....", "#....", "#####" },
    { "F", "#####", "#....", "#....", "####.", "#....", "#....", "#...." },
    { "G", ".###.", "#...#", "#....", "#.###", "#...#", "#...#", ".####" },
    { "H", "#...#", "#...#", "#...#", "#####", "#...#", "#...#", "#...#" },
    { "I", ".###.", "..#..", "..#..", "..#..", "..#..", "..#..", ".###." },
    { "J", "..###", "...#.", "...#.", "...#.", "...#.", "#..#.", ".##.." },
    { "K", "#...#", "#..#.", "#.#..", "##...", "#.#..", "#..#.", "#...#" },
    { "L", "#....", "#....", "#....", "#....", "#....", "#....", "#####" },
    { "M", "#...#", "##.##", "#.#.#", "#.#.#", "#...#", "#...#", "#...#" },
    { "N", "#...#", "#...#", "##..#", "#.#.#", "#..##", "#...#", "#...#" },
    { "O", ".###.", "#...#", "#...#", "#...#", "#...#", "#...#", ".###." },
    { "P", "####.", "#...#", "#...#", "####.", "#....", "#....", "#...." },
    { "Q", ".###.", "#...#", "#...#", "#...#", "#.#.#", "#..#.", ".##.#" },
    { "R", "####.", "#...#", "#...#", "####.", "#.#..", "#..#.", "#...#" },
    { "S", ".####", "#....", "#....", ".###.", "....#", "....#", "####." },
    { "T", "#####", "..#..", "..#..", "..#..", "..#..", "..#..", "..#.." },
    { "U", "#...#", "#...#", "#...#", "#...#", "#...#", "#...#", ".###." },
    { "V", "#...#", "#...#", "#...#", "#...#", "#...#", ".#.#.", "..#.." },
    { "W", "#...#", "#...#", "#...#", "#.#.#", "#.#.#", "#.#.#", ".#.#." },
    { "X", "#...#", "#...#", ".#.#.", "..#..", ".#.#.", "#...#", "#...#" },
    { "Y", "#...#", "#...#", ".#.#.", "..#..", "..#..", "..#..", "..#.." },
    { "Z", "#####", "....#", "...#.", "..#..", ".#...", "#....", "#####" },
    { "0", ".###.", "#...#", "#..##", "#.#.#", "##..#", "#...#", ".###." },
    { "1", "..#..", ".##..", "..#..", "..#..", "..#..", "..#..", ".###." },
    { "2", ".###.", "#...#", "....#", "...#.", "..#..", ".#...", "#####" },
    { "3", "####.", "....#", "....#", ".###.", "....#", "....#", "####." },
    { "4", "...#.", "..##.", ".#.#.", "#..#.", "#####", "...#.", "...#." },
    { "5", "#####", "#....", "####.", "....#", "....#", "#...#", ".###." },
    { "6", "..##.", ".#...", "#....", "####.", "#...#", "#...#", ".###." },
    { "7", "#####", "....#", "...#.", "..#..", ".#...", ".#...", ".#..." },
    { "8", ".###.", "#...#", "#...#", ".###.", "#...#", "#...#", ".###." },
    { "9", ".###.", "#...#", "#...#", ".####", "....#", "...#.", ".##.." },
    { ":", ".....", "..#..", "..#..", ".....", "..#..", "..#..", "....." },
    { ".", ".....", ".....", ".....", ".....", ".....", ".##..", ".##.." },
    { ",", ".....", ".....", ".....", ".....", ".##..", "..#..", ".#..." },
    { "!", "..#..", "..#..", "..#..", "..#..", "..#..", ".....", "..#.." },
    { "?", ".###.", "#...#", "....#", "...#.", "..#..", ".....", "..#.." },
    { "-", ".....", ".....", ".....", "#####", ".....", ".....", "....." },
    { "+", ".....", "..#..", "..#..", "#####", "..#..", "..#..", "....." },
    { "*", ".....", ".....", "#...#", ".#.#.", "..#..", ".#.#.", "#...#" }, /* small x */
    { "/", "....#", "....#", "...#.", "..#..", ".#...", "#....", "#...." },
    { "'", "..#..", "..#..", ".#...", ".....", ".....", ".....", "....." },
    { "<", "...#.", "..#..", ".#...", "#....", ".#...", "..#..", "...#." },
    { ">", ".#...", "..#..", "...#.", "....#", "...#.", "..#..", ".#..." },
    { "(", "...#.", "..#..", ".#...", ".#...", ".#...", "..#..", "...#." },
    { ")", ".#...", "..#..", "...#.", "...#.", "...#.", "..#..", ".#..." },
};
#define NGLYPH (int)(sizeof(s_font) / sizeof(s_font[0]))

static uint8_t s_bits[128][7];   /* per ASCII code: 7 rows of 5 bits */
static bool s_font_ready;

static void font_init(void)
{
    for (int g = 0; g < NGLYPH; g++) {
        unsigned char ch = (unsigned char)s_font[g][0][0];
        for (int r = 0; r < 7; r++) {
            const char *row = s_font[g][1 + r];
            uint8_t b = 0;
            for (int i = 0; i < 5 && row[i]; i++) {
                if (row[i] == '#') {
                    b |= 1 << (4 - i);
                }
            }
            s_bits[ch][r] = b;
        }
    }
    s_font_ready = true;
}

int gfx_text_w(const char *s, int scale)
{
    int n = (int)strlen(s);
    return n ? n * 6 * scale - scale : 0;
}

static void draw_glyphs(canvas_t *c, int x, int y, const char *s, int scale, px_t col)
{
    for (; *s; s++, x += 6 * scale) {
        unsigned char ch = (unsigned char)*s;
        if (ch >= 'a' && ch <= 'z') {
            ch = ch - 'a' + 'A';
        }
        if (ch >= 128) {
            continue;
        }
        for (int r = 0; r < 7; r++) {
            uint8_t b = s_bits[ch][r];
            for (int i = 0; i < 5; i++) {
                if (b & (1 << (4 - i))) {
                    gfx_fill(c, x + i * scale, y + r * scale, scale, scale, col);
                }
            }
        }
    }
}

void gfx_text(canvas_t *c, int x, int y, const char *s, int scale, px_t col)
{
    if (!s_font_ready) {
        font_init();
    }
    int sh = scale >= 3 ? 2 : 1;
    draw_glyphs(c, x + sh, y + sh, s, scale, C_INK);
    draw_glyphs(c, x, y, s, scale, col);
}

void gfx_text_c(canvas_t *c, int cx, int y, const char *s, int scale, px_t col)
{
    gfx_text(c, cx - gfx_text_w(s, scale) / 2, y, s, scale, col);
}
