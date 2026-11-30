/*
 * The game's pictures. Everything is made at start-up, either by small drawing
 * routines (trees, rocks, logs, the jump, ice, snow) or from pixel art typed in
 * below as text (the skier). All of it is original art for this game.
 * Sprites live in PSRAM and are freed when the game closes.
 */
#include <string.h>
#include <math.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "pd.h"

static const char *TAG = "pine_drop";

sprite_t pd_spr[SPR_COUNT];
px_t *pd_tile_piste, *pd_tile_off;

static uint32_t s_seed = 12345;
static int rnd(int n)          /* 0..n-1, deterministic so the art is the same every time */
{
    s_seed = s_seed * 1664525u + 1013904223u;
    return (int)((s_seed >> 8) % (unsigned)n);
}

static px_t *alloc_px(int n)
{
    return heap_caps_malloc(n * sizeof(px_t), MALLOC_CAP_SPIRAM);
}

static bool spr_new(sprite_t *s, int w, int h, int ax, int ay)
{
    s->w = w;
    s->h = h;
    s->ax = ax;
    s->ay = ay;
    s->px = alloc_px(w * h);
    if (!s->px) {
        return false;
    }
    for (int i = 0; i < w * h; i++) {
        s->px[i] = PD_KEY;
    }
    return true;
}

static inline void put(sprite_t *s, int x, int y, px_t c)
{
    if (x >= 0 && y >= 0 && x < s->w && y < s->h) {
        s->px[y * s->w + x] = c;
    }
}

/* ---- pixel art from text -------------------------------------------------------- */
static px_t pal(char ch)
{
    switch (ch) {
    case 'y': return RGB(255, 200, 40);    /* beanie */
    case 'Y': return RGB(230, 120, 30);    /* bobble / beanie stripe */
    case 'r': return RGB(214, 48, 64);     /* jacket */
    case 'R': return RGB(150, 28, 44);     /* jacket shade, belt */
    case 'w': return RGB(250, 250, 250);   /* zip */
    case 'u': return RGB(46, 84, 170);     /* trousers */
    case 'U': return RGB(28, 50, 110);     /* trousers shade */
    case 's': return RGB(246, 196, 160);   /* skin, gloves */
    case 'k': return RGB(30, 30, 40);      /* boots, goggle strap */
    case 'c': return RGB(90, 220, 240);    /* goggle lens */
    case 'g': return RGB(60, 160, 80);
    default:  return PD_KEY;
    }
}

static bool spr_text(sprite_t *s, const char *const rows[], int nrows, int ax, int ay)
{
    int w = (int)strlen(rows[0]);
    if (!spr_new(s, w, nrows, ax, ay)) {
        return false;
    }
    for (int y = 0; y < nrows; y++) {
        if ((int)strlen(rows[y]) != w) {
            ESP_LOGW(TAG, "art row %d has %d chars, expected %d", y, (int)strlen(rows[y]), w);
        }
        for (int x = 0; x < w && rows[y][x]; x++) {
            put(s, x, y, pal(rows[y][x]));
        }
    }
    return true;
}

