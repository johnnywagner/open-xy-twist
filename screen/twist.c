// twist (the file was squelch.c, and blade's screen until 24 Nov): the guide's Truchet example (ui-manifesto/synth-screens.md,
// "Truchet"), on twist's knobs.
// A field of quarter-arc tiles edge to edge under the header, in four column groups coded by the
// encoder greys (323232, 4B4B4B, 969696, CDCDCD: lines only, so encoder 1 takes 323232). Each knob turns
// more of its group's tiles, so rows of waves break into loops; each tile has its own fixed threshold, so
// a knob says how much and never which, and nothing flickers.
//   tone, pinch, res, drive: one column group each, left to right (since 25 Nov;
//   the knobs were squelch, res, throat, drive)
// A turning tile eases round its quarter turn. A note turns a few tiles at random for a moment.
// Building it: 180 tiles, one node each: both of a tile's arcs are one element of two outlines (art_path2), so 180
// nodes, not 360. The OP-XY reads every node's artwork and finds each by name as the page opens, so 360 opened
// slowly (stock's own pages have 9 to 40). The SDK's docs keep an element to one outline; two small ones is a
// device test (26 Nov). Each tile turns about its centre. Drawn as lightly as stock's Dissolve draws its noise
// squares: each arc a plain fill of ten points in the colour the artwork gives it, never repainted (so never
// stroked), and a tile's node moves only while it turns.
#include "common.h"

#define T 24                // 20 columns of 24 px: each knob's five columns span its 120 px of the header
                            // above, edge to edge (25 px tiles overhung the screen by 10 px each side; 26 Nov)
#define COLS 20
#define ROWS 9                  // the last row runs off the screen's bottom edge
#define ARC 5                   // points along each edge of an arc's ribbon: four straight pieces a quarter turn
#define TILES (COLS * ROWS)
#define X0 (240 - COLS * T / 2)
#define Y0 20
#define KICKS 6

typedef struct {
    sc_life life;
    i16 angle[TILES];        // tenths of a degree, eased toward 0 or 900
    u16 kicked[KICKS];       // tiles a note turned
    u32 seed;
    u8 ready;
    u16 entrance;
} twist_state;

// The guide kit's cell_random(i, j, 7) is fixed for each tile. Build its
// 20 x 9 table at compile time in both the C preview and the C++ machine.
#define TILE_STEP(x, k) ((x) * 1103515245u + (k) * 2654435761u + 12345u)
#define TILE_MIX(x) (((x) ^ ((x) >> 13)) * 0x5bd1e995u)
#define TILE_LOW(x) ((u16)((x) ^ ((x) >> 15)))
#define TILE_AT(i, j) TILE_LOW(TILE_MIX(TILE_STEP(TILE_STEP(TILE_STEP(0u, i), j), 7)))
#define TILE_FIVE(i, j) TILE_AT(i, j), TILE_AT(i+1, j), TILE_AT(i+2, j), TILE_AT(i+3, j), TILE_AT(i+4, j)
#define TILE_ROW(j) TILE_FIVE(0, j), TILE_FIVE(5, j), TILE_FIVE(10, j), TILE_FIVE(15, j)
static const u16 threshold[TILES] = {
    TILE_ROW(0), TILE_ROW(1), TILE_ROW(2), TILE_ROW(3), TILE_ROW(4),
    TILE_ROW(5), TILE_ROW(6), TILE_ROW(7), TILE_ROW(8)
};
#undef TILE_ROW
#undef TILE_FIVE
#undef TILE_AT
#undef TILE_LOW
#undef TILE_MIX
#undef TILE_STEP

static void art(xyd_art *a) {
    float p[8 * ARC];
    art_begin(a, 0, 0, TILES, 4);
    sc_panel(a, 1);
    static const u32 code[4] = {G_32, G_4B, G_96, G_CD};
    for (u32 t = 0; t < TILES; t++) {
        const u32 i = t % COLS, q = i * 4 / COLS;
        for (u32 h = 0; h < 2; h++) {   // the arc about the tile's top-left corner, then the bottom-right one
            // 3.4 px wide: the 2.4 px ribbon and the 1 px stroke the device used to draw round it
            const float cx = h ? T / 2.f : -T / 2.f, cy = cx, a0 = h ? ART_PI : 0, r = T / 2.f, w = 3.4f;
            float *o = p + 4 * ARC * h;
            for (u32 k = 0; k < ARC; k++) {
                const float ang = a0 + ART_PI / 2 * k / (ARC - 1);
                const u32 back = 2 * ARC - 1 - k;
                o[2 * k] = cx + (r + w / 2) * art_cos(ang); o[2 * k + 1] = cy + (r + w / 2) * art_sin(ang);
                o[2 * back] = cx + (r - w / 2) * art_cos(ang); o[2 * back + 1] = cy + (r - w / 2) * art_sin(ang);
            }
        }
        art_path2(a, (int)t, p, 2 * ARC, 2 * ARC, code[q], ART_NONE, 0);
    }
    for (u32 q = 0; q < 4; q++) art_palette(a, q, code[q], code[q], 0);
}
static void reset(void *s) { twist_state *b = (twist_state *)s; b->life.ready = 0; xyd_notes_reset(&b->life.notes); b->ready = 0; }

