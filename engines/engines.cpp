// Synthlab engines: resonator, additive, barcode, ether, twist, gem (docs/ENGINES.md for what each knob does).
// Each one: a control routine once per 64-sample block (pitch, knob curves, coefficients, all in log2 through
// one exp2 table), then short sample loops with their state in registers, as stock's voices do.
// Change anything here, then run tools/test.sh: the golden test says whether any engine's sound changed.
#include "engines.h"

// Gem's anti-alias taper for an operator at increment inc, 20 (0.5 - f/fs)^4, Q30 (barcode and gem)
static inline q31 fm_nf(u32 inc) {
    if (inc >= 0x80000000u) return 0;
    q31 u = HALF - (q31)(inc >> 1);
    return mul(sq(sq(u)), QF(0.625)) << 4;
}
#define L2_FS Q16(15.428491)            // log2(44100)
#define L2_NYQ Q16(30.728)                    // log2 of ~18.3 kHz as a phase increment, Q16
#define NYQ_CAP 0x6a000000u             // ~18.3 kHz as a phase increment
#define HALF_CAP 0x3a000000u            // ~10 kHz: the half rate's top (resonator)
#define ADDITIVE_CAP 0x67580000u  // ~17.8 kHz: additive's, two semitones under ~20 kHz (additive_set)

static void zero(void *p, int bytes) {
    u32 *w = (u32 *)p;
    for (int i = 0; i < bytes / 4; ++i) w[i] = 0;
}
// The segment of a knob split into n equal parts, and the fraction inside it (clamped at the top).
INL int seg_of(q31 v, int n, q31 *frac) {
    int i = stepn(v, n);
    if (i >= n) { *frac = Q1; return n - 1; }
    *frac = stepfrac(v, n);
    return i;
}
// sqrt(eps) for a ring time, as eps_t60 gives eps.
INL q31 sqrt_eps_t60(i32 t60) { return (q31)exp2s((Q16(18.36) - t60 + Q16(31)) >> 1, 0); }
// A half-sine mallet: increment and amplitude for a hit lasting 2^l2t seconds, its area held.
INL void mallet(i32 l2t, q31 level, u32 *inc, q31 *amp) {
    *inc = exp2s(Q16(32) - l2t - L2_FS, 0);                  // (at the half rate)
    if (*inc > 0x2aaaaaaau) *inc = 0x2aaaaaaau;              // at least three samples, or the pulse falls between them
    *amp = mul(mul(QF(0.9), (q31)*inc), level);
}

