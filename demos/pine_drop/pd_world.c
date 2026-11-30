/*
 * The slope: course generation, the skier's physics, the rules, and the
 * autoplay bot. World units are pixels of the small picture; y grows downhill.
 */
#include <string.h>
#include <stdio.h>
#include <math.h>
#include "pd.h"

#define SEG 80.0f                 /* the course is generated in strips this tall */
#define DEG (3.14159265f / 180.0f)

static inline float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }
static inline obj_t *OBJ(const world_t *w, int i) { return (obj_t *)&w->obj[(w->head + i) % MAX_OBJ]; }

static float frand(world_t *w)
{
    w->rng = w->rng * 1664525u + 1013904223u;
    return (float)(w->rng >> 8) / 16777216.0f;
}

float world_difficulty(float y)
{
    return clampf(y / (PX_PER_M * 2500.0f), 0, 1);   /* full difficulty after 2.5 km */
}

static void popup(world_t *w, float x, float y, const char *text, px_t col)
{
    int best = 0;
    for (int i = 0; i < MAX_POP; i++) {
        if (w->pop[i].t <= 0) {
            best = i;
            break;
        }
        if (w->pop[i].t < w->pop[best].t) {
            best = i;
        }
    }
    popup_t *p = &w->pop[best];
    p->x = x;
    p->y = y;
    p->t = 1.1f;
    p->col = col;
    snprintf(p->text, sizeof(p->text), "%s", text);
}

static void spray(world_t *w, int n, float spread)
{
    for (int k = 0; k < n; k++) {
        for (int i = 0; i < MAX_PART; i++) {
            part_t *p = &w->part[i];
            if (p->t > 0) {
                continue;
            }
            float a = (frand(w) * 2 - 1) * spread + (w->heading + 180) * DEG;
            float s = 27 + frand(w) * 80;
            p->x = w->x + (frand(w) - 0.5f) * 6;
            p->y = w->y;
            p->vx = sinf(a) * s * 0.6f + (frand(w) - 0.5f) * 55;
            p->vy = cosf(a) * s * 0.3f + w->v * 0.7f * cosf(w->heading * DEG);
            p->t = 0.25f + frand(w) * 0.35f;
            break;
        }
    }
}

/* ---- course generation ----------------------------------------------------------- */

static void push_obj(world_t *w, const obj_t *o)
{
    if (w->count == MAX_OBJ) {          /* full: forget the oldest */
        w->head = (w->head + 1) % MAX_OBJ;
        w->count--;
    }
    w->obj[(w->head + w->count) % MAX_OBJ] = *o;
    w->count++;
}

static bool too_close(const world_t *w, const obj_t *tmp, int n, float x, float y, float r)
{
    for (int i = 0; i < n; i++) {
        float dx = tmp[i].x - x, dy = tmp[i].y - y;
        if (dx * dx + dy * dy < r * r) {
            return true;
        }
    }
    for (int i = w->count - 1, k = 0; i >= 0 && k < 24; i--, k++) {
        const obj_t *o = OBJ(w, i);
        float dx = o->x - x, dy = o->y - y;
        if (dx * dx + dy * dy < r * r) {
            return true;
        }
    }
    return false;
}

static void tree_obj(world_t *w, obj_t *o, float x, float y, bool big)
{
    int size = big ? 1 + (frand(w) < 0.6f) : (int)(frand(w) * 3);
    int dark = frand(w) < 0.4f;
    *o = (obj_t) { .x = x, .y = y, .kind = OB_TREE, .spr = (uint8_t)(SPR_TREE_S + size + dark * 3),
                   .rx = size == 0 ? 2 : 3, .ry = 2 };
}

