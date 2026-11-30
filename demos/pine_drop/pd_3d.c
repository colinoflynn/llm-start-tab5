/*
 * The behind-the-skier view ("3D"): the same slope, rules and skier as the
 * top view, drawn in perspective in software, like old racing games:
 *   - every row below the horizon is a slice of the snow at one distance,
 *     so the ground is a row-by-row texture lookup (no 3D maths per pixel);
 *   - trees, rocks, flags and the skier are flat pictures scaled with distance
 *     and drawn far to near;
 *   - the camera follows the skier's heading with a little delay.
 * The world is shown mirrored left-right (tilt right = go right on screen);
 * the slope is random, so nobody can tell.
 */
#include <string.h>
#include <math.h>
#include "pd.h"

#define DEG (3.14159265f / 180.0f)
#define FOCAL 150.0f        /* "lens": pixels per world pixel at distance 1 */
#define CAM_H 30.0f         /* camera height above the snow (world pixels) */
#define CAM_D 60.0f         /* camera distance behind the skier */
#define ZMAX 600.0f         /* draw distance */
#define MAX_ITEMS 320

typedef struct {
    float z;
    int16_t sx, sy;
    float sc;
    int16_t obj;            /* index into the ring, -1 = skier, -2 = right gate flag */
    int16_t gate_obj;
} item_t;

static struct {
    item_t it[MAX_ITEMS];
    int n;
    float fx, fy, rx, ry, camx, camy;
    int hy;
    int8_t mount[PD_W], mount2[PD_W];
} P;

static inline float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }
static inline obj_t *OBJ(const world_t *w, int i) { return (obj_t *)&w->obj[(w->head + i) % MAX_OBJ]; }

static bool project(float wx, float wy, float *z, int *sx, int *sy, float *sc)
{
    float dx = wx - P.camx, dy = wy - P.camy;
    *z = dx * P.fx + dy * P.fy;
    if (*z < 6 || *z > ZMAX) {
        return false;
    }
    float lat = dx * P.rx + dy * P.ry;
    *sc = FOCAL / *z;
    *sx = PD_W / 2 + (int)(lat * *sc);
    *sy = P.hy + (int)(CAM_H * *sc);
    return *sx > -120 && *sx < PD_W + 120;
}

static void add_item(float z, int sx, int sy, float sc, int obj, int gate)
{
    if (P.n < MAX_ITEMS) {
        P.it[P.n++] = (item_t) { .z = z, .sx = (int16_t)sx, .sy = (int16_t)sy, .sc = sc, .obj = (int16_t)obj,
                                 .gate_obj = (int16_t)gate };
    }
}

void world3d_prepare(world_t *w, int view_h, float dt)
{
    w->gen_extra = ZMAX - view_h + 100;
    if (w->st != SK_CRASH) {
        w->yaw += (w->heading - w->yaw) * clampf(dt * 4, 0, 1);
    }
    float yr = w->yaw * DEG;
    P.fx = sinf(yr);
    P.fy = cosf(yr);
    P.rx = cosf(yr);
    P.ry = -sinf(yr);
    P.camx = w->x - P.fx * CAM_D;
    P.camy = w->y - P.fy * CAM_D;
    P.hy = (int)(view_h * 0.28f);

    /* mountains on the horizon: they slide sideways when the view turns */
    for (int c = 0; c < PD_W; c++) {
        float a = yr + atanf((c - PD_W / 2) / FOCAL);
        P.mount[c] = (int8_t)(16 + 9 * sinf(a * 3) + 6 * sinf(a * 7 + 1) + 3 * sinf(a * 17 + 2));
        P.mount2[c] = (int8_t)(9 + 5 * sinf(a * 5 + 4) + 3 * sinf(a * 11));
    }

    /* everything in view, then sort far to near */
    P.n = 0;
    float z;
    int sx, sy;
    float sc;
    for (int i = 0; i < w->count; i++) {
        obj_t *o = OBJ(w, i);
        if (o->kind == OB_GATE) {
            if (project(o->x - o->rx, o->y, &z, &sx, &sy, &sc)) {
                add_item(z, sx, sy, sc, i, 0);
            }
            if (project(o->x + o->rx, o->y, &z, &sx, &sy, &sc)) {
                add_item(z, sx, sy, sc, i, 1);
            }
        } else if (project(o->x, o->y, &z, &sx, &sy, &sc)) {
            add_item(z, sx, sy, sc, i, 0);
        }
    }
    if (project(w->x, w->y, &z, &sx, &sy, &sc)) {
        add_item(z, sx, sy, sc, -1, 0);
    }
    for (int i = 1; i < P.n; i++) {
        item_t t = P.it[i];
        int j = i - 1;
        while (j >= 0 && P.it[j].z < t.z) {
            P.it[j + 1] = P.it[j];
            j--;
        }
        P.it[j + 1] = t;
    }
}

