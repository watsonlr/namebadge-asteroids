/**
 * @file asteroids.c
 * @brief Retro vector Asteroids game for the BYUI eBadge V4 (ESP32-S3).
 *
 * Rendering:
 *   1-bit framebuffer (9,600 bytes DRAM) — black/white vector style.
 *   Expanded to RGB565 row-by-row and streamed via display_frame_begin /
 *   display_frame_row at ~30 FPS.
 *
 * Controls:
 *   Left / Right — rotate ship
 *   Up           — thrust
 *   B            — fire
 *   B on title or game-over screen — exit to caller
 */

#include "asteroids.h"
#include "display.h"
#include "buttons.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include "esp_log.h"

#include <math.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdbool.h>

#define TAG "asteroids"

/* ── Screen / game-area layout ────────────────────────────────────── */
#define SCR_W         DISPLAY_W         /* 320 */
#define SCR_H         DISPLAY_H         /* 240 */
#define HUD_H         16                /* top strip reserved for score/lives */
#define GAME_Y0       HUD_H             /* 16  — first row of play area        */
#define GAME_H        (SCR_H - HUD_H)  /* 224 — height of play area           */
#define GAME_CX       (SCR_W / 2.0f)
#define GAME_CY       (GAME_Y0 + GAME_H / 2.0f)

/* ── Timing ───────────────────────────────────────────────────────── */
#define TARGET_FRAME_US  33333   /* ~30 FPS */

/* ── Object counts ────────────────────────────────────────────────── */
#define MAX_ASTEROIDS    12
#define MAX_BULLETS       4
#define MAX_PARTICLES    32

/* ── Asteroid sizes (indices 0=small, 1=medium, 2=large) ──────────── */
#define SZ_SMALL   0
#define SZ_MEDIUM  1
#define SZ_LARGE   2

static const float ASTEROID_RADIUS[3]    = {  7.0f, 14.0f, 28.0f };
static const int   ASTEROID_SCORE[3]     = { 100,   50,    20    };
static const float ASTEROID_SPD_MIN[3]   = {  1.0f,  0.6f,  0.3f };
static const float ASTEROID_SPD_MAX[3]   = {  2.5f,  1.6f,  0.8f };
static const float ASTEROID_SPIN_MAX[3]  = {  0.04f, 0.02f, 0.01f};

/* ── Ship constants ───────────────────────────────────────────────── */
#define SHIP_RADIUS       8.0f
#define SHIP_ROT_SPEED    0.10f    /* radians per frame */
#define SHIP_THRUST_ACC   0.25f
#define SHIP_MAX_SPEED    5.0f
#define SHIP_DRAG         0.985f
#define SHIP_INVULN_FRAMES 90     /* 3 s at 30 fps */

/* ── Bullet constants ─────────────────────────────────────────────── */
#define BULLET_SPEED    8.0f
#define BULLET_LIFETIME 60       /* frames */

/* ── Particle constants ───────────────────────────────────────────── */
#define PARTICLE_LIFETIME_SHIP  30
#define PARTICLE_LIFETIME_ROCK  20

/* ── Extra-life threshold ─────────────────────────────────────────── */
#define EXTRA_LIFE_SCORE 10000

/* ── Asteroid polygon shapes — 4 variants, 8 vertices each ─────────  *
 *  Vertices are normalised (radius ≈ 1).  Scale by ASTEROID_RADIUS.  */
#define NVERTS 8
static const float SHAPES[4][NVERTS][2] = {
    /* 0 – roughly circular */
    {{ 0.00f,-1.00f},{0.70f,-0.70f},{1.00f, 0.00f},{0.70f, 0.70f},
     { 0.00f, 1.00f},{-0.70f,0.70f},{-1.00f,0.00f},{-0.70f,-0.70f}},
    /* 1 – irregular lump */
    {{ 0.20f,-1.00f},{0.80f,-0.50f},{1.00f, 0.10f},{0.60f, 0.80f},
     {-0.10f, 1.00f},{-0.80f,0.60f},{-1.00f,-0.10f},{-0.40f,-0.90f}},
    /* 2 – chunky */
    {{ 0.40f,-0.90f},{0.95f,-0.30f},{0.80f, 0.60f},{0.20f, 0.95f},
     {-0.50f, 0.87f},{-1.00f,0.10f},{-0.80f,-0.50f},{-0.10f,-0.95f}},
    /* 3 – pointy */
    {{ 0.00f,-1.00f},{0.50f,-0.50f},{1.00f,-0.20f},{0.60f, 0.60f},
     { 0.10f, 1.00f},{-0.60f,0.80f},{-1.00f, 0.20f},{-0.50f,-0.70f}},
};

/* ── Data types ───────────────────────────────────────────────────── */