static void gen_segment(world_t *w, float y0)
{
    obj_t tmp[64];
    int n = 0;
    float d = world_difficulty(y0);

    /* forest on both sides of the piste */
    for (int side = 0; side < 2; side++) {
        int k = 3 + (int)(frand(w) * 2.5f);
        for (int i = 0; i < k && n < 60; i++) {
            float x = side ? COURSE_W + 4 + frand(w) * 50 : -4 - frand(w) * 50;
            tree_obj(w, &tmp[n++], x, y0 + frand(w) * SEG, true);
        }
    }

    /* a slalom gate or a jump, every now and then */
    float gate_y = -1e9f, gate_x = 0, gate_hw = 0, jump_y = -1e9f, jump_x = 0;
    if (y0 > 280 && y0 >= w->next_gate_y) {
        gate_x = clampf(w->last_gate_x + (frand(w) * 2 - 1) * 150, 70, COURSE_W - 70);
        gate_hw = 32 - 10 * d;
        gate_y = y0 + SEG / 2;
        tmp[n++] = (obj_t) { .x = gate_x, .y = gate_y, .kind = OB_GATE,
                             .spr = (uint8_t)(w->gate_colour ? SPR_FLAG_BLUE : SPR_FLAG_RED),
                             .rx = (uint8_t)gate_hw, .ry = 0 };
        w->gate_colour ^= 1;
        w->last_gate_x = gate_x;
        w->next_gate_y = y0 + 400 + frand(w) * 200 - 120 * d;
    } else if (y0 > 600 && y0 >= w->next_jump_y) {
        jump_x = 50 + frand(w) * (COURSE_W - 100);
        jump_y = y0 + SEG / 2;
        tmp[n++] = (obj_t) { .x = jump_x, .y = jump_y, .kind = OB_JUMP, .spr = SPR_JUMP, .rx = 14, .ry = 4 };
        w->next_jump_y = y0 + 900 + frand(w) * 600;
    }

    if (y0 >= 360) {                    /* the first few metres stay clear */
        int k = (int)(1.0f + 3.2f * d + frand(w) * 1.6f);
        for (int i = 0; i < k && n < 60; i++) {
            for (int attempt = 0; attempt < 5; attempt++) {
                float x = 10 + frand(w) * (COURSE_W - 20), y = y0 + frand(w) * SEG;
                if (fabsf(y - gate_y) < 36 && fabsf(x - gate_x) < gate_hw + 20) {
                    continue;
                }
                if (y > jump_y - 34 && y < jump_y + 110 && fabsf(x - jump_x) < 36) {
                    continue;
                }
                if (too_close(w, tmp, n, x, y, 22)) {
                    continue;
                }
                float r = frand(w);
                obj_t *o = &tmp[n++];
                if (r < 0.50f) {
                    tree_obj(w, o, x, y, false);
                } else if (r < 0.66f) {
                    bool big = frand(w) < 0.4f;
                    *o = (obj_t) { .x = x, .y = y, .kind = OB_ROCK, .spr = big ? SPR_ROCK_L : SPR_ROCK_S,
                                   .rx = big ? 8 : 5, .ry = big ? 4 : 3 };
                } else if (r < 0.76f && d > 0.08f) {
                    *o = (obj_t) { .x = x, .y = y, .kind = OB_LOG, .spr = SPR_LOG, .rx = 15, .ry = 3 };
                } else if (r < 0.84f) {
                    *o = (obj_t) { .x = x, .y = y, .kind = OB_STUMP, .spr = SPR_STUMP, .rx = 4, .ry = 2 };
                } else if (r < 0.92f) {
                    bool big = frand(w) < 0.5f;
                    *o = (obj_t) { .x = x, .y = y, .kind = OB_ICE, .spr = big ? SPR_ICE_L : SPR_ICE_S,
                                   .rx = big ? 30 : 20, .ry = big ? 10 : 7 };
                } else {
                    *o = (obj_t) { .x = x, .y = y, .kind = OB_BUMP, .spr = SPR_BUMP };
                }
                break;
            }
        }
    }
    if (frand(w) < 0.7f && n < 64) {    /* decoration: small snow bumps */
        tmp[n++] = (obj_t) { .x = 10 + frand(w) * (COURSE_W - 20), .y = y0 + frand(w) * SEG,
                             .kind = OB_BUMP, .spr = SPR_BUMP };
    }

    /* keep the ring sorted by y: sort this strip, then append */
    for (int i = 1; i < n; i++) {
        obj_t t = tmp[i];
        int j = i - 1;
        while (j >= 0 && tmp[j].y > t.y) {
            tmp[j + 1] = tmp[j];
            j--;
        }
        tmp[j + 1] = t;
    }
    for (int i = 0; i < n; i++) {
        push_obj(w, &tmp[i]);
    }
}

