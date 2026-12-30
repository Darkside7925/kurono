#pragma once
// a little arithmetic for the two files that use floating point.

static inline float mn(float a, float b) { return a < b ? a : b; }
static inline float mx(float a, float b) { return a > b ? a : b; }
static inline float cl(float a) { return mn(mx(a, 0.f), 1.f); }
static inline float rt(float v) { return __builtin_sqrtf(v); }
static inline float up(float a, float b, float x) { x = cl((x - a) / (b - a)); return x * x * (3 - 2 * x); }
static inline float sine(float x) {
    x -= 6.2831853f * (float)(int)(x / 6.2831853f); if (x > 3.1415927f) x -= 6.2831853f; if (x < -3.1415927f) x += 6.2831853f;
    const float y = 1.2732395f * x - 0.4052847f * x * (x < 0 ? -x : x); return .225f * (y * (y < 0 ? -y : y) - y) + y;
}
static inline float ex(float x) {              // e^x
    if (x < -20) return 0;
    if (x > 20) x = 20;
    float r = 1 + x / 1024; for (int i = 0; i < 10; i++) r *= r;
    return r;
}
static inline float ln(float x) { int e = 0; while (x < .7f) { x *= 2; e--; } while (x > 1.4f) { x *= .5f; e++; } const float t = (x - 1) / (x + 1), q = t * t; return 2 * t * (1 + q * (1 / 3.f + q * (.2f + q / 7))) + (float)e * .6931472f; }
static inline float pw(float x, float y) { return x <= 0 ? 0 : ex(y * ln(x)); }
static inline int least(int a, int b) { return a < b ? a : b; }
static inline int most(int a, int b) { return a > b ? a : b; }