typedef struct {
    float x, y;
    float vx, vy;
    float angle;          /* radians, 0 = pointing up, CW positive */
    bool  alive;
    int   invuln;         /* invulnerability countdown (blinks when > 0) */
} ship_t;

typedef struct {
    float x, y;
    float vx, vy;
    int   lifetime;
    bool  active;
} bullet_t;

typedef struct {
    float x, y;
    float vx, vy;
    float angle;
    float spin;           /* radians per frame */
    int   size;           /* SZ_SMALL / SZ_MEDIUM / SZ_LARGE */
    int   shape;          /* 0..3 */
    bool  active;
} asteroid_t;

typedef struct {
    float x, y;
    float vx, vy;
    int   lifetime;
    bool  active;
} particle_t;

typedef enum {
    STATE_TITLE,
    STATE_PLAYING,
    STATE_SHIP_DEAD,      /* explosion pause before respawn / game-over */
    STATE_LEVEL_CLEAR,
    STATE_GAME_OVER,
} game_state_t;

/* ── 1-bit framebuffer ────────────────────────────────────────────── *
 *  320 × 240 pixels, 1 bit per pixel = 9,600 bytes.
 *  Row y starts at byte offset y × (SCR_W/8).
 *  Within each byte, bit 0 = leftmost pixel (x = col*8 + 0).          */
#define FB_STRIDE  (SCR_W / 8)              /* 40 bytes per row */
static uint8_t  s_fb[SCR_H * FB_STRIDE];   /* 9,600 bytes      */
static uint16_t s_row_buf[SCR_W];           /* expanded row for SPI, 640 B */

/* ── Game state ───────────────────────────────────────────────────── */
static ship_t      s_ship;
static bullet_t    s_bullets[MAX_BULLETS];
static asteroid_t  s_rocks[MAX_ASTEROIDS];
static particle_t  s_parts[MAX_PARTICLES];
static int         s_score;
static int         s_hiscore;
static int         s_lives;
static int         s_level;
static game_state_t s_state;
static int         s_state_timer;
static int         s_extra_life_threshold; /* next score that awards extra life */

/* ═══════════════════════════════════════════════════════════════════
 *  1-bit framebuffer helpers
 * ═══════════════════════════════════════════════════════════════════ */

static inline void fb_clear(void)
{
    memset(s_fb, 0, sizeof(s_fb));
}

static inline void fb_pixel(int x, int y)
{
    if ((unsigned)x < (unsigned)SCR_W && (unsigned)y < (unsigned)SCR_H)
        s_fb[y * FB_STRIDE + x / 8] |= (uint8_t)(1u << (x & 7));
}

/* Bresenham's line — all pixels set to 1 */
static void fb_line(int x0, int y0, int x1, int y1)
{
    int dx =  abs(x1 - x0), sx = (x0 < x1) ? 1 : -1;
    int dy = -abs(y1 - y0), sy = (y0 < y1) ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        fb_pixel(x0, y0);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { if (x0 == x1) break; err += dy; x0 += sx; }
        if (e2 <= dx) { if (y0 == y1) break; err += dx; y0 += sy; }
    }
}

/* Render a single ASCII character from the built-in 8×8 font */
static void fb_char(int x, int y, char c)
{
    uint8_t glyph[8];
    display_get_glyph(c, glyph);
    for (int row = 0; row < 8; row++) {
        uint8_t bits = glyph[row];
        for (int col = 0; col < 8; col++) {
            if ((bits >> col) & 1u)
                fb_pixel(x + col, y + row);
        }
    }
}

static void fb_str(int x, int y, const char *s)
{
    while (*s) {
        fb_char(x, y, *s++);
        x += 8;
    }
}

/* Flush framebuffer to display (expands 1-bit → RGB565, handles reversal) */
static void fb_flush(void)
{
    display_frame_begin();
    for (int y = 0; y < SCR_H; y++) {
        const uint8_t *row_bits = &s_fb[y * FB_STRIDE];
        for (int x = 0; x < SCR_W; x++) {
            s_row_buf[x] = ((row_bits[x >> 3] >> (x & 7)) & 1u) ? 0xFFFF : 0x0000;
        }
        display_frame_row(s_row_buf);
    }
}

/* ═══════════════════════════════════════════════════════════════════
 *  Math / geometry helpers
 * ═══════════════════════════════════════════════════════════════════ */

/* Wrap v into [lo, lo+range).  Works for one screen-width of overshoot. */
static inline float wrapf(float v, float lo, float range)
{
    if (v < lo)         return v + range;
    if (v >= lo + range) return v - range;
    return v;
}

/* Random float in [0,1) */
static inline float randf(void)
{
    return (float)(rand() & 0x7FFF) / (float)0x8000;
}