void world_reset(world_t *w, uint32_t seed, int view_h)
{
    memset(w, 0, sizeof(*w));
    w->rng = seed ? seed : 1;
    w->x = COURSE_W / 2;
    w->last_gate_x = COURSE_W / 2;
    w->next_gate_y = 300;
    w->next_jump_y = 900 + frand(w) * 600;
    w->combo = 1;
    w->lives = 3;
    w->cam_off = view_h * 0.34f;
    w->cam_x = w->x - PD_W / 2;
    w->cam_y = w->y - w->cam_off;
    w->gen_y = -SEG * 6;               /* forest above the start, too */
    while (w->gen_y < w->cam_y + view_h + 120) {
        gen_segment(w, w->gen_y);
        w->gen_y += SEG;
    }
}

/* ---- the skier ------------------------------------------------------------------ */

static void crash(world_t *w, obj_t *o, const char *why)
{
    if (o) {
        o->flags |= OBF_HIT;
    }
    w->st = SK_CRASH;
    w->st_t = 0;
    w->lives--;
    w->crashes++;
    w->combo = 1;
    w->crash_reason = why;
    for (int i = 0; i < 4; i++) {
        w->scatter[i] = frand(w) * 360;
    }
    spray(w, 14, 3.0f);
    popup(w, w->x, w->y - 24, why, C_RED);
    w->sfx |= PD_SFX_CRASH;
}

static bool hazard(int kind)
{
    return kind == OB_TREE || kind == OB_ROCK || kind == OB_LOG || kind == OB_STUMP;
}

static void step(world_t *w, float h)
{
    float d = world_difficulty(w->y);
    float prev_y = w->y;

    if (w->st == SK_CRASH) {
        w->st_t += h;
        w->v *= expf(-5 * h);
        w->y += w->v * h * 0.5f;
        if (w->st_t > 1.1f) {
            if (w->lives <= 0) {
                w->over = true;
                return;
            }
            w->st = SK_SKI;
            w->heading = 0;
            w->v = 0;
            w->invuln = 1.5f;
            w->x = clampf(w->x, 12, COURSE_W - 12);
        }
        return;
    }

    float tuck = clampf(w->tuck, -1, 1), tk = tuck > 0 ? tuck : 0, brk = tuck < 0 ? -tuck : 0;
    float target = clampf(w->steer, -1, 1) * 85.0f;
    float rate = w->st == SK_AIR ? 140 : w->on_ice ? 80 : 280;
    float dh = target - w->heading;
    float mx = rate * h;
    w->heading += dh > mx ? mx : dh < -mx ? -mx : dh;

    if (w->st == SK_SKI) {
        const float G = 260;
        float vt = (200 + 120 * d) * (1 + 0.32f * tk) * (1 - 0.5f * brk) * (w->on_ice ? 1.1f : 1.0f);
        float a = G * cosf(w->heading * DEG) * (1 + 0.25f * tk) - G * (w->v / vt) * (w->v / vt)
                  - 220 * brk - 8;
        w->v = clampf(w->v + a * h, 0, 600);
    }
    float hr = w->heading * DEG;
    w->x += w->v * sinf(hr) * h;
    w->y += w->v * cosf(hr) * h;
    if (w->invuln > 0) {
        w->invuln -= h;
    }

    if (w->st == SK_AIR) {
        w->st_t += h;
        float t = w->st_t / w->air_T;
        float hmax = 6 + w->v / 22;
        w->air_h = 4 * hmax * t * (1 - t);
        if (t >= 1) {
            w->air_h = 0;
            if (fabsf(w->heading) > 55) {
                crash(w, NULL, "BAD LANDING");
                return;
            }
            w->st = SK_SKI;
            int pts = ((int)(w->air_T * 150) / 10) * 10;
            w->score += pts;
            if (w->air_T > w->best_air) {
                w->best_air = w->air_T;
            }
            char t2[20];
            snprintf(t2, sizeof(t2), "AIR +%d", pts);
            popup(w, w->x, w->y - 26, t2, C_GOLD);
            spray(w, 8, 1.2f);
            w->sfx |= PD_SFX_LAND;
        }
    }

    /* what is under the skis */
    w->on_ice = false;
    for (int i = 0; i < w->count; i++) {
        obj_t *o = OBJ(w, i);
        if (o->y < w->y - 24) {
            continue;
        }
        if (o->y > w->y + 24) {
            break;
        }
        float dx = w->x - o->x, dy = w->y - o->y;
        if (o->kind == OB_GATE) {
            if (!(o->flags & OBF_DONE) && prev_y < o->y && w->y >= o->y) {
                o->flags |= OBF_DONE;
                if (fabsf(dx) < o->rx) {
                    o->flags |= OBF_PASSED;
                    int pts = 100 * w->combo;
                    w->score += pts;
                    w->gates_ok++;
                    char t[20];
                    snprintf(t, sizeof(t), w->combo > 1 ? "+%d *%d" : "+%d", pts, w->combo);
                    popup(w, o->x, o->y - 20, t, C_GOLD);
                    if (w->combo < 5) {
                        w->combo++;
                    }
                    w->sfx |= PD_SFX_GATE;
                } else {
                    w->gates_missed++;
                    w->combo = 1;
                    popup(w, o->x, o->y - 20, "MISSED", RGB(255, 140, 140));
                    w->sfx |= PD_SFX_MISS;
                }
            }
            continue;
        }
        if (w->st != SK_SKI) {
            continue;
        }
        if (o->kind == OB_ICE) {
            float ex = dx / o->rx, ey = dy / o->ry;
            if (ex * ex + ey * ey < 1) {
                w->on_ice = true;
            }
        } else if (o->kind == OB_JUMP) {
            if (!(o->flags & OBF_DONE) && fabsf(dx) < o->rx && dy > -6 && dy < 1 && w->v > 35) {
                o->flags |= OBF_DONE;
                w->st = SK_AIR;
                w->st_t = 0;
                w->air_T = clampf(0.35f + w->v / 280, 0.45f, 1.5f);
                w->jumps++;
                w->sfx |= PD_SFX_JUMP;
            }
        } else if (hazard(o->kind) && !(o->flags & OBF_HIT) && w->invuln <= 0 &&
                   fabsf(dx) < o->rx + 3 && fabsf(dy) < o->ry + 2) {
            crash(w, o, o->kind == OB_TREE ? "TIMBER!" : o->kind == OB_LOG ? "LOGGED!" : "OUCH!");
            return;
        }
    }
    if (w->x < -26 || w->x > COURSE_W + 26) {
        crash(w, NULL, "INTO THE WOODS");
    }
}

