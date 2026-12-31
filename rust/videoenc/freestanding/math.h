/* What libvpx's VP8 encoder takes from <math.h> (src/math.c): rate control and two-pass statistics. */
#pragma once

#define fabs(x) __builtin_fabs(x)
#define sqrt(x) __builtin_sqrt(x)
#define round(x) __builtin_round(x)
#define roundf(x) __builtin_roundf(x)
double log(double x);
double log10(double x);
double pow(double base, double exponent);
float log2f(float x);