#define NOINL static __attribute__((noinline))
// To the output rate: the half-band's two allpass paths at the half rate (each 2 first-order sections; old Resonator's),
// the even outputs from one, the odd from the other. Worked at half scale, so no state overflows.
static const q31 HB_C[4] = { 291422081, 914074010, 1498467125, 1944787603 };
// (Q4 1: the input is at a quarter scale, as resonator sums it, so it is doubled, saturating, where the others are halved;
// Q4 2: at half scale already, as ether sums it.)
template <int Q4> NOINL q31 half_up(Half *z, const q31 *in, q31 *out) {
    q31 pk = 0;
    q31 h = z->h, a0 = z->a0, a1 = z->a1, b0 = z->b0, b1 = z->b1;
    const q31 c0 = HB_C[0], c1 = HB_C[1], c2 = HB_C[2], c3 = HB_C[3];
    for (int n = HB; n; --n) {
        const q31 s = Q4 == 1 ? adds(in[0], in[0]) : Q4 == 2 ? in[0] : in[0] >> 1; ++in;
        const q31 t0 = adds(mul(c0, subs(s, a0)), h), t1 = adds(mul(c2, subs(t0, a1)), a0);   // (saturating: a full-scale
        const q31 u0 = adds(mul(c1, subs(s, b0)), h), u1 = adds(mul(c3, subs(u0, b1)), b0);   // pulse swings the states past it)
        h = s; a0 = t0; a1 = t1; b0 = u0; b1 = u1;
        if (Q4 == 1) { out[0] = t1; out[1] = u1; out += 2;   // (rounded and doubled after: rs_pass, from the peak)
            const q31 ax = t1 ^ (t1 >> 31), ay = u1 ^ (u1 >> 31); pk = ax > pk ? ax : pk; pk = ay > pk ? ay : pk; continue; }
        out[0] = adds(t1, t1); out[1] = adds(u1, u1); out += 2;
    }
    z->h = h; z->a0 = a0; z->a1 = a1; z->b0 = b0; z->b1 = b1;
    return pk;
}
// ----------------------------------------------------------------------------
// 5. twist: a saw through a resonant filter that sweeps down once every cycle. tone, pinch, res, drive.
// ----------------------------------------------------------------------------
// The cutoff jumps up at the start of every period of the note and falls back within it, so each cycle
// is its own little "bwow": a wet, vocal squelch that is still a steady tone on its note (the same
// thing happens every cycle; equally loud at every setting, TW_LEVEL). Tone is how far it jumps (one octave to seven), focus the filter's
// resonance, res a second resonance in the throat (below), drive how hard the filter's output is clipped: clean at 00; then the resonant peaks tear, a gritty,
// acid squelch by 99. The filter is a state-variable one at twice the sample rate.
//   res (the throat): a second, still resonance (band-pass, Q 14) the saw also feeds, from the note's 2nd harmonic up to its 24th, rising in
//     level off 00: the sweep squelches past a ringing note in the mouth
// Twist's output level: 8 times at the output (the filter leaves little), 0.92 the level velocity 0.8 gave before the OP-XY's
// own velocity took it over, 1.29 (+2.2 dB, 30 Nov 2026: still quiet beside stock's; the loudest settings' peaks reach full scale)
#define TW_OUT (0.92 * 1.29 / 2)   // (halved for the shift of 3: 0.92 x 1.29 x 4 as before)
// Twist's last stage while drive or the level moves: both ramped across the block from where the last one ended, so turning
// drive never steps the sound (out of line: a held setting runs the plain loop).
NOINL void twist_ramp(Twist *s, Dc *dcp, const TwistK *k, const q31 *y, q31 *out) {
    Dc dc = *dcp;
    q31 g = s->pdg, l = s->plv;
    const q31 gd = (k->dg - g) >> 6, ld = (k->lvl - l) >> 6;  // (BLOCK 64)
    for (int n = BLOCK; n; --n) {
        g += gd; l += ld;
        const q31 d = sat_shlk<7>(mul(*y++, g));
        const q31 h = mul(d, QF(0.75) - (sq(d) >> 2));
        *out++ = sat_shlk_out<3>(dc_tick(&dc, mul(h, l)));
    }
    s->pdg = k->dg; s->plv = k->lvl;
    *dcp = dc;
}
// Two passes, so each keeps its values in registers (the Blackfin has eight): the sweep and the saw into a buffer, then the
// filters over it.
static __attribute__((noinline)) void twist_loop(Twist *s, const TwistK *k, q31 *out) {
    q31 fb[BLOCK], xb[BLOCK];
    {
        q31 e = s->e;
        u32 ph = s->ph;
        const u32 inc = k->inc, inv = k->inv;
        const q31 kd = k->kd;
        u32 p = ph;
        q31 *f = fb;
        const q31 *ft = s->ft;
        for (int n = BLOCK; n; --n) {
            p += inc;
            const q31 en = mul(e, kd);
            e = p < inc ? Q1 : en;                            // the sweep: full at each period's start, falling within it
            const q31 *c = ft + (e >> 26);                    // its cutoff, from the table (twist_table)
            *f++ = c[0] + mul(c[1] - c[0], (e << 5) & 0x7fffffff);
        }
        q31 *x = xb;
        for (int n = BLOCK; n; --n) { ph += inc; *x++ = saw_blep(ph, inc, inv) >> 4; }
        s->e = e; s->ph = ph;
    }
    {
        q31 lo = s->lo, bp = s->bp;
        const q31 q = k->g[0];
        q31 *fp = fb; const q31 *ip = xb;
        for (int n = BLOCK; n; --n) {                         // the state-variable filter, at twice the sample rate
            const q31 f = *fp, in = *ip++;
            lo = adds(lo, mul(f, bp) << 1);
            q31 hp = subs(subs(in, lo), mul(q, bp));
            bp = adds(bp, mul(f, hp) << 1);
            lo = adds(lo, mul(f, bp) << 1);
            hp = subs(subs(in, lo), mul(q, bp));
            bp = adds(bp, mul(f, hp) << 1);
            *fp++ = lo;
        }
        s->lo = lo; s->bp = bp;
    }
    if (k->g[1]) {                                            // (res at 00: no throat, its state left where it was)
        q31 t1 = s->t1, t2 = s->t2;
        const q31 tf = k->g[2], tq = k->tq, x = k->g[1];
        q31 *y = fb; const q31 *in = xb;
        for (int n = BLOCK; n; --n) {                         // res's still resonance, fed by the same saw
            t1 = adds(t1, mul(tf, t2) << 1);
            q31 h2 = subs(subs(*in++, t1), mul(tq, t2));
            t2 = adds(t2, mul(tf, h2) << 1);
            *y = adds(*y, mul(t2, x)); ++y;
        }
        s->t1 = t1; s->t2 = t2;
    }
    {
        Dc dc = s->dc;
        const q31 dg = k->dg, lvl = k->lvl;
        const q31 *y = fb;
        if (dg == s->pdg && lvl == s->plv) {
            for (int n = BLOCK; n; --n) {
                const q31 d = sat_shlk<7>(mul(*y++, dg));     // the filter driven into a clipper: its resonance tears
                const q31 h = mul(d, QF(0.75) - (sq(d) >> 2));   // (soft_clip at half scale, d (3 - d^2) / 4: never past 1/2)
                *out++ = sat_shlk_out<3>(dc_tick(&dc, mul(h, lvl)));
            }
        } else twist_ramp(s, &dc, k, y, out);                // drive or the level moved: both ramped across the block, no step
        s->dc = dc;
    }
}
// The cutoff for the sweep's 33 levels, 0 .. 1 (the SVF's coefficient, at twice the rate), worked out again only when the note or
// tone moves: lb where it falls back to, dep how far above it the sweep starts (log2 increments, Q16). Eleven points a block,
// from the bottom up, each pass from the settings it started with; a move during one starts another after it, so a held
// note ends on exactly the table worked out at once (the cutoff follows a bend up to six blocks, 9 ms, behind: inaudible).
NOINL void twist_table(Twist *s, int n) {
    if (s->tb > 32) {
        if (!s->td) return;
        s->tb = 0; s->td = 0;
        const i32 lb = s->tbk[0], dep = s->tbk[1];
        s->ts = lb != s->tl; s->tl = lb;                      // (the note moved: this pass is taken at once, as before)
        // the increments a 32nd of dep apart: a geometric series, from the bottom up, held at the top (~14 kHz)
        s->tr = (q31)exp2s(dep >> 5, 30);                     // the step, Q30 (1 .. 1.17)
        s->tc = lb >= Q16(30.3) ? (q31)exp2s_u31(Q16(30.3)) : (q31)exp2s_u31(lb);
    }
    const q31 top = (q31)exp2s_u31(Q16(30.3)), r = s->tr;
    q31 c = s->tc;
    int i = s->tb;
    for (const int e = i + n > 33 ? 33 : i + n; i < e; ++i) {
        const q31 f = sin_fast((u32)c >> 2);
        s->ftt[i] = f; if (s->ts) s->ft[i] = f;
        const q31 m = mul(c, r);                              // c r / 2
        c = m >= (top >> 1) ? top : m << 1;
    }
    s->tc = c; s->tb = i;
    if (!s->ts) s->gt = 24;                                   // (tone moved: the table glides there)
}
// The level that holds twist equally loud at every setting of its knobs (tools/measure/twist_level.cpp measures it and fits these):
// log2 of the gain after the clipper (Q8 octaves), a sum of four 9 x 9 tables, each drawn straight between its points. Only the
// level: the clipper sees what it did before.
static const int16_t TW_LEVEL[4][9][9] = {
    // tone x focus
    {
        { -235, -213, -191, -159, -112,  -55,   12,   84,  159, },
        { -243, -207, -160, -104,  -36,   36,  111,  189,  266, },
        { -238, -179, -111,  -41,   26,   91,  159,  229,  300, },
        { -237, -179, -126,  -87,  -53,  -16,   32,   92,  159, },
        { -241, -180, -114,  -45,   25,   83,  133,  186,  247, },
        { -246, -182, -115,  -46,   26,   94,  156,  212,  271, },
        { -248, -183, -115,  -47,   21,   82,  127,  154,  175, },
        { -249, -183, -114,  -45,   27,   96,  159,  204,  229, },
        { -250, -183, -112,  -42,   30,  102,  172,  236,  288, },
    },
    // tone x res
    {
        {   13,    4,   14,  -12,  -13,   -5,   -3,   -1,    2, },
        {   22,    8,    3,  -15,  -17,   -5,   -3,    0,    4, },
        {   36,  -14,    4,  -37,  -23,    4,    6,    9,   16, },
        {   28,  -12,  -12,  -31,  -19,   -1,    8,   17,   20, },
        {   40,    6,    5,  -58,  -54,   -8,   13,   22,   33, },
        {   47,   13,   -8,  -55,  -32,  -10,   -6,   15,   34, },
        {   48,    1,    5,  -50,  -32,  -12,    2,   20,   17, },
        {   52,    4,   -2,  -48,  -42,  -13,    7,   17,   26, },
        {   57,   -2,    0,  -51,  -48,   -8,    3,   17,   31, },
    },
    // focus x res
    {
        {   26,   -3,    0,  -23,  -23,   -6,    4,    9,   12, },
        {   16,   -5,    0,  -13,  -15,   -3,    4,    7,   10, },
        {   10,   -6,   -1,   -7,  -10,   -2,    3,    5,    7, },
        {    6,   -4,   -1,   -3,   -5,   -1,    2,    3,    4, },
        {    1,   -1,    0,    0,   -1,   -1,    1,    0,    1, },
        {   -3,    3,    0,    3,    5,    1,   -1,   -2,   -3, },
        {  -11,    6,    0,    8,   11,    3,   -2,   -5,   -8, },
        {  -19,    6,    0,   14,   17,    5,   -4,   -7,  -12, },
        {  -25,    5,   -1,   21,   22,    6,   -5,   -9,  -15, },
    },
    // focus x drive
    {
        {  167,   26, -111, -240, -353, -442, -509, -552, -580, },
        {   79,  -61, -197, -324, -432, -517, -578, -616, -641, },
        {  -10, -150, -284, -407, -509, -589, -645, -680, -703, },
        { -100, -238, -370, -488, -585, -659, -711, -744, -765, },
        { -191, -328, -457, -570, -661, -730, -778, -809, -830, },
        { -281, -417, -543, -652, -737, -801, -845, -875, -895, },
        { -371, -506, -630, -734, -814, -873, -913, -941, -960, },
        { -460, -594, -716, -817, -892, -946, -982,-1007,-1024, },
        { -548, -681, -801, -899, -969,-1017,-1049,-1070,-1085, },
    },
};
static const uint8_t TW_PAIR[4][2] = { { 0, 1 }, { 0, 2 }, { 1, 2 }, { 1, 3 } };   // the knobs each table reads
// One of the four tables at the knobs (log2 gain, Q8).
NOINL i32 twist_level1(const q31 *p, int t) {
    q31 fa, fb;
    const int a = seg_of(p[TW_PAIR[t][0]], 8, &fa), b = seg_of(p[TW_PAIR[t][1]], 8, &fb);
    const int16_t *r0 = TW_LEVEL[t][a], *r1 = TW_LEVEL[t][a + 1];
    const i32 x0 = r0[b] + mul(r0[b + 1] - r0[b], fb), x1 = r1[b] + mul(r1[b + 1] - r1[b], fb);
    return x0 + mul(x1 - x0, fa);
}
// What focus, res and drive set, with the level that holds twist even at them: eight steps, one a block, from the knobs
// a pass started with (lpk), taken up together at its end, so drive's gain never runs ahead of the level that tames it.
// A move during a pass starts another after it, so held knobs end on exactly what they'd give at once.
NOINL void twist_level(Twist *s, int n) {
    if (s->lt > 7) {
        if (!s->ld) return;
        s->lt = 0; s->ld = 0; s->lg = 0;
        for (int i = 0; i < 4; ++i) s->lpk[i] = s->kp[i];
    }
    const q31 *p = s->lpk;
    for (; n && s->lt < 8; --n, ++s->lt) {
        if (s->lt < 4) s->lg += twist_level1(p, s->lt);
        else if (s->lt == 4) {
            s->nq = exp2q(-mul(Q16(4.2), p[1]));             // focus: 1 / Q, 1 .. 1/18
            s->nx = p[2] > QF(0.06) ? QF(0.5) : sat_shl(mul(p[2], QF(0.521)), 4);   // res, rising in level off 00
        } else if (s->lt == 5) s->ndg = (q31)exp2s(mul(Q16(4.5), p[3]) + Q16(26), 0);   // drive: 1 .. 22 times after
        else if (s->lt == 6) {                                                           // the filter (Q26)
            const i32 lg = s->lg << 8;                        // the level that holds it even (TW_LEVEL); a few corners would go
            s->lg = exp2q(lg > 0 ? 0 : lg);                   // up to 1.3 dB over 1: held at 1
        } else {                                              // all at once, a block of its own
            s->lv = s->lg; s->k.dg = s->ndg;
            if (s->nq != s->gg[0] || s->nx != s->gg[1]) { s->gg[0] = s->nq; s->gg[1] = s->nx; s->gl = 1; }
        }
                                                              // (focus and res glide there: twist_glide)
    }
}
// What the note and the knobs set for a block, worked out again only when one of them moves, in three parts: the pitch's
// (the increment, its inverse and the sweep's fall), the note's (where the cutoff falls to, the throat's pitch) and the
// knobs' own; one part a block, so a bend under a turning knob costs no more than one (each follows within three blocks).
NOINL void twist_pitch(Twist *s, i32 x) {
    TwistK &k = s->k;
    k.inc = exp2s(x, 0); k.inv = inv_inc(k.inc);
    q31 kdi = (q31)(k.inc >> 1);
    k.kd = exp2q(-mul(kdi, Q16(5)));                          // the sweep falls 5 octaves a cycle
}
NOINL void twist_note(Twist *s, const q31 *p, i32 x) {       // where the cutoff falls to, and the throat's pitch
    TwistK &k = s->k;
    k.lb = x - Q16(1) + Q16(0.9);                             // where the cutoff falls back to
    i32 rg = Q16(28.8) - x; rg = rg > Q16(3.58) ? Q16(3.58) : rg < Q16(1) ? Q16(1) : rg;   // res: a band-pass, Q 14, from
    i32 xt = x + Q16(1) + mul(rg, p[2]);                                                    // the 2nd harmonic up to the 24th
    if (xt > Q16(30.1)) xt = Q16(30.1);
    s->gg[2] = sin_fast(exp2s(xt, 0) >> 1); k.tq = QF(0.07);   // (glides there after a turn of res; taken at once when the note
    if (x != s->tx) { s->tx = x; k.g[2] = s->gg[2]; } else if (k.g[2] != s->gg[2]) s->gl = 1;   // moved, as before)
    if (k.lb != s->tbk[0] || k.dep != s->tbk[1]) { s->tbk[0] = k.lb; s->tbk[1] = k.dep; s->td = 1; }
}
NOINL void twist_tone(Twist *s, q31 p0) {
    s->k.dep = Q16(1) + mul(Q16(6), p0);                      // tone: the jump, one octave to seven
    if (s->k.dep != s->tbk[1]) { s->tbk[1] = s->k.dep; s->td = 1; }
}
// The filter's settings glide to where the passes land (q from focus, x and tf the throat's level and pitch from res; ft the
// cutoff's table from tone), so a knob that moves (an LFO) moves the filter smoothly instead of in steps a pass apart, and a
// held one ends exactly where it lands, at the pace of the knob it follows: q (pinch) a fifth of the way a block, the throat's
// level and pitch (res) a tenth, each taken once within 2^-19; the table (tone) all of it half the way a block, taken whole 24
// blocks after its last change.
INL q31 glide(q31 y, q31 t, q31 r, int *on) { const q31 d = t - y; if (d < (1 << 12) && d > -(1 << 12)) return t; *on = 1; return y + mul(d, r); }
NOINL void twist_glide(Twist *s) {
    int on = 0;
    for (int i = 0; i < 3; ++i) s->k.g[i] = glide(s->k.g[i], s->gg[i], i ? QF(0.1) : QF(0.2), &on);
    s->gl = on;
}
NOINL void twist_glide_t(Twist *s) {
    if (!--s->gt) { for (int i = 0; i < 33; ++i) s->ft[i] = s->ftt[i]; return; }
    q31 *f = s->ft; const q31 *g = s->ftt;
    for (int n = 33; n; --n) { const q31 y = *f; *f++ = y + ((*g++ - y) >> 1); }
}
// Which jobs are waiting (1 the pitch's part, 2 the note's, 4 tone's, 8 a pass of the cutoff's table, 16 a step of the
// level's pass): one a block, each in turn (kr: whose turn), so a bend under a turning knob costs no more than either.
INL void twist_keys(Voice *v, const q31 *p) {
    Twist *s = &v->u.twist;
    if (v->note != s->kn) { s->kn = v->note; s->kw |= 3; }
    if (p[2] != s->kp[2]) s->kw |= 2;
    if (p[0] != s->kp[0]) s->kw |= 4;
    if (p[0] != s->kp[0] || p[1] != s->kp[1] || p[2] != s->kp[2] || p[3] != s->kp[3]) {
        for (int i = 0; i < 4; ++i) s->kp[i] = p[i];
        s->ld = 1;
    }
    i32 w = s->kw;
    if (s->tb <= 32 || s->td) w |= 8;
    if (s->lt <= 7 || s->ld) w |= 16;
    if (!w) return;
    for (int i = 0; i < 5; ++i) {
        const int job = s->kr; s->kr = job == 4 ? 0 : job + 1;
        if (!(w >> job & 1)) continue;
        s->kw &= ~(1 << job);
        if (job == 0) twist_pitch(s, note_log2inc(s->kn));
        else if (job == 1) twist_note(s, s->kp, note_log2inc(s->kn));
        else if (job == 2) twist_tone(s, s->kp[0]);
        else if (job == 3) twist_table(s, 11);
        else twist_level(s, 1);
        return;
    }
}
static void twist_render(Voice *v, const q31 *p, q31 *out) {
    Twist *s = &v->u.twist;
    if (v->first) {                                           // a note's first block: its settings, table and level only, the
        s->tb = s->lt = 99;                                   // sound from the next (1.45 ms later), which starts on them
        s->kn = v->note; for (int i = 0; i < 4; ++i) s->kp[i] = p[i];
        const i32 x = note_log2inc(v->note);
        twist_pitch(s, x); twist_tone(s, p[0]); twist_note(s, p, x);
        s->td = s->ld = 1;
        twist_table(s, 33); twist_level(s, 8);
        s->k.g[0] = s->gg[0]; s->k.g[1] = s->gg[1]; s->gl = 0;
        s->pdg = s->k.dg; s->plv = s->k.lvl = mul(s->lv, QF(TW_OUT));
        for (int n = 0; n < BLOCK; ++n) out[n] = 0;
        return;
    }
    twist_keys(v, p);
    if (s->gl) twist_glide(s);
    if (s->gt) twist_glide_t(s);
    s->k.lvl = mul(s->lv, QF(TW_OUT));
    twist_loop(s, &s->k, out);
}