void world_update(world_t *w, float dt, int view_h, bool frozen)
{
    if (frozen || dt <= 0) {
        return;
    }
    dt = clampf(dt, 0, 0.05f);
    w->time += dt;
    int n = (int)ceilf(dt / (1.0f / 240));
    float h = dt / n;
    float y_before = w->y;
    for (int i = 0; i < n && !w->over; i++) {
        step(w, h);
    }

    /* snow spray when braking or carving hard */
    if (w->st == SK_SKI && w->v > 60) {
        float turn = fabsf(w->steer * 85 - w->heading);
        if (w->tuck < -0.3f || turn > 25 || fabsf(w->heading) > 55) {
            spray(w, 1 + (w->v > 170), 0.6f);
        }
    }

    /* ski tracks */
    float moved = w->y - y_before;
    w->trail_acc += fabsf(moved) + 0.001f;
    if (w->trail_acc > 3 || w->st != SK_SKI) {
        w->trail_acc = 0;
        trail_t *t = &w->trail[w->trail_i];
        bool gap = w->st != SK_SKI;
        *t = (trail_t) { .x = w->x, .y = w->y, .h = w->heading, .gap = gap };
        w->trail_i = (w->trail_i + 1) % MAX_TRAIL;
        if (w->trail_n < MAX_TRAIL) {
            w->trail_n++;
        }
    }

    /* camera: looks further ahead when fast */
    float target_off = view_h * (0.34f - 0.12f * clampf(w->v / 400, 0, 1));
    w->cam_off += (target_off - w->cam_off) * clampf(dt * 1.5f, 0, 1);
    w->cam_y = w->y - w->cam_off;
    float tx = clampf(w->x - PD_W / 2, -40, COURSE_W + 40 - PD_W);
    w->cam_x += (tx - w->cam_x) * clampf(dt * 5, 0, 1);

    /* generate ahead, forget behind */
    while (w->gen_y < w->cam_y + view_h + 120 + w->gen_extra) {
        gen_segment(w, w->gen_y);
        w->gen_y += SEG;
    }
    while (w->count > 0 && OBJ(w, 0)->y < w->cam_y - 80) {
        w->head = (w->head + 1) % MAX_OBJ;
        w->count--;
    }

    for (int i = 0; i < MAX_POP; i++) {
        if (w->pop[i].t > 0) {
            w->pop[i].t -= dt;
            w->pop[i].y -= 20 * dt;
        }
    }
    for (int i = 0; i < MAX_PART; i++) {
        part_t *p = &w->part[i];
        if (p->t > 0) {
            p->t -= dt;
            p->x += p->vx * dt;
            p->y += p->vy * dt;
            p->vx *= 0.92f;
        }
    }
}

