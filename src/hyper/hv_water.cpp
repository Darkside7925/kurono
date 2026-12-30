#include "ask.h"
#include "hv_math.h"
// the glass is a thick block with a skin of water: springs move it, a few slow swings
// run in its outline, and one tile pours into the next. idle processors each draw bands
// of lines. this file alone uses floating point; hv_water_* keep Kurono's registers.

#define CELL 4                          // pixels between two points where everything is worked out; in between it is drawn straight
#define BAND 16
#define COLS 648
#define GW 162                          // the ground, small
#define GH 122

struct Spring { float v, to, s, k, c; };
static Spring W = { 120, 120, 0, 46, 9.2f }, H = { 90, 90, 0, 50, 9.4f }, X = { 0, 0, 0, 42, 9.6f }, Y = { 0, 0, 0, 42, 9.4f }, R = { 60, 60, 0, 50, 12 };
static Spring D[5] = { { 0, 0, 0, 26, 9.5f }, { 0, 0, 0, 26, 9.5f }, { 0, 0, 0, 30, 10.6f }, { 0, 0, 0, 30, 10.6f }, { 54, 54, 0, 60, 13 } };    // the old tile, on its way into the new one: place, size, corner
static Spring M[6];
static float g_ink, g_ink_to, g_show, g_show_to, g_time;
static float g_ground[GH][GW][3];

struct Look { float w, h, r, x, y, vx, vy, m[6], x2, y2, w2, h2, r2, ink, show, level, k, cx, cy; int inkx, inky; };
static Look L;
static struct { uint32_t most; int x0, y0, x1, y1, px0, py0, px1, py1; } J;       // the lines of one picture; what the one before covered
static float g_corner[65], g_dome[129], g_fine[161], g_wall[161];          // tables over: the short side of a corner, the way in from the edge, pixels around it, around the back wall
struct Node { float d, back, in[3], out[3]; };

static float soft(float v, float m) { const float a = v / m, e = ex(mn(mx(2 * a, -18), 18)); return m * (e - 1) / (e + 1); }     // never more than m

static void step(Spring& s, float dt) { s.s += ((s.to - s.v) * s.k - s.s * s.c) * dt; s.v += s.s * dt; }
static float calm() { return g_hv.still ? .25f : 1; }
static void press(float x, float y, float a) {      // at a place of the edge, -1..1
    const float l = rt(x * x + y * y) + 1e-4f, c = x / l, s = y / l; float cn = c, sn = s;
    for (int i = 0; i < 6; i += 2) { const float t = cn * c - sn * s; sn = sn * c + cn * s; cn = t; const float n = 2 + i / 2; M[i].s += cn * a * calm() * 44 / n; M[i + 1].s += sn * a * calm() * 44 / n; }
}

// ---- the shape, in points around the middle of the tile