/* Random float in [lo, hi) */
static inline float randf_range(float lo, float hi)
{
    return lo + randf() * (hi - lo);
}

/* ═══════════════════════════════════════════════════════════════════
 *  Object drawing — all coordinates transform into fb_pixel/fb_line
 * ═══════════════════════════════════════════════════════════════════ */

/* Rotate local vector (lx,ly) by angle θ (CW from up, screen-Y-down space).
 * Standard rotation matrix works here because screen Y is flipped.          */
static inline void rot2d(float lx, float ly, float a, float *rx, float *ry)
{
    float ca = cosf(a), sa = sinf(a);
    *rx = lx * ca - ly * sa;
    *ry = lx * sa + ly * ca;
}

/* Draw the ship at a given world position (used for main + wrapped copies) */
static void draw_ship_at(float cx, float cy, float angle, bool thrusting)
{
    /* Local vertices (angle=0 = pointing up, y increases toward tail) */
    static const float LV[4][2] = {
        { 0.0f, -12.0f},   /* nose    */
        {-7.0f,   9.0f},   /* left    */
        { 7.0f,   9.0f},   /* right   */
        { 0.0f,   5.0f},   /* back-centre */
    };

    float sx[4], sy[4];
    for (int i = 0; i < 4; i++) {
        float rx, ry;
        rot2d(LV[i][0], LV[i][1], angle, &rx, &ry);
        sx[i] = cx + rx;
        sy[i] = cy + ry;
    }

    /* Triangle outline: nose→left, nose→right, left→back, right→back */
    fb_line((int)sx[0], (int)sy[0], (int)sx[1], (int)sy[1]);
    fb_line((int)sx[0], (int)sy[0], (int)sx[2], (int)sy[2]);
    fb_line((int)sx[1], (int)sy[1], (int)sx[3], (int)sy[3]);
    fb_line((int)sx[2], (int)sy[2], (int)sx[3], (int)sy[3]);

    if (thrusting) {
        /* Flickering exhaust flame */
        float flen = 8.0f + randf() * 8.0f;
        float frx, fry;
        rot2d(0.0f, 5.0f + flen, angle, &frx, &fry);
        /* Left edge of flame */
        float flx, fly;
        rot2d(-3.0f, 9.0f, angle, &flx, &fly);
        float frx2, fry2;
        rot2d( 3.0f, 9.0f, angle, &frx2, &fry2);

        fb_line((int)(cx + flx),  (int)(cy + fly),
                (int)(cx + frx),  (int)(cy + fry));
        fb_line((int)(cx + frx2), (int)(cy + fry2),
                (int)(cx + frx),  (int)(cy + fry));
    }
}

static void draw_ship(void)
{
    if (!s_ship.alive) return;
    /* Blink during invulnerability (toggle every 5 frames) */
    if (s_ship.invuln > 0 && ((s_ship.invuln / 5) & 1)) return;

    float x = s_ship.x, y = s_ship.y;
    bool  th = (buttons_read() & BTN_UP) != 0;

    draw_ship_at(x, y, s_ship.angle, th);

    /* Wrapped copies — ship radius ~12px */
    if (x - 12.0f < 0)         draw_ship_at(x + SCR_W, y, s_ship.angle, th);
    if (x + 12.0f >= SCR_W)    draw_ship_at(x - SCR_W, y, s_ship.angle, th);
    if (y - 12.0f < GAME_Y0)   draw_ship_at(x, y + GAME_H, s_ship.angle, th);
    if (y + 12.0f >= SCR_H)    draw_ship_at(x, y - GAME_H, s_ship.angle, th);
}

/* Draw one asteroid polygon at a given centre (used for wrapping) */
static void draw_asteroid_at(float cx, float cy, int shape, float angle, float scale)
{
    float ca = cosf(angle), sa = sinf(angle);
    float pvx[NVERTS], pvy[NVERTS];

    for (int i = 0; i < NVERTS; i++) {
        float lx = SHAPES[shape][i][0] * scale;
        float ly = SHAPES[shape][i][1] * scale;
        pvx[i] = cx + lx * ca - ly * sa;
        pvy[i] = cy + lx * sa + ly * ca;
    }
    for (int i = 0; i < NVERTS; i++) {
        int j = (i + 1) % NVERTS;
        fb_line((int)pvx[i], (int)pvy[i], (int)pvx[j], (int)pvy[j]);
    }
}

