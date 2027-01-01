/* math.h: Ingot decoder under BootAI (see README) */
#ifndef BA_INGOT_COMPAT_MATH_H
#define BA_INGOT_COMPAT_MATH_H
#define INFINITY (__builtin_inff())
#define NAN (__builtin_nanf(""))
#define HUGE_VAL (__builtin_huge_val())
#define isnan(x) __builtin_isnan(x)
#define isinf(x) __builtin_isinf(x)
#define isfinite(x) __builtin_isfinite(x)
#define signbit(x) __builtin_signbit(x)
double fabs(double x);
float fabsf(float x);
double sqrt(double x);
float sqrtf(float x);
float roundf(float x);
double fmax(double a, double b);
double fmin(double a, double b);
double floor(double x);
double ceil(double x);
double log(double x);
double log2(double x);
double exp(double x);
double pow(double b, double e);
double ldexp(double x, int e);
float ldexpf(float x, int e);
float nextafterf(float x, float y);
long lround(double x);
#endif