static float box(float x, float y, float hw, float hh, float r) {
    r = mn(r * 1.28f, mn(hw, hh));
    const float qx = (x < 0 ? -x : x) - hw + r, qy = (y < 0 ? -y : y) - hh + r, ax = mx(qx, 0), ay = mx(qy, 0), a = mx(ax, ay), b = mn(ax, ay);
    float l = 0;
    if (a > 0) { const float t = b / a * 64; const int i = mn(t, 63); l = a * (g_corner[i] + (g_corner[i + 1] - g_corner[i]) * (t - (float)i)); }     // corners that begin without an edge
    return mn(mx(qx, qy), 0) + l - r;
}
static float shape(float x, float y) {
    const float nx = x / L.w, ny = y / L.h, n2 = nx * nx + ny * ny, back = mn(n2 * .5f, 1.6f);
    const float qx = x + L.vx * back, qy = y + L.vy * back;             // the rim lags behind
    float vx = qx / L.w + 1e-5f, vy = qy / L.h + 1e-5f; const float l = 1 / rt(vx * vx + vy * vy); vx *= l; vy *= l;
    const float c2 = vx * vx - vy * vy, s2 = 2 * vx * vy, c3 = c2 * vx - s2 * vy, s3 = s2 * vx + c2 * vy, c4 = c2 * c2 - s2 * s2, s4 = 2 * c2 * s2;
    float d = box(qx, qy, L.w, L.h, L.r) - (L.m[0] * c2 + L.m[1] * s2 + L.m[2] * c3 + L.m[3] * s3 + L.m[4] * c4 + L.m[5] * s4);
    if (L.w2 > 2) { const float e = box(x - L.x2, y - L.y2, L.w2, L.h2, L.r2), a = d - e, h = mx(130 - (a < 0 ? -a : a), 0) / 130; d = mn(d, e) - h * h * 32.5f; }
    return d;
}
static float dome(float d) { const float t = cl(-d / 66) * 128; const int i = mn(t, 127); return g_dome[i] + (g_dome[i + 1] - g_dome[i]) * (t - (float)i); }
static void ground(float px, float py, float* c) {      // pixels on the screen
    const float x = mn(mx(px * (GW - 2) / (float)g_area.s.w, 0), GW - 2.001f), y = mn(mx(py * (GH - 2) / (float)g_area.s.h, 0), GH - 2.001f);
    const int i = (int)x, j = (int)y; const float fx = x - (float)i, fy = y - (float)j;
    for (int k = 0; k < 3; k++) {
        const float a = g_ground[j][i][k] + (g_ground[j][i + 1][k] - g_ground[j][i][k]) * fx, b = g_ground[j + 1][i][k] + (g_ground[j + 1][i + 1][k] - g_ground[j + 1][i][k]) * fx;
        c[k] = a + (b - a) * fy;
    }
}

