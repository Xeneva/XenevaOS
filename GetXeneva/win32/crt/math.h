/* Get Xeneva: the msvcrt.dll functions it uses (see ../msvcrt.def) */
#ifndef _GX_MATH_H
#define _GX_MATH_H
double floor(double);
double ceil(double);
double sqrt(double);
double pow(double, double);
double fmod(double, double);
double cos(double);
double sin(double);
double acos(double);
double fabs(double);
double ldexp(double, int);
double frexp(double, int*);
double exp(double);
double log(double);
#endif
