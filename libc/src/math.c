/* libm: range-reduced polynomial/series implementations, double precision. */
#include <math.h>
#include <stdint.h>

static inline uint64_t bits(double x) { union { double d; uint64_t u; } v = { x }; return v.u; }
static inline double from_bits(uint64_t u) { union { uint64_t u; double d; } v = { u }; return v.d; }

double fabs(double x) { return from_bits(bits(x) & ~(1ULL << 63)); }
float fabsf(float x) { return (float)fabs(x); }
double sqrt(double x) { double r; __asm__("sqrtsd %1, %0" : "=x"(r) : "x"(x)); return r; }
float sqrtf(float x) { float r; __asm__("sqrtss %1, %0" : "=x"(r) : "x"(x)); return r; }
double copysign(double x, double y) { return from_bits((bits(x) & ~(1ULL << 63)) | (bits(y) & (1ULL << 63))); }
float copysignf(float x, float y) { return (float)copysign(x, y); }

double trunc(double x) {
    if (fabs(x) >= 4503599627370496.0 || x != x) return x;
    return (double)(long long)x;
}
double floor(double x) { double t = trunc(x); return t > x ? t - 1.0 : t; }
double ceil(double x) { double t = trunc(x); return t < x ? t + 1.0 : t; }
double round(double x) { return x < 0 ? -floor(-x + 0.5) : floor(x + 0.5); }
double rint(double x) {
    if (fabs(x) >= 4503599627370496.0) return x;
    double r = x >= 0 ? (x + 4503599627370496.0) - 4503599627370496.0 : (x - 4503599627370496.0) + 4503599627370496.0;
    return r;
}
double nearbyint(double x) { return rint(x); }
long lround(double x) { return (long)round(x); }
long lroundf(float x) { return (long)round(x); }
float truncf(float x) { return (float)trunc(x); }
float floorf(float x) { return (float)floor(x); }
float ceilf(float x) { return (float)ceil(x); }
float roundf(float x) { return (float)round(x); }
double fmod(double x, double y) {
    if (y == 0.0 || x != x || y != y) return __builtin_nan("");
    double q = trunc(x / y);
    double r = x - q * y;
    if (fabs(r) >= fabs(y)) r = fmod(r, y);
    return r;
}
float fmodf(float x, float y) { return (float)fmod(x, y); }
double modf(double x, double *ip) { double t = trunc(x); *ip = t; return x - t; }
float modff(float x, float *ip) { double d; float r = (float)modf(x, &d); *ip = (float)d; return r; }
double fmin(double a, double b) { return a < b ? a : b; }
double fmax(double a, double b) { return a > b ? a : b; }
float fminf(float a, float b) { return a < b ? a : b; }
float fmaxf(float a, float b) { return a > b ? a : b; }
double fdim(double a, double b) { return a > b ? a - b : 0.0; }
double fma(double a, double b, double c) { return a * b + c; }

double ldexp(double x, int e) {
    if (x == 0 || x != x) return x;
    while (e > 1000) { x *= 0x1p1000; e -= 1000; }
    while (e < -1000) { x *= 0x1p-1000; e += 1000; }
    return x * from_bits((uint64_t)(e + 1023) << 52);
}
double scalbn(double x, int n) { return ldexp(x, n); }
float ldexpf(float x, int e) { return (float)ldexp(x, e); }
double frexp(double x, int *e) {
    if (x == 0 || x != x || __builtin_isinf(x)) { *e = 0; return x; }
    uint64_t u = bits(x);
    int exponent = (int)((u >> 52) & 0x7ff);
    if (!exponent) { x *= 0x1p64; u = bits(x); exponent = (int)((u >> 52) & 0x7ff) - 64; }
    *e = exponent - 1022;
    return from_bits((u & ~(0x7ffULL << 52)) | (1022ULL << 52));
}

double exp(double x) {
    if (x != x) return x;
    if (x > 709.78) return __builtin_inf();
    if (x < -745.2) return 0.0;
    /* exp(x) = 2^k * exp(r), |r| <= ln2/2 */
    double k = round(x / M_LN2);
    double r = x - k * 0.6931471803691238 - k * 1.9082149292705877e-10;
    double term = 1.0, sum = 1.0;
    for (int i = 1; i < 14; ++i) { term *= r / i; sum += term; }
    return ldexp(sum, (int)k);
}
double exp2(double x) { return exp(x * M_LN2); }
double expm1(double x) { return fabs(x) < 1e-5 ? x + x * x / 2 + x * x * x / 6 : exp(x) - 1.0; }
float expf(float x) { return (float)exp(x); }
float exp2f(float x) { return (float)exp2(x); }

double log(double x) {
    if (x != x || x < 0) return __builtin_nan("");
    if (x == 0) return -__builtin_inf();
    if (__builtin_isinf(x)) return x;
    int e;
    double m = frexp(x, &e); /* x = m * 2^e, m in [0.5,1) */
    if (m < M_SQRT1_2) { m *= 2; e--; }
    /* log(m) = 2 atanh((m-1)/(m+1)) */
    double s = (m - 1) / (m + 1), s2 = s * s, term = s, sum = 0;
    for (int i = 1; i < 40; i += 2) { sum += term / i; term *= s2; }
    return 2 * sum + e * M_LN2;
}
double log2(double x) { return log(x) * M_LOG2E; }
double log10(double x) { return log(x) * M_LOG10E; }
double log1p(double x) { return fabs(x) < 1e-5 ? x - x * x / 2 : log(1 + x); }
float logf(float x) { return (float)log(x); }
float log2f(float x) { return (float)log2(x); }
float log10f(float x) { return (float)log10(x); }