// everything that changes slowly, at one point. sx, sy: pixels on the screen
static void point(Node& n, float sx, float sy) {
    const float x = (sx - L.cx) / L.k - L.x, y = (sy - L.cy) / L.k - L.y;
    // outside: the ground, two shadows and the light the water bundles in them
    ground(sx, sy, n.out);
    const float far = box(x, y, L.w, L.h, L.r), far2 = L.w2 > 2 ? box(x - L.x2, y - L.y2, L.w2, L.h2, L.r2) : 999;
    n.d = n.back = 99;
    if (far > 170 && far2 > 165) return;
    // both end before the drawn part does, or its border would show
    const float wide = mx(box(x - 10, y - 46, mx(L.w - 10, 8), mx(L.h - 10, 8), L.r), 0);
    float sh = .34f * ex(-wide / 58) * (1 - up(40, 120, wide)) + .22f * ex(-mx(box(x - 2, y - 9, mx(L.w - 3, 8), mx(L.h - 3, 8), L.r), 0) / 10);
    if (L.w2 > 2) { const float w2 = mx(box(x - L.x2 - 8, y - L.y2 - 34, L.w2, L.h2, L.r2), 0); sh = mx(sh, .30f * ex(-w2 / 46) * (1 - up(40, 120, w2))); }
    const float cy = y - 56, under = ex(-mx(box(x - 12, cy, L.w, L.h, L.r), 0) / 18) * up(-.35f, 1, cy / L.h) * .10f * L.show;
    static const float shade[3] = { .34f, .45f, .54f }, warm[3] = { 1, .985f, .94f };
    sh *= L.show;
    for (int i = 0; i < 3; i++) n.out[i] += (shade[i] - n.out[i]) * sh + warm[i] * under;
    if (far > 130 && far2 > 60) return;             // the skin and the lag reach that far at most
    n.d = shape(x, y);
    if (n.d > 12) return;
    // inside: light bent by the block, seen from above
    const float e = 1.6f, z = dome(mn(n.d, -1.7f));
    float gx = 0, gy = 0;
    // the slope of the block times the direction of its edge; taken a little inside, so that it does not break at the rim
    if (n.d > -68) { const float in_ = mn(n.d, -1.7f), rise = (dome(in_ + e) - dome(in_ - e)) / (2 * e) * 1.12f / (2 * e); gx = (shape(x + e, y) - shape(x - e, y)) * rise; gy = (shape(x, y + e) - shape(x, y - e)) * rise; }
    const float l = 1 / rt(gx * gx + gy * gy + 1), nx = -gx * l, ny = -gy * l, nz = l;
    const float eta = 1 / 1.36f, kk = 1 - eta * eta * (1 - nz * nz), bend = eta * nz - rt(kk), rz = eta - bend * nz;      // refract(straight down, n)
    const float off = -bend / mx(rz, .25f) * (z + 118) * L.k * -1;
    float r[3], g[3], b[3];
    ground(sx + nx * off * .93f, sy + ny * off * .93f, r); ground(sx + nx * off, sy + ny * off, g); ground(sx + nx * off * 1.08f, sy + ny * off * 1.08f, b);
    float c[3] = { r[0], g[1], b[2] };
    const float in = cl(-n.d / 66), rim = 1 - in;
    static const float tint[3] = { .22f, .10f, .045f };
    const float clear = .20f * in + .05f;
    for (int i = 0; i < 3; i++) { c[i] *= 1 - tint[i] * rim * rim * .85f; c[i] += (1 - c[i]) * clear; }
    n.back = shape(x * 1.035f, y * 1.035f + 9);                          // the wall behind, through the block
    static const float hx = -.2558f, hy = -.4003f, hz = .8800f;          // half way between the lamp and the eye
    const float sp = mx(nx * hx + ny * hy + nz * hz, 0), s2 = sp * sp, s4 = s2 * s2, s8 = s4 * s4, s16 = s8 * s8, s32 = s16 * s16, s64 = s32 * s32;
    const float f = pw(1 - nz, 2.2f), nl = 1 / rt(nx * nx + ny * ny + 1e-6f), ux = nx * nl, uy = ny * nl;
    const float spot = s64 * s64 * s16 * .9f * up(0, .25f, rim) + s32 * s16 * s8 * .05f + s16 * s8 * .12f * up(0, .3f, rim);
    const float cold = f * .55f * up(-.3f, .9f, -.5f * ux - .85f * uy), hot = f * .42f * up(.1f, 1, .45f * ux + .88f * uy);
    const float w1 = x / L.w * .6222f + y / L.h * .7828f, q1 = (w1 + .38f) / .20f, q2 = (w1 - .02f) / .07f, sheen = .085f * ex(-q1 * q1) + .05f * ex(-q2 * q2);
    n.in[0] = c[0] + spot + .96f * cold + hot + sheen; n.in[1] = c[1] + spot + .99f * cold + .985f * hot + sheen; n.in[2] = c[2] + spot + cold + .95f * hot + sheen;
}

static inline float table(const float* t, float x) { x = (x + 8) * 10; if (x <= 0) return t[0]; if (x >= 159) return t[160]; const int i = (int)x; return t[i] + (t[i + 1] - t[i]) * (x - (float)i); }