// ============================================================================
typedef void (*RenderFn)(Voice *, const q31 *, q31 *);
static const RenderFn RENDER[ENGINE_COUNT] = {
    twist_render, twist_render, twist_render, twist_render, twist_render, twist_render,
};
// Each engine's state: syn_start clears only the voice's header and that (additive's less its tables, the others are under 400 bytes).
static const int STATE_BYTES[ENGINE_COUNT] = {
    (int)sizeof(Twist), (int)sizeof(Twist), (int)sizeof(Twist), (int)sizeof(Twist), (int)sizeof(Twist), (int)sizeof(Twist),
};
SYN_API void syn_start(Voice *v, i32 engine, i32 note_q8, q31 velocity, u32 seed) {
    engine = engine < 0 || engine >= ENGINE_COUNT ? 0 : engine;
    zero(v, (int)((char *)&v->u - (char *)v) + STATE_BYTES[engine]);
    v->engine = engine;
    v->note = note_q8;
    v->vel = clampq(velocity, 0, Q1);
    v->rng = seed ? seed : 0x9e3779b9u;
    v->first = 1;
}

// Which knobs glide (a bit each, knob 1 the lowest): as stock's engines do, each continuous knob follows the host's word through
// a one-pole, a fifth of the way a block (6.5 ms, stock Wavetable's), so an LFO, a turn or a p-lock, which the OP-XY steps once a
// block, moves the sound smoothly. The three that change the sound most a step (barcode's depth and feedback, twist's res;
// KNOB_SLOW) go a tenth of the way (13.8 ms, stock Hardsync's). It takes the word at once on a note's first block, and once within 1/1024 of it, so a
// held knob is exactly the host's (and the engines' change detectors rest). The stepped knobs take it as it is, as stock's do:
// resonator's body, barcode's ratio and color, ether's light, gem's cut. Additive's are all left as they are: it takes its
// knobs once a table round (49 ms) and crossfades.
#define KNOB_SMOOTH 0xefd60eu                                 // four bits an engine, resonator's the lowest: 0xe 0x0 0x6 0xd 0xf 0xe
#define KNOB_SLOW 0x040600u                                   // of those, the slow ones: barcode 0x6, twist 0x4
SYN_API void syn_render(Voice *v, const q31 *params, q31 *out) {
    u32 sm = v->first ? 0 : KNOB_SMOOTH >> (v->engine << 2), sl = KNOB_SLOW >> (v->engine << 2);
    q31 *kp = v->kp;
    for (int i = 4; i; --i, sm >>= 1, sl >>= 1, ++kp) {
        const q31 w = clampq(*params++, 0, Q1), d = w - *kp;
        if (UNLIKELY(d != 0))                                 // (a held knob: nothing to do)
            *kp = sm & 1 && (u32)d + (1u << 21) >= (1u << 22) ? *kp + mul(d, sl & 1 ? QF(0.1) : QF(0.2)) : w;
    }
    RENDER[v->engine](v, v->kp, out);
    v->first = 0;
}