/* ---- drawing ----------------------------------------------------------------- */

/* Copy columns [x0, x1) of one screen row from a 64-px-wide repeating tile row. */
static void tile_span(px_t *dst, const px_t *trow, int tx, int x0, int x1)
{
    int x = x0;
    while (x < x1) {
        int tcol = (tx + x) & (TILE_W - 1);
        int n = TILE_W - tcol;
        if (n > x1 - x) {
            n = x1 - x;
        }
        memcpy(dst + x, trow + tcol, n * sizeof(px_t));
        x += n;
    }
}

static void draw_background(world_t *w, canvas_t *c, int cx0, int cy0)
{
    int tx = ((cx0 % TILE_W) + TILE_W) % TILE_W;
    int a = clampf(-cx0, 0, PD_W), b = clampf(COURSE_W - cx0, 0, PD_W);
    for (int r = 0; r < c->h; r++) {
        int trow = (((cy0 + c->oy + r) % TILE_H) + TILE_H) % TILE_H;
        const px_t *tp = pd_tile_piste + trow * TILE_W;
        const px_t *to = pd_tile_off + trow * TILE_W;
        px_t *dst = c->px + r * c->w;
        tile_span(dst, to, tx, 0, a);
        tile_span(dst, tp, tx, a, b);
        tile_span(dst, to, tx, b, PD_W);
    }
}

static void draw_trails(world_t *w, canvas_t *c, int cx0, int cy0)
{
    for (int k = 1; k < w->trail_n; k++) {
        const trail_t *p0 = &w->trail[(w->trail_i - k + MAX_TRAIL) % MAX_TRAIL];
        const trail_t *p1 = &w->trail[(w->trail_i - k - 1 + MAX_TRAIL) % MAX_TRAIL];
        if (p0->gap || p1->gap) {
            continue;
        }
        if (p0->y - cy0 < -4) {
            break;
        }
        float px = cosf(p0->h * DEG) * 2, py = -sinf(p0->h * DEG) * 2;
        for (int s = -1; s <= 1; s += 2) {
            gfx_line(c, (int)(p0->x + px * s) - cx0, (int)(p0->y + py * s) - cy0,
                     (int)(p1->x + px * s) - cx0, (int)(p1->y + py * s) - cy0, C_TRACK);
        }
    }
}

static void draw_skis(canvas_t *c, int sx, int sy, float heading, px_t col)
{
    float dx = sinf(heading * DEG), dy = cosf(heading * DEG);
    float px = cosf(heading * DEG), py = -sinf(heading * DEG);
    for (int s = -1; s <= 1; s += 2) {
        float ox = px * s * 2.2f, oy = py * s * 2.2f;
        int x0 = sx + (int)lroundf(ox - dx * 8), y0 = sy + (int)lroundf(oy - dy * 8);
        int x1 = sx + (int)lroundf(ox + dx * 8), y1 = sy + (int)lroundf(oy + dy * 8);
        gfx_line(c, x0, y0, x1, y1, col);
        /* dark tips */
        int tx = sx + (int)lroundf(ox + dx * 9), ty = sy + (int)lroundf(oy + dy * 9);
        gfx_line(c, x1, y1, tx, ty, C_INK);
    }
}