static void draw_asteroids(void)
{
    for (int i = 0; i < MAX_ASTEROIDS; i++) {
        const asteroid_t *a = &s_rocks[i];
        if (!a->active) continue;

        float r = ASTEROID_RADIUS[a->size];
        draw_asteroid_at(a->x, a->y, a->shape, a->angle, r);

        /* Wrapped copies */
        if (a->x - r < 0)         draw_asteroid_at(a->x + SCR_W,  a->y,         a->shape, a->angle, r);
        if (a->x + r >= SCR_W)    draw_asteroid_at(a->x - SCR_W,  a->y,         a->shape, a->angle, r);
        if (a->y - r < GAME_Y0)   draw_asteroid_at(a->x,          a->y + GAME_H, a->shape, a->angle, r);
        if (a->y + r >= SCR_H)    draw_asteroid_at(a->x,          a->y - GAME_H, a->shape, a->angle, r);
    }
}

static void draw_bullets(void)
{
    for (int i = 0; i < MAX_BULLETS; i++) {
        if (!s_bullets[i].active) continue;
        int bx = (int)s_bullets[i].x;
        int by = (int)s_bullets[i].y;
        /* 3×3 dot */
        fb_pixel(bx,     by);
        fb_pixel(bx + 1, by);
        fb_pixel(bx,     by + 1);
        fb_pixel(bx + 1, by + 1);
    }
}

static void draw_particles(void)
{
    for (int i = 0; i < MAX_PARTICLES; i++) {
        if (!s_parts[i].active) continue;
        fb_pixel((int)s_parts[i].x, (int)s_parts[i].y);
    }
}

/* Draw HUD in the top 16px using the 1-bit framebuffer font */
static void draw_hud(void)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "SCORE:%06d", s_score);
    fb_str(2, 4, buf);

    snprintf(buf, sizeof(buf), "LVL:%02d", s_level);
    fb_str(130, 4, buf);

    snprintf(buf, sizeof(buf), "LIVES:%d", s_lives);
    fb_str(236, 4, buf);

    /* Separator line */
    fb_line(0, GAME_Y0 - 1, SCR_W - 1, GAME_Y0 - 1);
}

/* ═══════════════════════════════════════════════════════════════════
 *  Spawn helpers
 * ═══════════════════════════════════════════════════════════════════ */

static void spawn_particles(float x, float y, int count, int lifetime)
{
    for (int n = 0; n < count; n++) {
        for (int i = 0; i < MAX_PARTICLES; i++) {
            if (s_parts[i].active) continue;
            float angle = randf() * 2.0f * (float)M_PI;
            float speed = randf_range(1.0f, 4.0f);
            s_parts[i].x        = x;
            s_parts[i].y        = y;
            s_parts[i].vx       = cosf(angle) * speed;
            s_parts[i].vy       = sinf(angle) * speed;
            s_parts[i].lifetime = lifetime;
            s_parts[i].active   = true;
            break;
        }
    }
}

/* Find a free asteroid slot; returns -1 if full */
static int alloc_rock(void)
{
    for (int i = 0; i < MAX_ASTEROIDS; i++)
        if (!s_rocks[i].active) return i;
    return -1;
}

static void spawn_rock(float x, float y, int size)
{
    int idx = alloc_rock();
    if (idx < 0) return;

    float speed = randf_range(ASTEROID_SPD_MIN[size], ASTEROID_SPD_MAX[size]);
    float angle = randf() * 2.0f * (float)M_PI;
    float spin  = randf_range(-ASTEROID_SPIN_MAX[size], ASTEROID_SPIN_MAX[size]);

    s_rocks[idx].x      = x;
    s_rocks[idx].y      = y;
    s_rocks[idx].vx     = cosf(angle) * speed;
    s_rocks[idx].vy     = sinf(angle) * speed;
    s_rocks[idx].angle  = randf() * 2.0f * (float)M_PI;
    s_rocks[idx].spin   = spin;
    s_rocks[idx].size   = size;
    s_rocks[idx].shape  = rand() % 4;
    s_rocks[idx].active = true;
}

