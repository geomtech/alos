/* ALOS errno-aware adaptation of musl ldexpf. */
#include <errno.h>
#include <float.h>
#include <math.h>
#include <stdint.h>

float ldexpf(float x, int n)
{
	float result = scalbnf(x, n);
	if (isfinite(x) && x != 0) {
		int exponent;
		frexpf(x, &exponent);
		int64_t scaled_exponent = (int64_t)exponent + n;
		if (scaled_exponent > FLT_MAX_EXP ||
		    scaled_exponent < FLT_MIN_EXP - FLT_MANT_DIG + 1 ||
		    (scaled_exponent < FLT_MIN_EXP && scalbnf(result, -n) != x))
			errno = ERANGE;
	}
	return result;
}