static void band(uint32_t b, Node (*n)[COLS]) {
    const int y0 = J.y0 + (int)b * BAND, x0 = J.x0, cols = (J.x1 - x0 + CELL - 1) / CELL + 1;
    for (int j = 0; j <= BAND / CELL; j++) for (int i = 0; i < cols; i++) point(n[j][i], (float)(x0 + i * CELL), (float)(y0 + j * CELL));
    const float lit = 254 * L.level;
    static const uint8_t grain[4][4] = { { 0, 8, 2, 10 }, { 12, 4, 14, 6 }, { 3, 11, 1, 9 }, { 15, 7, 13, 5 } };
    for (int y = y0; y < y0 + BAND && y < J.y1; y++) {
        const Node *a = n[(y - y0) / CELL], *u = n[(y - y0) / CELL + 1]; const float fy = (float)((y - y0) % CELL) / CELL;
        const uint32_t* ink = L.ink > 0 && y >= L.inky && y < L.inky + g_area.h ? g_area.tile + (int64_t)(y - L.inky) * g_area.w - L.inkx : nullptr;
        volatile uint32_t* out = (volatile uint32_t*)(HV_FB_VA + g_area.s.phys + (uint64_t)(uint32_t)y * g_area.s.pitch);
        for (int i = 0; i + 1 < cols; i++) {
            const Node &p = a[i], &q = a[i + 1], &r = u[i], &s = u[i + 1];
            const float dl = p.d + (r.d - p.d) * fy, dr = q.d + (s.d - q.d) * fy, bl = p.back + (r.back - p.back) * fy, br = q.back + (s.back - q.back) * fy;
            const bool deep = p.d < -8 && q.d < -8 && r.d < -8 && s.d < -8, off = p.d > 6 && q.d > 6 && r.d > 6 && s.d > 6;
            float cl_[3], cs[3], ol[3], os[3];
            for (int k = 0; k < 3; k++) {
                if (!off) { cl_[k] = p.in[k] + (r.in[k] - p.in[k]) * fy; cs[k] = (q.in[k] + (s.in[k] - q.in[k]) * fy - cl_[k]) / CELL; }
                if (!deep) { ol[k] = p.out[k] + (r.out[k] - p.out[k]) * fy; os[k] = (q.out[k] + (s.out[k] - q.out[k]) * fy - ol[k]) / CELL; }
            }
            for (int x = 0; x < CELL; x++) {
                const int px = x0 + i * CELL + x;
                if (px >= J.x1) break;
                const float fx = (float)x, d = dl + (dr - dl) * fx / CELL; float c[3];
                const float cover = off ? 0 : deep ? L.show : up(.75f, -.75f, d) * L.show;
                if (cover > 0) {
                    const float line = deep ? 0 : table(g_fine, d), wall = bl + (br - bl) * fx / CELL + 19, w = wall < -8 || wall > 8 ? 0 : table(g_wall, wall);
                    c[0] = cl_[0] + cs[0] * fx - .088f * line - w * .10f; c[1] = cl_[1] + cs[1] * fx - .06f * line - w * .065f; c[2] = cl_[2] + cs[2] * fx - .044f * line - w * .045f;
                    if (w < 0) for (float& v : c) v -= w * .05f;
                    for (float& v : c) v = cl(v);
                    // the writing, premultiplied; it rides on the glass
                    if (ink && px >= L.inkx && px < L.inkx + g_area.w) {
                        const uint32_t t = ink[px];
                        if (t >> 24) { const float o = 1 - (float)(t >> 24) * L.ink / 255; c[0] = c[0] * o + (float)(t >> 16 & 255) * L.ink / 255; c[1] = c[1] * o + (float)(t >> 8 & 255) * L.ink / 255; c[2] = c[2] * o + (float)(t & 255) * L.ink / 255; }
                    }
                } else c[0] = c[1] = c[2] = 0;
                if (cover < 1) {
                    if (deep) { float o[3]; ground((float)px, (float)y, o); for (int k = 0; k < 3; k++) c[k] = o[k] + (c[k] - o[k]) * cover; }
                    else for (int k = 0; k < 3; k++) { const float o = ol[k] + os[k] * fx; c[k] = o + (c[k] - o) * cover; }
                }
                const float g = (float)grain[y & 3][px & 3] / 16;
                out[px] = (uint32_t)(int)(cl(c[0]) * lit + g) << 16 | (uint32_t)(int)(cl(c[1]) * lit + g) << 8 | (uint32_t)(int)(cl(c[2]) * lit + g);
            }
        }
    }
}

// ---- one picture, by whoever stands still