/* Spawn a large asteroid on a random edge, aimed roughly inward */
static void spawn_edge_rock(void)
{
    float x, y;
    int edge = rand() % 4;
    switch (edge) {
    case 0: x = randf() * SCR_W;  y = (float)GAME_Y0;      break; /* top    */
    case 1: x = randf() * SCR_W;  y = (float)(SCR_H - 1);  break; /* bottom */
    case 2: x = 0.0f;             y = GAME_Y0 + randf() * GAME_H; break; /* left  */
    default:x = (float)(SCR_W-1); y = GAME_Y0 + randf() * GAME_H; break; /* right */
    }
    /* Point velocity toward screen centre with ±60° randomness */
    float dx = GAME_CX - x, dy = GAME_CY - y;
    float len = sqrtf(dx*dx + dy*dy);
    if (len < 1.0f) len = 1.0f;
    dx /= len; dy /= len;

    float rot = randf_range(-(float)M_PI / 3.0f, (float)M_PI / 3.0f);
    float ca  = cosf(rot), sa = sinf(rot);
    float vdx = dx * ca - dy * sa;
    float vdy = dx * sa + dy * ca;

    float speed = randf_range(ASTEROID_SPD_MIN[SZ_LARGE], ASTEROID_SPD_MAX[SZ_LARGE]);

    int idx = alloc_rock();
    if (idx < 0) return;

    s_rocks[idx].x      = x;
    s_rocks[idx].y      = y;
    s_rocks[idx].vx     = vdx * speed;
    s_rocks[idx].vy     = vdy * speed;
    s_rocks[idx].angle  = randf() * 2.0f * (float)M_PI;
    s_rocks[idx].spin   = randf_range(-ASTEROID_SPIN_MAX[SZ_LARGE], ASTEROID_SPIN_MAX[SZ_LARGE]);
    s_rocks[idx].size   = SZ_LARGE;
    s_rocks[idx].shape  = rand() % 4;
    s_rocks[idx].active = true;
}

/* ═══════════════════════════════════════════════════════════════════
 *  Level / game init
 * ═══════════════════════════════════════════════════════════════════ */

static void reset_ship(void)
{
    s_ship.x      = GAME_CX;
    s_ship.y      = GAME_CY;
    s_ship.vx     = 0.0f;
    s_ship.vy     = 0.0f;
    s_ship.angle  = 0.0f;
    s_ship.alive  = true;
    s_ship.invuln = SHIP_INVULN_FRAMES;
}

static void start_level(int level)
{
    memset(s_rocks,   0, sizeof(s_rocks));
    memset(s_bullets, 0, sizeof(s_bullets));
    memset(s_parts,   0, sizeof(s_parts));

    reset_ship();
    s_state = STATE_PLAYING;

    int num_large = 3 + (level - 1);
    if (num_large > 8) num_large = 8;
    for (int i = 0; i < num_large; i++)
        spawn_edge_rock();
}

static void game_init(void)
{
    srand((unsigned)esp_timer_get_time());
    s_score                = 0;
    s_lives                = 3;
    s_level                = 1;
    s_extra_life_threshold = EXTRA_LIFE_SCORE;
    start_level(1);
}

/* ═══════════════════════════════════════════════════════════════════
 *  Physics update
 * ═══════════════════════════════════════════════════════════════════ */

static button_t s_prev_held = BTN_NONE;

static void update_ship(button_t held)
{
    if (!s_ship.alive) return;

    /* Rotation */
    if (held & BTN_LEFT)  s_ship.angle -= SHIP_ROT_SPEED;
    if (held & BTN_RIGHT) s_ship.angle += SHIP_ROT_SPEED;

    /* Thrust — forward direction: (sin θ, -cos θ) in screen coords */
    if (held & BTN_UP) {
        s_ship.vx += sinf(s_ship.angle) * SHIP_THRUST_ACC;
        s_ship.vy -= cosf(s_ship.angle) * SHIP_THRUST_ACC;
        float spd = sqrtf(s_ship.vx * s_ship.vx + s_ship.vy * s_ship.vy);
        if (spd > SHIP_MAX_SPEED) {
            s_ship.vx = s_ship.vx / spd * SHIP_MAX_SPEED;
            s_ship.vy = s_ship.vy / spd * SHIP_MAX_SPEED;
        }
    }

    /* Drag */
    s_ship.vx *= SHIP_DRAG;
    s_ship.vy *= SHIP_DRAG;

    /* Move + wrap */
    s_ship.x = wrapf(s_ship.x + s_ship.vx, 0.0f, (float)SCR_W);
    s_ship.y = wrapf(s_ship.y + s_ship.vy, (float)GAME_Y0, (float)GAME_H);

    /* Fire — rising edge of B */
    bool b_now  = (held      & BTN_B) != 0;
    bool b_prev = (s_prev_held & BTN_B) != 0;
    if (b_now && !b_prev) {
        for (int i = 0; i < MAX_BULLETS; i++) {
            if (!s_bullets[i].active) {
                float sa = sinf(s_ship.angle);
                float ca = cosf(s_ship.angle);
                s_bullets[i].x        = s_ship.x + sa * 13.0f;
                s_bullets[i].y        = s_ship.y - ca * 13.0f;
                s_bullets[i].vx       = s_ship.vx + sa * BULLET_SPEED;
                s_bullets[i].vy       = s_ship.vy - ca * BULLET_SPEED;
                s_bullets[i].lifetime = BULLET_LIFETIME;
                s_bullets[i].active   = true;
                break;
            }
        }
    }

    if (s_ship.invuln > 0) s_ship.invuln--;
}