static void display(void *sv, const xyd_input *in, xyd_frame *f) {
    twist_state *s = (twist_state *)sv;
    const sc_note n = sc_life_update(&s->life, in, 40);
    static const char *const titles[4] = {"tone", "pinch", "res", "drive"};
    sc_own_header(f, in, titles);   // the header shows each knob 00..99, as stock synths do
    const int first = !s->ready;   // the page just opened (reset clears ready): show the knobs as they are now
    // Enter 80 ticks into the 384-tick wave, with the first pairs already
    // turning. Only the display pose advances. Keep note and knob clocks live.
    // Include the frame that removes the last entrance offset.
    const int refresh = first || s->entrance;
    const i32 left = sc_entrance(&s->entrance, in, first, 384 - 80);
    // Keep the original spacing between columns and the same turning speed.
    const i32 wave = left ? (left * 29 + 12) / 24 : 0;
    if (first) { s->ready = 1; s->seed = 1; for (u32 k = 0; k < KICKS; k++) s->kicked[k] = 0xffff; }
    // a note: a few tiles turn for a moment (0.35 s)
    if (n.fresh && !in->reduced_motion)
        for (u32 k = 0; k < KICKS; k++) { s->seed = s->seed * 1103515245u + 12345u; s->kicked[k] = (u16)((s->seed >> 16) % TILES); }
    const int kicking = s->life.since < 360 && !in->reduced_motion;
    // A repeated pick cancels the earlier turn, just as two flips do.
    u32 flip_mask[(TILES + 31) / 32] = {};
    if (kicking) for (u32 k = 0; k < KICKS; ++k) {
        const u32 t = s->kicked[k];
        if (t < TILES) flip_mask[t >> 5] ^= 1u << (t & 31);
    }
    u32 knob[4];
    for (u32 q = 0; q < 4; ++q) knob[q] = (u32)xyd_amount(in->parameters[q]) << 6;
    for (u32 t = 0, i = 0, j = 0; t < TILES; t++, i = i + 1 < COLS ? i + 1 : 0, j += i == 0) {   // i, j: t's column, row
        const u32 q = (i * 205) >> 10;     // i * 4 / COLS (COLS 20) without a divide
        int flip = threshold[t] < knob[q];
        flip ^= (flip_mask[t >> 5] >> (t & 31)) & 1;
        const i32 target = flip ? 900 : 0;
        i32 a = first ? target : s->angle[t];
        if (a != target) xyd_ease(&a, target, in, 260);
        if (!refresh && s->angle[t] == a) continue;
        s->angle[t] = (i16)a;
        const i32 x = (X0 + (i32)i * T + T / 2) << 10, y = (Y0 + (i32)j * T + T / 2) << 10;
        // Unwind two tiles per column, left to right. Offset only the pose,
        // so turns from the knobs and note kicks carry on underneath.
        if (left) {
            const u32 row = (i * 3 + (i >> 1)) & 7u;
            if (j == row || j == ((row + 5) & 7u)) {
                const i32 delay = (i32)i * 16;
                // 6554 / 1024 maps the 160-tick turn to Q10 without a divide.
                const i32 amount = sc_smooth(((wave + delay - 304) * 6554) >> 10);
                const i32 turn = (900 * amount + 512) >> 10;
                a += j == row ? turn : -turn;
            }
        }
        xyd_place(f, t, x, y, XYD_UNIT, q, XYD_KEEP);   // the artwork's own fill, never repainted
        static const xyd_turn_t quarter = {0, XYD_UNIT};
        if (a) xyd_turn(f, t, a == 900 ? quarter : xyd_rotation(a));
    }
}

typedef twist_state sc_state;   // the screen's state by one name, so a machine can check it fits its DisplayState
const xyd_screen screen_twist = {"twist", {"tone", "pinch", "res", "drive"}, sizeof(twist_state), art, reset, display};