/* The skier: "Pip", yellow bobble beanie, red jacket, blue trousers. */
static const char *const ART_FRONT[] = {
    "....yYy....",
    "...yyyyy...",
    "..yYYYYYy..",
    "..kcckcck..",
    "..sssssss..",
    "...sssss...",
    ".rrrrrrrrr.",
    "rrrrrwrrrrr",
    "srrrrwrrrrs",
    "s.rrrwrrr.s",
    "..RRRRRRR..",
    "..uuu.uuu..",
    "..uuu.uuu..",
    "..UUU.UUU..",
    "..kkk.kkk..",
};
static const char *const ART_QUARTER[] = {
    "....yYy....",
    "...yyyyy...",
    "..yYYYYYy..",
    "...kcckcck.",
    "...ssssss..",
    "....ssss...",
    "..rrrrrrrr.",
    ".rrrrrrwrrs",
    ".srrrrrwrrs",
    "..rrrrrwrr.",
    "...RRRRRR..",
    "...uuu.uuu.",
    "...uuu.uuu.",
    "....UUU.UUU",
    "....kkk.kkk",
};
static const char *const ART_SIDE[] = {
    "...yYy.....",
    "..yyyyy....",
    "..yYYYYY...",
    "..yyyykck..",
    "...ssssss..",
    "....sss....",
    "...rrrrrr..",
    "..rrrrrrrs.",
    "..rrrrrrr..",
    "..rrrrrrr..",
    "...RRRRR...",
    "...uuuuu...",
    "....uuuuu..",
    "....UUUUU..",
    "....kk.kk..",
};
/* seen from behind (for the 3D view) */
static const char *const ART_BACK[] = {
    "....yYy....",
    "...yyyyy...",
    "..yyyyyyy..",
    "..yYYYYYy..",
    "..kkkkkkk..",
    "...sssss...",
    ".rrrrrrrrr.",
    "rrrrrRrrrrr",
    "srrrrRrrrrs",
    "s.rrrRrrr.s",
    "..RRRRRRR..",
    "..uuu.uuu..",
    "..uuu.uuu..",
    "..UUU.UUU..",
    "..kkk.kkk..",
};
static const char *const ART_TUCK_BACK[] = {
    "...........",
    "....yYy....",
    "...yyyyy...",
    "..yYYYYYy..",
    "..kkkkkkk..",
    ".rrrrrrrrr.",
    "srrrrRrrrrs",
    "srrrrRrrrrs",
    "..RRRRRRR..",
    "..uuu.uuu..",
    "..kkk.kkk..",
};
static const char *const ART_TUCK[] = {
    "...........",
    "....yYy....",
    "...yyyyy...",
    "..kcckcck..",
    "..sssssss..",
    ".rrrrrrrrr.",
    "srrrrwrrrrs",
    "srrrrwrrrrs",
    "..RRRRRRR..",
    "..uuu.uuu..",
    "..kkk.kkk..",
};
static const char *const ART_FALLEN[] = {
    ".....rrrrr.....",
    "..yy.rrrrrrr...",
    ".yyyysrrrrrrUU.",
    ".yYyysrrrrrUUUk",
    ".yyyy.rrrrrUUUk",
    "..yy..sRRRRUU..",
    ".......s.......",
    "...............",
};
static const char *const ART_HAT[] = {
    "...yYy...",
    "..yyyyy..",
    ".yyyyyyy.",
    ".YYYYYYY.",
    ".yyyyyyy.",
};

/* ---- procedural pieces ------------------------------------------------------------ */

/* A snowy pine: trunk + three tiers of branches; snow sits on every ledge. */
static bool make_tree(sprite_t *s, int w, int h, int dark)
{
    if (!spr_new(s, w, h, w / 2, h - 1)) {
        return false;
    }
    px_t g0 = dark ? RGB(20, 84, 60) : RGB(28, 110, 64);     /* shade */
    px_t g1 = dark ? RGB(34, 112, 78) : RGB(46, 146, 78);    /* body */
    px_t g2 = dark ? RGB(60, 150, 100) : RGB(90, 186, 96);   /* light side */
    px_t snow = RGB(248, 250, 255), snow2 = RGB(210, 224, 246);
    int cx = w / 2;
    int trunk_h = h / 6 + 1;
    int canopy = h - trunk_h;
    for (int y = h - trunk_h; y < h; y++) {
        put(s, cx - 1, y, RGB(140, 96, 60));
        put(s, cx, y, RGB(110, 72, 44));
        if (w > 14) {
            put(s, cx + 1, y, RGB(84, 54, 34));
        }
    }
    int prev_hw = -1;
    for (int y = 0; y < canopy; y++) {
        /* three tiers, each starting narrow and growing wider */
        float t = (float)y / canopy;
        int tier = (int)(t * 3);
        float tt = t * 3 - tier;                      /* 0..1 inside the tier */
        float maxw = (w / 2.0f - 0.5f) * (0.55f + 0.225f * tier);
        float minw = tier == 0 ? 0 : maxw * 0.35f;
        int hw = (int)(minw + (maxw - minw) * tt + 0.5f);
        if (y == 0) {
            hw = 0;
        }
        for (int x = -hw; x <= hw; x++) {
            px_t c = x < -hw / 3 ? g2 : (x > hw / 2 ? g0 : g1);
            if (hw > 2 && (x == hw || x == -hw) && rnd(3) == 0) {
                c = g0;
            }
            put(s, cx + x, y, c);
        }
        /* ledge: pixels wider than the row above see the sky -> snow */
        for (int x = -hw; x <= hw; x++) {
            int ax = x < 0 ? -x : x;
            if (ax > prev_hw || y == 0) {
                put(s, cx + x, y, x > hw / 2 ? snow2 : snow);
            }
        }
        /* a few clumps of snow on the branches */
        if (hw > 2 && rnd(4) == 0) {
            put(s, cx - hw / 2 + rnd(hw), y, snow);
        }
        prev_hw = hw;
    }
    return true;
}