static void update_bullets(void)
{
    for (int i = 0; i < MAX_BULLETS; i++) {
        if (!s_bullets[i].active) continue;
        s_bullets[i].x = wrapf(s_bullets[i].x + s_bullets[i].vx, 0.0f, (float)SCR_W);
        s_bullets[i].y = wrapf(s_bullets[i].y + s_bullets[i].vy, (float)GAME_Y0, (float)GAME_H);
        if (--s_bullets[i].lifetime <= 0)
            s_bullets[i].active = false;
    }
}

static void update_asteroids(void)
{
    for (int i = 0; i < MAX_ASTEROIDS; i++) {
        if (!s_rocks[i].active) continue;
        s_rocks[i].angle = wrapf(s_rocks[i].angle + s_rocks[i].spin, 0.0f, 2.0f * (float)M_PI);
        s_rocks[i].x     = wrapf(s_rocks[i].x + s_rocks[i].vx, 0.0f, (float)SCR_W);
        s_rocks[i].y     = wrapf(s_rocks[i].y + s_rocks[i].vy, (float)GAME_Y0, (float)GAME_H);
    }
}

static void update_particles(void)
{
    for (int i = 0; i < MAX_PARTICLES; i++) {
        if (!s_parts[i].active) continue;
        s_parts[i].x += s_parts[i].vx;
        s_parts[i].y += s_parts[i].vy;
        if (--s_parts[i].lifetime <= 0)
            s_parts[i].active = false;
    }
}

/* ═══════════════════════════════════════════════════════════════════
 *  Collision detection
 * ═══════════════════════════════════════════════════════════════════ */

/* Destroy rock[idx]: award points, spawn fragments, spawn particles */
static void destroy_rock(int idx)
{
    asteroid_t *a = &s_rocks[idx];
    s_score += ASTEROID_SCORE[a->size];

    /* Extra life check */
    if (s_score >= s_extra_life_threshold) {
        s_lives++;
        s_extra_life_threshold += EXTRA_LIFE_SCORE;
        ESP_LOGI(TAG, "Extra life! lives=%d", s_lives);
    }

    spawn_particles(a->x, a->y, 8, PARTICLE_LIFETIME_ROCK);

    if (a->size > SZ_SMALL) {
        /* Two smaller fragments, velocities ≈ perpendicular to original.
         * Save position/velocity before deactivating: alloc_rock() may
         * return this same slot (idx), invalidating the pointer 'a'. */
        float ox = a->x, oy = a->y;
        float base_spd = sqrtf(a->vx * a->vx + a->vy * a->vy) + 0.5f;
        float ang1 = atan2f(a->vy, a->vx) + (float)M_PI / 4.0f;
        float ang2 = atan2f(a->vy, a->vx) - (float)M_PI / 4.0f;
        int child_size = a->size - 1;
        float cspd = randf_range(ASTEROID_SPD_MIN[child_size], ASTEROID_SPD_MAX[child_size]);
        cspd = (cspd + base_spd) * 0.5f;

        a->active = false;   /* free slot before allocating children */

        int idx1 = alloc_rock();
        if (idx1 >= 0) {
            s_rocks[idx1].x      = ox;
            s_rocks[idx1].y      = oy;
            s_rocks[idx1].vx     = cosf(ang1) * cspd;
            s_rocks[idx1].vy     = sinf(ang1) * cspd;
            s_rocks[idx1].angle  = randf() * 2.0f * (float)M_PI;
            s_rocks[idx1].spin   = randf_range(-ASTEROID_SPIN_MAX[child_size], ASTEROID_SPIN_MAX[child_size]);
            s_rocks[idx1].size   = child_size;
            s_rocks[idx1].shape  = rand() % 4;
            s_rocks[idx1].active = true;
        }
        int idx2 = alloc_rock();
        if (idx2 >= 0) {
            s_rocks[idx2].x      = ox;
            s_rocks[idx2].y      = oy;
            s_rocks[idx2].vx     = cosf(ang2) * cspd;
            s_rocks[idx2].vy     = sinf(ang2) * cspd;
            s_rocks[idx2].angle  = randf() * 2.0f * (float)M_PI;
            s_rocks[idx2].spin   = randf_range(-ASTEROID_SPIN_MAX[child_size], ASTEROID_SPIN_MAX[child_size]);
            s_rocks[idx2].size   = child_size;
            s_rocks[idx2].shape  = rand() % 4;
            s_rocks[idx2].active = true;
        }
    } else {
        a->active = false;
    }
}

