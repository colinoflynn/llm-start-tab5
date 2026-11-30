/*
 * Pine Drop: shared definitions for the game's source files.
 *
 *   pine_drop.c  demo glue: task, frame timing, PPA upscale, input, menus, commands
 *   pd_world.c   the slope: course generation, skier physics, rules, autoplay bot
 *   pd_gfx.c     drawing into the small (half-resolution) picture + pixel font
 *   pd_art.c     the pictures (sprites), drawn by code at start
 *
 * The game draws everything itself into a 240 x 400 (426 standalone) RGB565
 * picture, 40 rows at a time, and the P4's PPA hardware scales each strip 3x
 * into the display's frame buffer. One world pixel = one pixel of that picture.
 */
#pragma once
#include <stdint.h>
#include <stdbool.h>

/* ---- the small picture ------------------------------------------------------ */
#define PD_SCALE 3               /* each game pixel is 3 x 3 screen pixels */
#define PD_W 240                 /* width of the small picture: 720 / 3 */
#define PD_H_MAX 427
typedef uint16_t px_t;           /* RGB565, same byte order as the frame buffer */
#define RGB(r, g, b) ((px_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))
#define PD_KEY 0xF81F            /* "transparent" colour in sprites (magenta) */

/* What we draw into: a horizontal strip of the small picture. Drawing code
 * always uses whole-picture coordinates; the strip starts at row `oy`, is `h`
 * rows tall, and everything outside it is clipped. full_h = picture height
 * (400 in the tour, 426 standalone). */
typedef struct {
    px_t *px;
    int w, h, oy, full_h;
} canvas_t;

typedef struct {
    int16_t w, h;
    int16_t ax, ay;              /* anchor (where the sprite "stands"), from top-left */
    px_t *px;
} sprite_t;

/* pd_gfx.c */
void gfx_fill(canvas_t *c, int x, int y, int w, int h, px_t col);
void gfx_darken(canvas_t *c, int x, int y, int w, int h);           /* half brightness */
void gfx_shadow(canvas_t *c, int cx, int cy, int rx, int ry);       /* soft blue shadow */
void gfx_sprite(canvas_t *c, const sprite_t *s, int x, int y, bool flip); /* x,y = anchor */
void gfx_line(canvas_t *c, int x0, int y0, int x1, int y1, px_t col);
void gfx_sprite_scaled(canvas_t *c, const sprite_t *s, int x, int y, float scale, float scale_y, bool flip);
void gfx_frame(canvas_t *c, int x, int y, int w, int h, px_t col);  /* 1 px outline */
int  gfx_text_w(const char *s, int scale);
void gfx_text(canvas_t *c, int x, int y, const char *s, int scale, px_t col);   /* with shadow */
void gfx_text_c(canvas_t *c, int cx, int y, const char *s, int scale, px_t col); /* centred */

/* ---- art (pd_art.c) --------------------------------------------------------- */
enum {
    SPR_TREE_S, SPR_TREE_M, SPR_TREE_L, SPR_TREE_S2, SPR_TREE_M2, SPR_TREE_L2,
    SPR_ROCK_S, SPR_ROCK_L, SPR_LOG, SPR_STUMP, SPR_JUMP, SPR_ICE_S, SPR_ICE_L, SPR_BUMP,
    SPR_FLAG_RED, SPR_FLAG_BLUE, SPR_FLAG_DONE,
    SPR_BODY_FRONT, SPR_BODY_QUARTER, SPR_BODY_SIDE, SPR_BODY_TUCK, SPR_BODY_FALLEN,
    SPR_HAT,                       /* lives icon */
    SPR_BODY_BACK, SPR_BODY_TUCK_BACK,   /* 3D view */
    SPR_COUNT
};
extern sprite_t pd_spr[SPR_COUNT];
bool art_build(void);              /* allocates in PSRAM */
void art_free(void);
/* Snow background: two pre-drawn tiles (on and off the piste), TILE_W x TILE_H. */
#define TILE_W 64                /* the tile repeats every 64 px across */
#define TILE_H 128
extern px_t *pd_tile_piste, *pd_tile_off;