static void bands(uint32_t b, uint32_t who) { band(b, (Node (*)[COLS])((uint8_t*)g_area.under + (uint64_t)who * sizeof(Node) * COLS * (BAND / CELL + 1))); }
static void picture(int x0, int y0, int x1, int y1) {
    const int w = (int)g_area.s.w, h = (int)g_area.s.h;
    J.x0 = x0 < 0 ? 0 : x0 & ~(CELL - 1); J.y0 = y0 < 0 ? 0 : y0 & ~(CELL - 1); J.x1 = x1 > w ? w : x1; J.y1 = y1 > h ? h : y1;
    if (J.x1 - J.x0 > (COLS - 2) * CELL) J.x1 = J.x0 + (COLS - 2) * CELL;
    if (J.x1 <= J.x0 || J.y1 <= J.y0) return;
    hv_pool_start(bands, (uint32_t)(J.y1 - J.y0 + BAND - 1) / BAND, J.most); hv_pool_help(0); hv_pool_end();
}
static void whole(float level) {        // the ground alone, all of the screen
    L.show = 0; L.level = level; L.w2 = 0; L.x = L.y = 100000; L.w = L.h = 40; L.r = 20; L.ink = 0;
    for (int x = 0; x < (int)g_area.s.w; x += (COLS - 2) * CELL) picture(x, 0, x + (COLS - 2) * CELL, (int)g_area.s.h);
    L.level = 1;
}

// the springs become what the picture is made of
static void look() {
    const HvArea& a = g_area;
    L.w = mx(24, W.v) / 2; L.h = mx(24, H.v) / 2; L.r = mn(R.v, mn(L.w, L.h)); L.x = X.v; L.y = Y.v; L.vx = soft(X.s * .05f, 40); L.vy = soft(Y.s * .05f, 36);
    static const float most[6] = { 16, 16, 12, 12, 8, 8 }, idle[6][3] = { { 2.6f, .83f, 0 }, { 2.2f, .67f, 1 }, { 2.4f, .91f, 2 }, { 2, 1.07f, 4 }, { 1.2f, 1.2f, 3 }, { 1.2f, 1.33f, 5 } };
    for (int i = 0; i < 6; i++) L.m[i] = soft(M[i].v, most[i]) + (calm() * idle[i][0] * sine(g_time * idle[i][1] + idle[i][2]));
    L.x2 = D[0].v - L.x; L.y2 = D[1].v - L.y; L.w2 = mx(0, D[2].v / 2); L.h2 = mx(0, D[3].v / 2); L.r2 = mx(0, mn(D[4].v, mn(L.w2, L.h2)));
    L.ink = g_ink < .01f ? 0 : g_ink > .995f ? 1 : g_ink; L.show = g_show > .998f ? 1 : g_show;
    L.inkx = (int)(L.cx + L.x * L.k + 4096.5f) - 4096 - a.w / 2; L.inky = (int)(L.cy + L.y * L.k + 4096.5f) - 4096 - a.h / 2;
}
static uint64_t g_beat, g_last; static float g_dt; static uint32_t g_cost, g_worst, g_frames;
static void frame() {
    // to the next beat; the time since the last picture, evened out
    const uint64_t each = hv_ticks(1000) / g_hv.beat;
    while (rdtsc() - g_beat < each) asm volatile("pause");
    g_beat = rdtsc() - g_beat > each * 2 ? rdtsc() : g_beat + each;
    const uint64_t t0 = rdtsc(); float raw = (float)((t0 - g_last) / (hv_ticks(1000) / 1000000)) / 1000000; g_last = t0;
#ifdef HV_HOST
    bool hv_water_slow(); if (hv_water_slow()) raw = 1.f / (float)g_hv.beat;
#endif
    if (raw > .09f) raw = .09f;
    g_dt += (raw - g_dt) * (raw > .05f ? 1 : .18f); g_time += g_dt;
    Spring* const one[5] = { &W, &H, &X, &Y, &R };
    for (int i = 0; i < 8; i++) { for (Spring* q : one) step(*q, g_dt / 8); for (Spring& q : D) step(q, g_dt / 8); for (Spring& q : M) step(q, g_dt / 8); }
    g_ink += (g_ink_to - g_ink) * (1 - ex(-g_dt * (g_ink_to > 0 ? 5.5f : 15))); g_show += (g_show_to - g_show) * mn(1, g_dt * (g_show_to > 0 ? 6 : 3.6f));
    look();
    // tile, drop and their shadows, and what the picture before had of them
    const bool two = L.w2 > 2;
    const float l = mn(L.x - L.w, two ? L.x + L.x2 - L.w2 : 9999) - 125, r = mx(L.x + L.w, two ? L.x + L.x2 + L.w2 : -9999) + 135, t = mn(L.y - L.h, two ? L.y + L.y2 - L.h2 : 9999) - 90, b = mx(L.y + L.h, two ? L.y + L.y2 + L.h2 : -9999) + 170;
    const int x0 = (int)(L.cx + l * L.k), x1 = (int)(L.cx + r * L.k), y0 = (int)(L.cy + t * L.k), y1 = (int)(L.cy + b * L.k);
    picture(x0 < J.px0 ? x0 : J.px0, y0 < J.py0 ? y0 : J.py0, x1 > J.px1 ? x1 : J.px1, y1 > J.py1 ? y1 : J.py1);
    J.px0 = x0; J.py0 = y0; J.px1 = x1; J.py1 = y1;
#ifdef HV_HOST
    void hv_water_shown(); hv_water_shown();
#endif
    const uint32_t c = (uint32_t)((rdtsc() - t0) * 100 / hv_ticks(1));
    g_cost += c; g_frames++; if (c > g_worst) g_worst = c;
    g_hv.water[0] = (uint16_t)(g_cost / g_frames); g_hv.water[1] = (uint16_t)(g_worst > 65535 ? 65535 : g_worst); g_hv.water[2] = (uint16_t)g_hv.beat; g_hv.water[3] = (uint16_t)g_frames;
    // when a picture takes longer than its beat: the next slower one that is even with the panel
    if (g_frames == 30 && g_cost / 30 * 11 / 10 > 100000 / g_hv.beat && g_hv.beat > 30) { g_hv.beat = g_hv.beat == 120 && g_hv.hz >= 236 ? 80 : g_hv.beat == 80 ? 60 : g_hv.beat / 2; g_frames = g_cost = g_worst = 0; }
}
static void frames(uint32_t ms) { for (const uint32_t t = hv_now(); hv_now() - t < ms && !g_hv.dead; ) frame(); }