/* mix two RGB565 colours, k = 0..32 (0 = a) */
static inline px_t mix(px_t a, px_t b, int k)
{
    uint32_t ab = (a | ((uint32_t)a << 16)) & 0x07E0F81F;
    uint32_t bb = (b | ((uint32_t)b << 16)) & 0x07E0F81F;
    uint32_t r = (ab + (((bb - ab) * k) >> 5)) & 0x07E0F81F;
    return (px_t)(r | (r >> 16));
}

#define C_FOG RGB(214, 226, 246)

static void draw_sky_and_ground(world_t *w, canvas_t *c)
{
    for (int r = 0; r < c->h; r++) {
        int y = c->oy + r;
        px_t *dst = c->px + r * c->w;
        if (y < P.hy) {
            /* sky gradient, two mountain ranges */
            int k = y * 32 / (P.hy > 0 ? P.hy : 1);
            px_t sky = mix(RGB(70, 120, 210), RGB(196, 216, 246), k);
            for (int x = 0; x < PD_W; x++) {
                int h1 = P.hy - P.mount[x], h2 = P.hy - P.mount2[x];
                px_t col = sky;
                if (y >= h1) {
                    col = y < h1 + 4 ? RGB(250, 252, 255) : RGB(150, 166, 204);
                }
                if (y >= h2) {
                    col = y < h2 + 2 ? RGB(236, 242, 252) : RGB(176, 192, 226);
                }
                dst[x] = col;
            }
            continue;
        }
        float z = CAM_H * FOCAL / (y - P.hy + 0.5f);
        int fog = (int)clampf((z - 180) / 380 * 32, 0, 32);
        float half = (PD_W / 2) * z / FOCAL;
        float wx = P.camx + P.fx * z - P.rx * half;
        float wy = P.camy + P.fy * z - P.ry * half;
        int32_t X = (int32_t)(wx * 65536), Y = (int32_t)(wy * 65536);
        int32_t dX = (int32_t)(P.rx * z / FOCAL * 65536), dY = (int32_t)(P.ry * z / FOCAL * 65536);
        if (z < 120) {
            for (int x = 0; x < PD_W; x++, X += dX, Y += dY) {
                int ix = X >> 16, iy = Y >> 16;
                const px_t *t = ((unsigned)ix < COURSE_W) ? pd_tile_piste : pd_tile_off;
                dst[x] = t[((iy & (TILE_H - 1)) * TILE_W) + (ix & (TILE_W - 1))];
            }
        } else {
            /* far away: plain colours (the speckles would only flicker), into the fog */
            px_t on = mix(RGB(230, 238, 252), C_FOG, fog), off = mix(RGB(206, 218, 246), C_FOG, fog);
            for (int x = 0; x < PD_W; x++, X += dX) {
                dst[x] = ((unsigned)(X >> 16) < COURSE_W) ? on : off;
            }
        }
    }
}