static void check_collisions(void)
{
    /* Bullet–asteroid */
    for (int b = 0; b < MAX_BULLETS; b++) {
        if (!s_bullets[b].active) continue;
        for (int r = 0; r < MAX_ASTEROIDS; r++) {
            if (!s_rocks[r].active) continue;
            float dx = s_bullets[b].x - s_rocks[r].x;
            float dy = s_bullets[b].y - s_rocks[r].y;
            float hit_r = ASTEROID_RADIUS[s_rocks[r].size] + 3.0f;
            if (dx*dx + dy*dy < hit_r * hit_r) {
                s_bullets[b].active = false;
                destroy_rock(r);
                break;
            }
        }
    }

    /* Ship–asteroid (skipped while invulnerable or ship not alive) */
    if (!s_ship.alive || s_ship.invuln > 0) return;

    for (int r = 0; r < MAX_ASTEROIDS; r++) {
        if (!s_rocks[r].active) continue;
        float dx = s_ship.x - s_rocks[r].x;
        float dy = s_ship.y - s_rocks[r].y;
        float hit_r = SHIP_RADIUS + ASTEROID_RADIUS[s_rocks[r].size];
        if (dx*dx + dy*dy < hit_r * hit_r) {
            /* Ship destroyed */
            s_ship.alive = false;
            spawn_particles(s_ship.x, s_ship.y, 16, PARTICLE_LIFETIME_SHIP);
            s_lives--;
            if (s_lives <= 0) {
                s_state       = STATE_GAME_OVER;
                s_state_timer = 120;   /* 4 s — wait before showing overlay */
            } else {
                s_state       = STATE_SHIP_DEAD;
                s_state_timer = 90;    /* 3 s respawn delay */
            }
            return;
        }
    }
}

/* ═══════════════════════════════════════════════════════════════════
 *  Screen overlays (use standard display API — called before/after
 *  the framebuffer is in use so windows can be set freely)
 * ═══════════════════════════════════════════════════════════════════ */

static void show_title_screen(void)
{
    display_fill(DISPLAY_COLOR_BLACK);

    /* Big "ASTEROIDS" title */
    const char *title = "ASTEROIDS";
    int tw = (int)strlen(title) * DISPLAY_FONT_W * 3;
    display_draw_string((SCR_W - tw) / 2, 60,
                        title, DISPLAY_COLOR_WHITE, DISPLAY_COLOR_BLACK, 3);

    /* Subtitle */
    const char *sub = "BYUI eBadge V4";
    int sw = (int)strlen(sub) * DISPLAY_FONT_W;
    display_draw_string((SCR_W - sw) / 2, 110,
                        sub, DISPLAY_RGB565(100, 180, 255), DISPLAY_COLOR_BLACK, 1);

    /* Controls */
    static const char *ctrl[] = {
        "LEFT/RIGHT : Rotate",
        "UP         : Thrust",
        "B          : Fire",
    };
    for (int i = 0; i < 3; i++) {
        int cw = (int)strlen(ctrl[i]) * DISPLAY_FONT_W;
        display_draw_string((SCR_W - cw) / 2, 145 + i * 14,
                            ctrl[i], DISPLAY_COLOR_WHITE, DISPLAY_COLOR_BLACK, 1);
    }

    if (s_hiscore > 0) {
        char hbuf[32];
        snprintf(hbuf, sizeof(hbuf), "BEST: %06d", s_hiscore);
        int hbw = (int)strlen(hbuf) * DISPLAY_FONT_W;
        display_draw_string((SCR_W - hbw) / 2, 200,
                            hbuf, DISPLAY_COLOR_YELLOW, DISPLAY_COLOR_BLACK, 1);
    }

    const char *start = "A : START     B : EXIT MENU";
    int stw = (int)strlen(start) * DISPLAY_FONT_W;
    display_draw_string((SCR_W - stw) / 2, 220,
                        start, DISPLAY_COLOR_GREEN, DISPLAY_COLOR_BLACK, 1);
}

static void show_gameover_screen(void)
{
    /* Overdraw the current black framebuffer region */
    const char *go = "GAME OVER";
    int gw = (int)strlen(go) * DISPLAY_FONT_W * 3;
    display_draw_string((SCR_W - gw) / 2, 80,
                        go, DISPLAY_COLOR_RED, DISPLAY_COLOR_BLACK, 3);

    char sbuf[32];
    snprintf(sbuf, sizeof(sbuf), "SCORE: %06d", s_score);
    if (s_score > s_hiscore) {
        s_hiscore = s_score;
        const char *hs = "NEW HIGH SCORE!";
        int hw = (int)strlen(hs) * DISPLAY_FONT_W * 2;
        display_draw_string((SCR_W - hw) / 2, 130,
                            hs, DISPLAY_COLOR_YELLOW, DISPLAY_COLOR_BLACK, 2);
        int sw = (int)strlen(sbuf) * DISPLAY_FONT_W;
        display_draw_string((SCR_W - sw) / 2, 158,
                            sbuf, DISPLAY_COLOR_WHITE, DISPLAY_COLOR_BLACK, 1);
    } else {
        int sw = (int)strlen(sbuf) * DISPLAY_FONT_W * 2;
        display_draw_string((SCR_W - sw) / 2, 138,
                            sbuf, DISPLAY_COLOR_WHITE, DISPLAY_COLOR_BLACK, 2);
    }

    const char *hint = "A : PLAY AGAIN     B : EXIT";
    int hw = (int)strlen(hint) * DISPLAY_FONT_W;
    display_draw_string((SCR_W - hw) / 2, 215,
                        hint, DISPLAY_COLOR_GREEN, DISPLAY_COLOR_BLACK, 1);
}