/* A rock half buried in snow, lit from the top left. */
static bool make_rock(sprite_t *s, int w, int h)
{
    if (!spr_new(s, w, h, w / 2, h - 2)) {
        return false;
    }
    float rx = w / 2.0f - 0.5f, ry = h / 2.0f - 0.5f;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float dx = (x - rx) / rx, dy = (y - ry) / ry;
            float d = dx * dx + dy * dy;
            if (d > 1.0f + (rnd(5) == 0 ? 0.1f : 0)) {
                continue;
            }
            float light = -dx * 0.5f - dy * 0.8f;
            px_t c = light > 0.45f ? RGB(170, 170, 184) : light > 0.0f ? RGB(130, 130, 146)
                     : light > -0.5f ? RGB(96, 96, 112) : RGB(70, 70, 86);
            if (dy < -0.35f + 0.15f * dx * dx && rnd(6) != 0) {
                c = dy < -0.6f ? RGB(252, 252, 255) : RGB(226, 234, 250);   /* snow cap */
            }
            if (d > 0.82f && dy > 0) {
                c = RGB(56, 56, 72);
            }
            put(s, x, y, c);
        }
    }
    return true;
}

static bool make_log(sprite_t *s)
{
    int w = 34, h = 9;
    if (!spr_new(s, w, h, w / 2, h - 2)) {
        return false;
    }
    for (int y = 0; y < h - 1; y++) {
        for (int x = 2; x < w - 2; x++) {
            px_t c = y < 2 ? RGB(150, 100, 60) : y < 5 ? RGB(122, 80, 46) : RGB(86, 54, 32);
            if (rnd(7) == 0) {
                c = RGB(70, 44, 26);                 /* bark */
            }
            if (y == 0 && rnd(4) != 0) {
                c = RGB(250, 252, 255);              /* snow along the top */
            }
            put(s, x, y, c);
        }
        /* cut ends: light wood with a ring */
        for (int e = 0; e < 2; e++) {
            int ex = e ? w - 3 : 0;
            for (int dx = 0; dx < 3; dx++) {
                bool ring = (y == 3 || y == 4) && dx == 1;
                put(s, ex + dx, y, ring ? RGB(170, 120, 70) : RGB(222, 184, 132));
            }
        }
    }
    put(s, 12, 1, RGB(86, 54, 32));                  /* a branch stub */
    for (int x = 1; x < w - 1; x++) {
        put(s, x, h - 1, RGB(190, 204, 232));        /* snow lip in front */
    }
    return true;
}

static bool make_stump(sprite_t *s)
{
    int w = 10, h = 9;
    if (!spr_new(s, w, h, w / 2, h - 1)) {
        return false;
    }
    for (int y = 3; y < h; y++) {
        for (int x = 1; x < w - 1; x++) {
            put(s, x, y, x < 3 ? RGB(140, 96, 60) : x > 6 ? RGB(80, 52, 32) : RGB(112, 74, 44));
        }
    }
    for (int y = 0; y < 5; y++) {
        for (int x = 0; x < w; x++) {
            float dx = (x - 4.5f) / 4.5f, dy = (y - 2) / 2.2f;
            if (dx * dx + dy * dy <= 1.0f) {
                put(s, x, y, (dx * dx + dy * dy < 0.25f) ? RGB(200, 160, 110) : RGB(250, 252, 255));
            }
        }
    }
    return true;
}