static void draw_skier(world_t *w, canvas_t *c, int sx, int sy, bool blink_ok)
{
    const px_t SKI = RGB(255, 128, 20);
    if (w->st == SK_CRASH) {
        gfx_shadow(c, sx + 2, sy, 9, 3);
        for (int i = 0; i < 2; i++) {
            draw_skis(c, sx + (i ? 9 : -9), sy + (i ? -3 : 2), w->scatter[i], SKI);
        }
        gfx_sprite(c, &pd_spr[SPR_BODY_FALLEN], sx, sy, w->scatter[2] > 180);
        return;
    }
    if (w->invuln > 0 && fmodf(w->time, 0.2f) < 0.1f && blink_ok) {
        return;
    }
    int hgt = (int)w->air_h;
    int shr = 7 - hgt / 6;
    gfx_shadow(c, sx + 2 + hgt / 4, sy + 1, shr < 3 ? 3 : shr, 3);
    int by = sy - hgt;
    draw_skis(c, sx, by, w->heading, SKI);
    float ah = fabsf(w->heading);
    bool flip = w->heading < 0;
    const sprite_t *body;
    if (w->tuck > 0.4f && ah < 30 && w->st == SK_SKI) {
        body = &pd_spr[SPR_BODY_TUCK];
    } else if (ah < 18) {
        body = &pd_spr[SPR_BODY_FRONT];
    } else if (ah < 52) {
        body = &pd_spr[SPR_BODY_QUARTER];
    } else {
        body = &pd_spr[SPR_BODY_SIDE];
    }
    /* poles: from the hands, trailing up the slope */
    float dx = sinf(w->heading * DEG), dy = cosf(w->heading * DEG);
    for (int s = -1; s <= 1; s += 2) {
        int hx = sx + s * 5, hy = by - 7;
        gfx_line(c, hx, hy, hx - (int)(dx * 7) + s, hy - (int)(dy * 7) + 6, RGB(60, 60, 70));
    }
    gfx_sprite(c, body, sx, by, flip);
}

void world_draw(world_t *w, canvas_t *c, bool blink_ok)
{
    int cx0 = (int)floorf(w->cam_x), cy0 = (int)floorf(w->cam_y);
    draw_background(w, c, cx0, cy0);

    int first = 0;
    /* only what can touch this strip (tall trees reach 42 px above their base) */
    while (first < w->count && OBJ(w, first)->y < cy0 + c->oy - 14) {
        first++;
    }
    int last = first;
    while (last < w->count && OBJ(w, last)->y < cy0 + c->oy + c->h + 46) {
        last++;
    }

    /* ground layer: ice, bumps, jumps; then tracks; then shadows */
    for (int i = first; i < last; i++) {
        obj_t *o = OBJ(w, i);
        if (o->kind == OB_ICE || o->kind == OB_BUMP || o->kind == OB_JUMP) {
            gfx_sprite(c, &pd_spr[o->spr], (int)o->x - cx0, (int)o->y - cy0, false);
        }
    }
    draw_trails(w, c, cx0, cy0);
    for (int i = first; i < last; i++) {
        obj_t *o = OBJ(w, i);
        int sx = (int)o->x - cx0, sy = (int)o->y - cy0;
        if (o->kind == OB_TREE) {
            int r = pd_spr[o->spr].w / 2;
            gfx_shadow(c, sx + 4, sy, r, 3);
        } else if (o->kind == OB_ROCK || o->kind == OB_LOG) {
            gfx_shadow(c, sx + 3, sy + 1, pd_spr[o->spr].w / 2, 2);
        }
    }

    /* standing things in y order, the skier among them (in front when airborne) */
    int sx = (int)lroundf(w->x - w->cam_x), sy = (int)lroundf(w->y - w->cam_y);
    bool drawn = false;
    for (int i = first; i < last; i++) {
        obj_t *o = OBJ(w, i);
        if (o->kind == OB_ICE || o->kind == OB_BUMP || o->kind == OB_JUMP) {
            continue;
        }
        if (!drawn && w->st != SK_AIR && o->y > w->y) {
            draw_skier(w, c, sx, sy, blink_ok);
            drawn = true;
        }
        int ox = (int)o->x - cx0, oy = (int)o->y - cy0;
        if (o->kind == OB_GATE) {
            int spr = (o->flags & OBF_PASSED) ? SPR_FLAG_DONE : o->spr;
            gfx_sprite(c, &pd_spr[spr], ox - o->rx, oy, true);
            gfx_sprite(c, &pd_spr[spr], ox + o->rx, oy, false);
        } else {
            gfx_sprite(c, &pd_spr[o->spr], ox, oy, false);
        }
    }
    if (!drawn) {
        draw_skier(w, c, sx, sy, blink_ok);
    }

    for (int i = 0; i < MAX_PART; i++) {
        part_t *p = &w->part[i];
        if (p->t > 0) {
            gfx_fill(c, (int)p->x - cx0, (int)p->y - cy0, 2, 2, p->t > 0.2f ? RGB(255, 255, 255) : RGB(210, 224, 250));
        }
    }
    for (int i = 0; i < MAX_POP; i++) {
        popup_t *p = &w->pop[i];
        if (p->t > 0 && !w->quiet) {
            int hw = gfx_text_w(p->text, 2) / 2 + 2;
            int x = (int)p->x - cx0;
            x = x < hw ? hw : x > PD_W - hw ? PD_W - hw : x;
            gfx_text_c(c, x, (int)p->y - cy0, p->text, 2, p->col);
        }
    }
}