double pow(double x, double y) {
    if (y == 0) return 1.0;
    if (x == 1.0) return 1.0;
    if (x != x || y != y) return __builtin_nan("");
    if (y == trunc(y) && fabs(y) < 1e9) {
        long long n = (long long)y;
        double result = 1.0, base = x;
        unsigned long long m = n < 0 ? (unsigned long long)-n : (unsigned long long)n;
        while (m) { if (m & 1) result *= base; base *= base; m >>= 1; }
        return n < 0 ? 1.0 / result : result;
    }
    if (x < 0) return __builtin_nan("");
    if (x == 0) return y > 0 ? 0.0 : __builtin_inf();
    return exp(y * log(x));
}
float powf(float x, float y) { return (float)pow(x, y); }

/* Trigonometry: reduce to [-pi/4, pi/4] with quadrant. */
static double reduce(double x, int *quadrant) {
    double k = round(x * M_2_PI);
    *quadrant = (int)((long long)k & 3);
    return (x - k * 1.5707963267341256) - k * 6.077100506506192e-11;
}
static double sin_kernel(double r) {
    double r2 = r * r;
    return r * (1 - r2 / 6 * (1 - r2 / 20 * (1 - r2 / 42 * (1 - r2 / 72 * (1 - r2 / 110 * (1 - r2 / 156))))));
}
static double cos_kernel(double r) {
    double r2 = r * r;
    return 1 - r2 / 2 * (1 - r2 / 12 * (1 - r2 / 30 * (1 - r2 / 56 * (1 - r2 / 90 * (1 - r2 / 132 * (1 - r2 / 182))))));
}
double sin(double x) {
    if (!__builtin_isfinite(x)) return __builtin_nan("");
    int q; double r = reduce(x, &q);
    switch (q) { case 0: return sin_kernel(r); case 1: return cos_kernel(r); case 2: return -sin_kernel(r); default: return -cos_kernel(r); }
}
double cos(double x) {
    if (!__builtin_isfinite(x)) return __builtin_nan("");
    int q; double r = reduce(x, &q);
    switch (q) { case 0: return cos_kernel(r); case 1: return -sin_kernel(r); case 2: return -cos_kernel(r); default: return sin_kernel(r); }
}
double tan(double x) { return sin(x) / cos(x); }
float sinf(float x) { return (float)sin(x); }
float cosf(float x) { return (float)cos(x); }
float tanf(float x) { return (float)tan(x); }
void sincosf(float x, float *s, float *c) { *s = (float)sin(x); *c = (float)cos(x); }

double atan(double x) {
    if (x != x) return x;
    int negative = x < 0;
    if (negative) x = -x;
    int invert = x > 1;
    if (invert) x = 1 / x;
    /* atan(x) = 2*atan(x / (1 + sqrt(1+x^2))) to shrink the argument. */
    double y = x / (1 + sqrt(1 + x * x));
    double y2 = y * y, term = y, sum = 0;
    for (int i = 1; i < 60; i += 2) { sum += term / i; term *= -y2; }
    double r = 2 * sum;
    if (invert) r = M_PI_2 - r;
    return negative ? -r : r;
}
double atan2(double y, double x) {
    if (x > 0) return atan(y / x);
    if (x < 0) return y >= 0 ? atan(y / x) + M_PI : atan(y / x) - M_PI;
    if (y > 0) return M_PI_2;
    if (y < 0) return -M_PI_2;
    return 0;
}
double asin(double x) { if (x < -1 || x > 1) return __builtin_nan(""); return atan2(x, sqrt(1 - x * x)); }
double acos(double x) { if (x < -1 || x > 1) return __builtin_nan(""); return atan2(sqrt(1 - x * x), x); }
float atanf(float x) { return (float)atan(x); }
float atan2f(float y, float x) { return (float)atan2(y, x); }
float asinf(float x) { return (float)asin(x); }
float acosf(float x) { return (float)acos(x); }
double sinh(double x) { double e = exp(x); return (e - 1 / e) / 2; }
double cosh(double x) { double e = exp(x); return (e + 1 / e) / 2; }
double tanh(double x) { if (x > 20) return 1; if (x < -20) return -1; double e = exp(2 * x); return (e - 1) / (e + 1); }
float tanhf(float x) { return (float)tanh(x); }
double hypot(double x, double y) { x = fabs(x); y = fabs(y); if (x < y) { double t = x; x = y; y = t; } if (x == 0) return 0; double r = y / x; return x * sqrt(1 + r * r); }
float hypotf(float x, float y) { return (float)hypot(x, y); }
double cbrt(double x) {
    if (x == 0 || x != x) return x;
    double y = copysign(exp(log(fabs(x)) / 3), x);
    for (int i = 0; i < 2; ++i) y = y - (y * y * y - x) / (3 * y * y);
    return y;
}
float cbrtf(float x) { return (float)cbrt(x); }