/* The jump: a packed-snow kicker seen from above. The skier arrives from the
 * top; the lip is the bottom edge, with a drop shadow below it. */
static bool make_jump(sprite_t *s)
{
    int w = 30, h = 20;
    if (!spr_new(s, w, h, w / 2, h - 5)) {
        return false;
    }
    for (int y = 0; y < h - 4; y++) {
        int inset = (h - 4 - y) / 4;                  /* narrower at the start */
        for (int x = inset; x < w - inset; x++) {
            int shade = 200 + y * 3;
            px_t c = RGB(shade - 30, shade - 14, 255);
            if (x == inset || x == w - inset - 1) {
                c = RGB(120, 150, 210);               /* side walls */
            }
            if ((x + y) % 7 == 0 && y < h - 6) {
                c = RGB(shade - 46, shade - 30, 240); /* groomer lines */
            }
            put(s, x, y, c);
        }
    }
    for (int x = 0; x < w; x++) {
        put(s, x, h - 4, RGB(255, 255, 255));         /* bright lip */
        for (int y = h - 3; y < h; y++) {
            put(s, x, y, RGB(150, 170, 214));         /* shadow under the lip */
        }
    }
    for (int y = h - 8; y < h - 3; y++) {             /* orange marker poles at the lip */
        put(s, 0, y, RGB(255, 140, 30));
        put(s, w - 1, y, RGB(255, 140, 30));
    }
    return true;
}

static bool make_ice(sprite_t *s, int w, int h)
{
    if (!spr_new(s, w, h, w / 2, h / 2)) {
        return false;
    }
    float rx = w / 2.0f, ry = h / 2.0f;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float dx = (x - rx) / rx, dy = (y - ry) / ry;
            float wob = 0.12f * sinf(x * 0.5f) + 0.1f * cosf(y * 0.9f);
            if (dx * dx + dy * dy > 0.9f + wob) {
                continue;
            }
            px_t c = RGB(178, 226, 246);
            if ((x * 3 + y * 5) % 11 == 0 || ((x - 2 * y) % 9 == 0 && rnd(2))) {
                c = RGB(236, 250, 255);               /* glints */
            }
            put(s, x, y, c);
        }
    }
    return true;
}

static bool make_bump(sprite_t *s)
{
    int w = 18, h = 7;
    if (!spr_new(s, w, h, w / 2, h / 2)) {
        return false;
    }
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float dx = (x - 8.5f) / 8.5f, dy = (y - 3) / 3.2f;
            if (dx * dx + dy * dy > 1) {
                continue;
            }
            float l = -dx * 0.4f - dy;
            put(s, x, y, l > 0.3f ? RGB(252, 253, 255) : l < -0.4f ? RGB(204, 216, 240) : PD_KEY);
        }
    }
    return true;
}

static bool make_flag(sprite_t *s, px_t col)
{
    int w = 8, h = 15;
    if (!spr_new(s, w, h, 1, h - 1)) {
        return false;
    }
    for (int y = 0; y < h; y++) {
        put(s, 1, y, RGB(40, 40, 50));
        put(s, 0, y, RGB(90, 90, 100));
    }
    for (int y = 0; y < 6; y++) {
        int len = 6 - (y > 2 ? y - 2 : 2 - y) * 2;
        for (int x = 0; x < len; x++) {
            put(s, 2 + x, y, x == 0 && y == 0 ? RGB(255, 255, 255) : col);
        }
    }
    return true;
}