static void tables() {
    for (int i = 0; i <= 64; i++) g_corner[i] = pw(1 + pw((float)i / 64, 2.5f), .4f);
    for (int i = 0; i <= 128; i++) g_dome[i] = 50 * rt(mx(1 - pw(1 - (float)i / 128, 2.35f), 0));
    for (int i = 0; i <= 160; i++) { const float d = (float)i / 10 - 8, a = d + 2 < 0 ? -d - 2 : d + 2, b = d - 3 < 0 ? 3 - d : d - 3; g_fine[i] = d > 0 ? 1 : ex(d / 1.3f); g_wall[i] = .75f * ex(-b / 2.6f) - 1.3f * ex(-a / 3.2f); }
    const float sw = (float)g_area.s.w, sh = (float)g_area.s.h, least = mn(sw, sh);
    for (int j = 0; j < GH; j++) for (int i = 0; i < GW; i++) {
        const float x = ((float)i / (GW - 2) - .5f) * sw / least, y = ((float)j / (GH - 2) - .5f) * sh / least;
        auto spot = [&](float p, float q, float k) { return ex(-k * ((x - p) * (x - p) + (y - q) * (y - q))); };
        const float a = spot(-.55f, -.28f, 3.2f), b = spot(.70f, .30f, 2.6f), d = spot(0, .58f, 5), e = spot(.42f, -.52f, 6), v = up(-.2f, 1, sine(x * 3.1f + y * 4.6f + 1.2f * sine(y * 2.2f)));
        g_ground[j][i][0] = .948f + .05f * a - .150f * b - .075f * d + .03f * e - .034f * v;
        g_ground[j][i][1] = .958f + .045f * a - .092f * b - .060f * d + .022f * e - .022f * v;
        g_ground[j][i][2] = .966f + .035f * a - .050f * b - .052f * d + .01f * e - .013f * v;
    }
    for (int i = 0; i < 6; i++) { const float n = (float)(2 + i / 2); M[i] = { 0, 0, 0, 9.5f * pw(n, 1.65f), 1.9f + n * .5f }; }
}