SYN_API i32 syn_voice_size(void) { return (i32)sizeof(Voice); }
// log2 of x > 0, Q16. Normalize the unsigned increment, then find its place in EXP2T
// (2^(i/256), Q30) and interpolate within that 1/256 octave.
static i32 log2_q16(u32 x) {
    const i32 shift = x >> 31 ? 0 : norm_pos((q31)x) + 1;
    const i32 e = 31 - shift;
    const u32 m = (x << shift) >> 1;
    // The eight fixed steps let Blackfin use constant offsets on changing pitches.
    u32 i = EXP2T[128] <= m ? 128 : 0;
    if (EXP2T[i + 64] <= m) i += 64;
    if (EXP2T[i + 32] <= m) i += 32;
    if (EXP2T[i + 16] <= m) i += 16;
    if (EXP2T[i +  8] <= m) i +=  8;
    if (EXP2T[i +  4] <= m) i +=  4;
    if (EXP2T[i +  2] <= m) i +=  2;
    if (EXP2T[i +  1] <= m) i +=  1;
    const u32 a = EXP2T[i], b = EXP2T[i + 1];
    return (e << 16) + (i32)(i << 8) + (i32)(((m - a) << 8) / (b - a));
}
SYN_API i32 syn_note_q8(u32 inc) {
    if (inc == 0) return 0;
    // Equal temperament (12 x 256 Q8 a Q16 octave), so an in-tune key's increment gives that key exactly, as the player
    // plays it (note_log2inc's own step, 5461 / 256, is 0.006% wider: up to 0.4 cent at the keyboard's ends).
    const i32 d = log2_q16(inc) - LOG2_INC_A4;
    return 69 * 256 + ((d * 3 + 32) >> 6);
}
