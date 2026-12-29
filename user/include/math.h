#ifndef _MATH_H
#define _MATH_H

/*
 * A small part of math.h (user/lib/math.c), on the x87 FPU.
 * Each process has its own FPU state (the kernel switches it).
 */

#if defined(__GNUC__)
#define HUGE_VAL  (__builtin_huge_val())
#define INFINITY  (__builtin_inff())
#define NAN       (__builtin_nanf(""))
#elif defined(__TINYC__)
#define HUGE_VAL  (__inf__)
#define INFINITY  ((float)__inf__)
#define NAN       ((float)__nan__)
#else
#define HUGE_VAL  (1e300 * 1e300)
#define INFINITY  ((float)HUGE_VAL)
#define NAN       ((float)(HUGE_VAL * 0.0))
#endif

#define M_E       2.7182818284590452354
#define M_LN2     0.69314718055994530942
#define M_LN10    2.30258509299404568402
#define M_PI      3.14159265358979323846
#define M_PI_2    1.57079632679489661923
#define M_SQRT2   1.41421356237309504880

/* Classification. Work for float, double and long double arguments. */
#define isnan(x)     ((x) != (x))
#define isinf(x)     (!isnan(x) && isnan((x) - (x)))
#define isfinite(x)  (!isnan((x) - (x)))
#define signbit(x)   __signbit((double)(x))

int __signbit(double x);

double fabs(double x);
double floor(double x);
double ceil(double x);
double trunc(double x);
double round(double x);
double fmod(double x, double y);
double sqrt(double x);

/* x * 2^exp */
double ldexp(double x, int exp);

/* x = m * 2^*exp with 0.5 <= |m| < 1 (m = x = 0 for 0, inf and NaN). */
double frexp(double x, int *exp);

/* Splits x into integer part (*ip) and fraction (returned), same sign. */
double modf(double x, double *ip);

/* x^y for integer y, else exp(y * log(x)) for x > 0. */
double pow(double x, double y);
double exp(double x);
double log(double x);
double log10(double x);

double sin(double x);
double cos(double x);
double tan(double x);
double atan(double x);
/* The angle of the point (x, y), -pi to pi */
double atan2(double y, double x);

float fabsf(float x);
long double ldexpl(long double x, int exp);

#endif
