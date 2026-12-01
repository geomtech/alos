/* ALOS errno-aware adaptation of musl ldexp. */
#include <errno.h>
#include <float.h>
#include <math.h>
#include <stdint.h>

double ldexp(double x, int n)
{
	double result = scalbn(x, n);
	if (isfinite(x) && x != 0) {
		int exponent;
		frexp(x, &exponent);
		int64_t scaled_exponent = (int64_t)exponent + n;
		/* Le scaling inverse distingue les sous-normaux exacts des underflows. */
		if (scaled_exponent > DBL_MAX_EXP ||
		    scaled_exponent < DBL_MIN_EXP - DBL_MANT_DIG + 1 ||
		    (scaled_exponent < DBL_MIN_EXP && scalbn(result, -n) != x))
			errno = ERANGE;
	}
	return result;
}