/* ---- autoplay bot ------------------------------------------------------------- */

/* Tries 15 headings, scores the straight path along each one through the next
 * second or so of slope (obstacles hit, gates missed, leaving the piste), and
 * steers toward the cheapest. Also the title-screen attract mode. */
void bot_think(const world_t *w, float *steer, float *tuck)
{
    float v = w->v < 95 ? 95 : w->v;
    float look = clampf(v * 1.1f, 100, 290);
    float best = 1e9f, best_h = 0, best_hits = 0;
    const obj_t *gate = NULL;
    for (int i = 0; i < w->count; i++) {
        const obj_t *o = OBJ(w, i);
        if (o->kind == OB_GATE && !(o->flags & OBF_DONE) && o->y > w->y + 4) {
            gate = o;
            break;
        }
    }
    for (int hi = -7; hi <= 7; hi++) {
        float h = hi * 10.0f;
        float sx = sinf(h * DEG), sy = cosf(h * DEG);
        float cost = fabsf(h) * 0.5f + fabsf(h - w->heading) * 0.2f;
        float hits = 0;
        /* turning takes time: start the path from where we will be in ~0.1 s */
        float x0 = w->x + sinf(w->heading * DEG) * v * 0.08f;
        float y0 = w->y + cosf(w->heading * DEG) * v * 0.08f;
        for (int i = 0; i < w->count; i++) {
            const obj_t *o = OBJ(w, i);
            if (o->y < y0 - 6) {
                continue;
            }
            if (o->y > y0 + look) {
                break;
            }
            float t = (o->y - y0) / sy;                   /* path length to that row */
            float xp = x0 + sx * t;
            float near = 1.0f - (o->y - y0) / look * 0.6f;
            if (hazard(o->kind) && !(o->flags & OBF_HIT)) {
                float r = o->rx + 9;
                float dx = fabsf(xp - o->x);
                if (dx < r) {
                    cost += 3000 * near;
                    hits += near;
                } else if (dx < r + 10) {
                    cost += 120 * near;
                }
            } else if (o->kind == OB_JUMP && !(o->flags & OBF_DONE)) {
                if (fabsf(xp - o->x) < 9 && fabsf(h) < 25) {
                    cost -= 160;
                }
            } else if (o->kind == OB_ICE) {
                if (fabsf(xp - o->x) < o->rx) {
                    cost += 40;
                }
            }
        }
        if (gate) {
            float t = (gate->y - y0) / sy;
            float xp = x0 + sx * t;
            float off = fabsf(xp - gate->x);
            cost += off < gate->rx - 8 ? off * 0.5f : 300 + off * 2;
        }
        float xe = x0 + sx * look / sy;
        if (xe < 24 || xe > COURSE_W - 24) {
            cost += 2500;
        }
        if (cost < best) {
            best = cost;
            best_h = h;
            best_hits = hits;
        }
    }
    *steer = best_h / 85.0f;
    *tuck = best_hits > 0.5f ? -1.0f : (best < 200 && fabsf(best_h) < 25) ? 1.0f : 0.0f;
}