// with the registers put away. h, w: of the next tile, w = 0: as wide as always
void hv_water_do(uint32_t what, int h, int w) {
    switch (what) {
    case HV_W_BEGIN: {
        tables();
        const uint64_t each = sizeof(Node) * COLS * (BAND / CELL + 1), room = (uint64_t)g_area.w * (uint64_t)g_area.h * 4;
        J.most = room / each > 32 ? 32 : (uint32_t)(room / each);
        g_hv.beat = hv_even_beat();
        g_cost = g_worst = g_frames = 0; g_time = 0; g_ink = g_ink_to = g_show = 0; g_show_to = 1; g_dt = 1.f / (float)g_hv.beat;
        L.k = (float)g_area.k; L.cx = (float)g_area.s.w / 2; L.cy = (float)g_area.s.h / 2;
        for (const uint32_t t0 = hv_now(); ; ) { const float f = g_hv.still ? 1 : mn((float)(hv_now() - t0) / 300, 1); whole(f); if (f >= 1) break; }
        W.v = H.v = 70; W.s = H.s = X.s = Y.s = R.s = 0; R.v = 35; X.v = X.to = Y.to = 0; Y.v = -190; D[2].v = D[2].to = D[3].v = D[3].to = 0; W.to = HV_TILE_W; H.to = (float)h; R.to = 54;
        J.px0 = J.py0 = 99999; J.px1 = J.py1 = 0; g_beat = g_last = rdtsc();
        press(0, 1, 1.2f); frames(520); g_ink_to = 1;
        break;
    }
    case HV_W_FRAME: frame(); break;
    case HV_W_POUR: {
        // the old one rounds into a drop, the new one comes out of it
        g_ink_to = 0; frames(190);
        D[0].v = X.v; D[1].v = Y.v; D[2].v = W.v; D[3].v = H.v; for (Spring& q : D) q.s = 0;
        const float sd = mn(W.v * .5f, (float)g_area.s.w / L.k * .30f);
        W.to = w ? (float)w : HV_TILE_W; H.to = (float)h; R.to = w ? 75 : 54;
        W.v = H.v = 70; R.v = 35; R.s = 1500; W.s = H.s = 0; X.v = X.to + sd * .62f; X.s = 640 * calm(); Y.s = 0;
        D[0].to = X.to - sd * .2f; D[1].to = Y.to + 10; D[2].to = D[3].to = 0; D[4].v = R.v; D[4].to = 230;
        for (Spring& q : M) q.s *= .2f;
        break;
    }
    case HV_W_WRITE: frames(560); g_ink = 0; g_ink_to = 1; break;
    case HV_W_END: g_ink_to = 0; W.to = H.to = 26; R.to = 13; Y.to += 60; g_show_to = 0; frames(900); break;
    case HV_W_KEY: H.s += 9; break;
    case HV_W_NO: X.s += 900 * calm(); press(1, 0, 1.1f); break;
    case HV_W_BLACK: for (const uint32_t t0 = hv_now(); ; ) { const float f = g_hv.still ? 0 : 1 - mn((float)(hv_now() - t0) / 220, 1); whole(f); if (f <= 0) break; } break;
    }
}