static void draw_skier3d(world_t *w, canvas_t *c, const item_t *it, bool blink_ok)
{
    float sc = it->sc;
    if (w->st == SK_CRASH) {
        gfx_shadow(c, it->sx, it->sy, (int)(9 * sc), (int)(2 * sc));
        gfx_sprite_scaled(c, &pd_spr[SPR_BODY_FALLEN], it->sx, it->sy, sc, sc, w->scatter[2] > 180);
        return;
    }
    if (w->invuln > 0 && fmodf(w->time, 0.2f) < 0.1f && blink_ok) {
        return;
    }
    gfx_shadow(c, it->sx, it->sy, (int)(6 * sc), (int)(1.5f * sc) + 1);
    int lift = (int)(w->air_h * sc);
    /* skis: project tail and tip of each ski */
    float hr = w->heading * DEG, dx = sinf(hr), dy = cosf(hr), px = cosf(hr), py = -sinf(hr);
    for (int s = -1; s <= 1; s += 2) {
        float bx = w->x + px * s * 2.2f, by = w->y + py * s * 2.2f;
        float z0, z1, s0, s1;
        int x0, y0, x1, y1;
        if (project(bx - dx * 8, by - dy * 8, &z0, &x0, &y0, &s0) &&
                project(bx + dx * 9, by + dy * 9, &z1, &x1, &y1, &s1)) {
            for (int t = 0; t < (sc > 3 ? 3 : 2); t++) {
                gfx_line(c, x0 + t, y0 - lift, x1 + t, y1 - lift, RGB(255, 128, 20));
            }
        }
    }
    const sprite_t *body = &pd_spr[w->tuck > 0.4f && w->st == SK_SKI ? SPR_BODY_TUCK_BACK : SPR_BODY_BACK];
    float rel = w->heading - w->yaw;
    if (fabsf(rel) > 25) {
        body = &pd_spr[SPR_BODY_SIDE];
    }
    gfx_sprite_scaled(c, body, it->sx, it->sy - lift, sc, sc, rel < 0);
}

void world_draw3d(world_t *w, canvas_t *c)
{
    draw_sky_and_ground(w, c);
    /* ground things first (ice, bumps, jumps, shadows), squashed by perspective */
    for (int i = 0; i < P.n; i++) {
        const item_t *it = &P.it[i];
        if (it->obj < 0) {
            continue;
        }
        obj_t *o = OBJ(w, it->obj);
        float flat = it->sc * CAM_H / it->z * 2.2f;        /* foreshortening */
        if (o->kind == OB_ICE || o->kind == OB_BUMP || o->kind == OB_JUMP) {
            gfx_sprite_scaled(c, &pd_spr[o->spr], it->sx, it->sy, it->sc, flat > it->sc ? it->sc : flat, false);
        } else if (o->kind == OB_TREE || o->kind == OB_ROCK) {
            gfx_shadow(c, it->sx + (int)(2 * it->sc), it->sy, (int)(pd_spr[o->spr].w * it->sc / 2), (int)(flat * 3) + 1);
        }
    }
    for (int i = 0; i < P.n; i++) {
        const item_t *it = &P.it[i];
        if (it->obj == -1) {
            draw_skier3d(w, c, it, true);
            continue;
        }
        obj_t *o = OBJ(w, it->obj);
        if (o->kind == OB_ICE || o->kind == OB_BUMP || o->kind == OB_JUMP) {
            continue;
        }
        int spr = o->spr;
        if (o->kind == OB_GATE && (o->flags & OBF_PASSED)) {
            spr = SPR_FLAG_DONE;
        }
        gfx_sprite_scaled(c, &pd_spr[spr], it->sx, it->sy, it->sc, it->sc, o->kind == OB_GATE && it->gate_obj == 0);
    }
    for (int i = 0; i < MAX_PART; i++) {
        part_t *p = &w->part[i];
        float z, sc;
        int sx, sy;
        if (p->t > 0 && project(p->x, p->y, &z, &sx, &sy, &sc)) {
            int s = (int)(sc * 1.5f) + 1;
            gfx_fill(c, sx, sy - s - (int)(sc * 2), s, s, RGB(255, 255, 255));
        }
    }
    for (int i = 0; i < MAX_POP; i++) {
        popup_t *p = &w->pop[i];
        float z, sc;
        int sx, sy;
        if (p->t > 0 && !w->quiet && project(p->x, p->y + 20, &z, &sx, &sy, &sc)) {
            gfx_text_c(c, sx, sy - (int)(sc * 26) - (int)((1.1f - p->t) * 30), p->text, 2, p->col);
        }
    }
}