/* Snow ground: very light blue-white with sparse sparkle and soft drifts. */
static px_t *make_tile(bool off)
{
    px_t *t = alloc_px(TILE_W * TILE_H);   /* 16 KB, small enough to stay in the cache */
    if (!t) {
        return NULL;
    }
    for (int y = 0; y < TILE_H; y++) {
        for (int x = 0; x < TILE_W; x++) {
            int xx = x;
            float drift = sinf((xx + y * 0.5f) * (6.2832f / 64)) * cosf(y * (6.2832f / TILE_H) * 2);
            int b = off ? 218 : 238;
            int r = b - 6, g = b + (drift > 0.75f ? 4 : 0), bl = 252;
            if (off) {
                r -= 8;
                g -= 4;
            }
            px_t c = RGB(r, g, bl);
            uint32_t hsh = (uint32_t)(xx * 73856093u) ^ (uint32_t)(y * 19349663u);
            hsh ^= hsh >> 13;
            hsh *= 0x5bd1e995u;
            hsh ^= hsh >> 15;
            if ((hsh & 63) == 0) {
                c = RGB(r - 22, g - 14, 244);         /* little hollows */
            } else if ((hsh & 255) == 1) {
                c = RGB(255, 255, 255);               /* sparkle */
            }
            t[y * TILE_W + x] = c;
        }
    }
    return t;
}

bool art_build(void)
{
    s_seed = 12345;
    bool ok = true;
    ok &= make_tree(&pd_spr[SPR_TREE_S], 13, 20, 0);
    ok &= make_tree(&pd_spr[SPR_TREE_M], 17, 28, 0);
    ok &= make_tree(&pd_spr[SPR_TREE_L], 23, 38, 0);
    ok &= make_tree(&pd_spr[SPR_TREE_S2], 13, 21, 1);
    ok &= make_tree(&pd_spr[SPR_TREE_M2], 19, 30, 1);
    ok &= make_tree(&pd_spr[SPR_TREE_L2], 25, 42, 1);
    ok &= make_rock(&pd_spr[SPR_ROCK_S], 12, 8);
    ok &= make_rock(&pd_spr[SPR_ROCK_L], 20, 12);
    ok &= make_log(&pd_spr[SPR_LOG]);
    ok &= make_stump(&pd_spr[SPR_STUMP]);
    ok &= make_jump(&pd_spr[SPR_JUMP]);
    ok &= make_ice(&pd_spr[SPR_ICE_S], 44, 16);
    ok &= make_ice(&pd_spr[SPR_ICE_L], 64, 22);
    ok &= make_bump(&pd_spr[SPR_BUMP]);
    ok &= make_flag(&pd_spr[SPR_FLAG_RED], C_RED);
    ok &= make_flag(&pd_spr[SPR_FLAG_BLUE], C_BLUE);
    ok &= make_flag(&pd_spr[SPR_FLAG_DONE], C_GREEN);
    ok &= spr_text(&pd_spr[SPR_BODY_FRONT], ART_FRONT, 15, 5, 14);
    ok &= spr_text(&pd_spr[SPR_BODY_QUARTER], ART_QUARTER, 15, 5, 14);
    ok &= spr_text(&pd_spr[SPR_BODY_SIDE], ART_SIDE, 15, 5, 14);
    ok &= spr_text(&pd_spr[SPR_BODY_TUCK], ART_TUCK, 11, 5, 10);
    ok &= spr_text(&pd_spr[SPR_BODY_FALLEN], ART_FALLEN, 8, 7, 6);
    ok &= spr_text(&pd_spr[SPR_HAT], ART_HAT, 5, 0, 0);
    ok &= spr_text(&pd_spr[SPR_BODY_BACK], ART_BACK, 15, 5, 14);
    ok &= spr_text(&pd_spr[SPR_BODY_TUCK_BACK], ART_TUCK_BACK, 11, 5, 10);
    pd_tile_piste = make_tile(false);
    pd_tile_off = make_tile(true);
    return ok && pd_tile_piste && pd_tile_off;
}

void art_free(void)
{
    for (int i = 0; i < SPR_COUNT; i++) {
        heap_caps_free(pd_spr[i].px);
        pd_spr[i].px = NULL;
    }
    heap_caps_free(pd_tile_piste);
    heap_caps_free(pd_tile_off);
    pd_tile_piste = pd_tile_off = NULL;
}
