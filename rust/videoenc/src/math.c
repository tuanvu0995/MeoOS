/* log and pow for the VP8 encoder (freestanding/math.h): series to about 1e-12, enough for rate control. */
#include <math.h>
#include <stdint.h>

#define LN2  0.69314718055994530942
#define LN10 2.30258509299404568402

double log(double x)
{
    if (!(x > 0)) return x == 0 ? -__builtin_inf() : __builtin_nan("");
    union { double d; uint64_t u; } v = { x };
    int e = (int)(v.u >> 52 & 0x7ff) - 1023;
    v.u = (v.u & 0x000fffffffffffffull) | 0x3ff0000000000000ull;      /* 1 <= v.d < 2 */
    double t = (v.d - 1) / (v.d + 1), t2 = t * t, term = t, sum = 0;
    for (int n = 1; n <= 23; n += 2, term *= t2) sum += term / n;
    return 2 * sum + e * LN2;
}

static double exponential(double x)
{
    if (x > 709) return __builtin_inf();
    if (x < -708) return 0;
    int k = (int)__builtin_round(x / LN2);
    double r = x - k * LN2, term = 1, sum = 1;
    for (int n = 1; n <= 16; n++) { term *= r / n; sum += term; }
    union { double d; uint64_t u; } scale = { .u = (uint64_t)(k + 1023) << 52 };
    return sum * scale.d;
}

double pow(double base, double exponent)
{
    if (exponent == 0 || base == 1) return 1;
    if (base == 0) return exponent > 0 ? 0 : __builtin_inf();
    double whole = __builtin_round(exponent);
    if (base < 0 && whole != exponent) return __builtin_nan("");
    double r = exponential(exponent * log(base < 0 ? -base : base));
    return base < 0 && ((int64_t)whole & 1) ? -r : r;
}

double log10(double x) { return log(x) / LN10; }
float log2f(float x) { return (float)(log(x) / LN2); }