/* ---- colours ------------------------------------------------------------------ */
#define C_SNOW     RGB(236, 242, 252)
#define C_TRACK    RGB(200, 212, 236)
#define C_TEXT     RGB(255, 255, 255)
#define C_GOLD     RGB(255, 210, 63)
#define C_RED      RGB(230, 57, 70)
#define C_BLUE     RGB(40, 110, 220)
#define C_GREEN    RGB(70, 200, 110)
#define C_INK      RGB(28, 38, 64)
#define C_PANEL    RGB(24, 40, 78)

/* ---- the world (pd_world.c) ------------------------------------------------ */
#define COURSE_W 400                /* piste width in world pixels; trees beyond */
#define PX_PER_M 11.0f

enum { OB_TREE, OB_ROCK, OB_LOG, OB_STUMP, OB_JUMP, OB_GATE, OB_ICE, OB_BUMP };
#define OBF_HIT     1               /* already crashed into: no second crash */
#define OBF_DONE    2               /* gate resolved / jump used */
#define OBF_PASSED  4               /* gate passed cleanly */

typedef struct {
    float x, y;                     /* anchor in world pixels (y grows downhill) */
    uint8_t kind, spr, flags;
    uint8_t rx, ry;                 /* hit half-size (gate: rx = half width) */
} obj_t;

#define MAX_OBJ 1024                /* ring buffer, sorted by y */
#define MAX_TRAIL 256
#define MAX_POP 8
#define MAX_PART 64

typedef struct { float x, y; char text[20]; float t; px_t col; } popup_t;
typedef struct { float x, y, vx, vy, t; } part_t;
typedef struct { float x, y, h; bool gap; } trail_t;

typedef enum { SK_SKI, SK_AIR, SK_CRASH } sk_state_t;

typedef struct {
    /* course */
    obj_t obj[MAX_OBJ];
    int head, count;                /* ring: obj[(head + i) % MAX_OBJ] for i < count */
    float gen_y;                    /* course generated down to here */
    float next_gate_y, next_jump_y, last_gate_x;
    int gate_colour;
    uint32_t rng;

    /* skier */
    float x, y, v, heading;         /* heading in degrees, 0 = straight down, + = right */
    float steer, tuck;              /* inputs used this frame, -1..1 */
    sk_state_t st;
    float st_t;                     /* time in the current state */
    float air_T, air_h;             /* jump: total air time, current height */
    float invuln;                   /* seconds of blinking after a crash */
    bool on_ice;
    float scatter[4];               /* ski angles after a crash */

    /* rules */
    int score, combo, lives, crashes, gates_ok, gates_missed, jumps;
    float best_air;
    bool over;                      /* out of lives */
    const char *crash_reason;

    /* camera and effects */
    float cam_x, cam_y, cam_off;    /* cam_off = skier's distance from the top */
    trail_t trail[MAX_TRAIL];
    int trail_n, trail_i;
    float trail_acc;
    popup_t pop[MAX_POP];
    part_t part[MAX_PART];
    float time;
    int sfx;                        /* bit set of sounds to play this frame (PD_SFX_*) */
    float yaw;                      /* 3D view: camera direction, follows the heading */
    bool quiet;                     /* title screen: no score pop-ups */
    float gen_extra;                /* generate this much further ahead (3D view sees far) */
} world_t;

enum { PD_SFX_GATE = 1, PD_SFX_MISS = 2, PD_SFX_JUMP = 4, PD_SFX_LAND = 8, PD_SFX_CRASH = 16 };

void world_reset(world_t *w, uint32_t seed, int view_h);
void world_update(world_t *w, float dt, int view_h, bool frozen);
void world_draw(world_t *w, canvas_t *c, bool blink_ok);
/* pd_3d.c: the behind-the-skier view (same world, same rules) */
void world3d_prepare(world_t *w, int view_h, float dt);   /* once per frame */
void world_draw3d(world_t *w, canvas_t *c);               /* per strip */
void bot_think(const world_t *w, float *steer, float *tuck);
float world_difficulty(float y);