static void show_level_banner(int level)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "LEVEL  %d", level);
    int bw = (int)strlen(buf) * DISPLAY_FONT_W * 2;
    display_draw_string((SCR_W - bw) / 2, GAME_CY - 8,
                        buf, DISPLAY_COLOR_WHITE, DISPLAY_COLOR_BLACK, 2);
}

/* ═══════════════════════════════════════════════════════════════════
 *  Main game loop helpers
 * ═══════════════════════════════════════════════════════════════════ */

static bool any_rocks_active(void)
{
    for (int i = 0; i < MAX_ASTEROIDS; i++)
        if (s_rocks[i].active) return true;
    return false;
}

static void render_frame(void)
{
    fb_clear();
    draw_hud();
    draw_asteroids();
    draw_ship();
    draw_bullets();
    draw_particles();
    fb_flush();
}

/* ═══════════════════════════════════════════════════════════════════
 *  Public entry point
 * ═══════════════════════════════════════════════════════════════════ */

void asteroids_run(void)
{
    ESP_LOGI(TAG, "asteroids_run() entered");

    s_hiscore = 0;

    /* ── Title screen loop ────────────────────────────────────────── */
title_screen:
    s_state = STATE_TITLE;
    show_title_screen();
    for (;;) {
        button_t btn = buttons_wait_event(0);
        if (btn & BTN_A) break;          /* start game */
        if (btn & BTN_B) goto done;      /* exit to menu */
    }

    /* ── New game ─────────────────────────────────────────────────── */
    game_init();
    buttons_flush_events();
    s_prev_held = BTN_NONE;

    /* ── Game loop ────────────────────────────────────────────────── */
    for (;;) {
        int64_t t0 = esp_timer_get_time();

        button_t held = buttons_read();

        switch (s_state) {
        /* ── Playing ─────────────────────────────────────────────── */
        case STATE_PLAYING:
            update_ship(held);
            update_bullets();
            update_asteroids();
            update_particles();
            check_collisions();

            /* Level clear? */
            if (!any_rocks_active()) {
                s_state       = STATE_LEVEL_CLEAR;
                s_state_timer = 60;    /* 2 s */
            }
            break;

        /* ── Ship just exploded — wait before respawn / game-over ── */
        case STATE_SHIP_DEAD:
            update_asteroids();
            update_particles();
            if (--s_state_timer <= 0) {
                reset_ship();
                s_state = STATE_PLAYING;
            }
            break;

        /* ── Level clear flash ────────────────────────────────────── */
        case STATE_LEVEL_CLEAR:
            update_particles();
            if (--s_state_timer <= 0) {
                s_level++;
                start_level(s_level);
            }
            break;

        /* ── Game over — show overlay after particles fade ────────── */
        case STATE_GAME_OVER:
            update_particles();
            if (--s_state_timer == 0) {
                /* Render one last black frame so overlay is on black */
                render_frame();
                show_gameover_screen();
            }
            if (s_state_timer <= 0) {
                button_t btn = buttons_wait_event(50);
                if (btn & BTN_A) goto title_screen; /* play again */
                if (btn & BTN_B) goto done;         /* exit */
                /* keep waiting */
                s_prev_held = held;
                continue;
            }
            break;

        default: break;
        }

        /* ── Render ───────────────────────────────────────────────── */
        render_frame();

        /* Level-clear banner overlaid on top of black frame */
        if (s_state == STATE_LEVEL_CLEAR)
            show_level_banner(s_level);

        s_prev_held = held;

        /* ── Frame timing — busy-wait remainder to hit 30 FPS ─────── */
        int64_t elapsed = esp_timer_get_time() - t0;
        if (elapsed < TARGET_FRAME_US) {
            vTaskDelay(pdMS_TO_TICKS((TARGET_FRAME_US - elapsed) / 1000));
        }
    }

done:
    display_fill(DISPLAY_COLOR_BLACK);
    ESP_LOGI(TAG, "asteroids_run() exiting, hiscore=%d", s_hiscore);
}
