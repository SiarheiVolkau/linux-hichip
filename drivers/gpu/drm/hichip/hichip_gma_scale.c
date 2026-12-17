/* SPDX-License-Identifier: GPL-2.0+ */

#include <linux/math64.h>
#include <linux/string.h>

#include "hichip_gma.h"

/* Downscaling isn't tested, there even no
 * understanding if these calculations used
 * by hardware to do the scaling.
 * For upscaling they're definitely not used.
 *
 * Correctness of gaussian and nearest filters
 * below isn't proved.
 */
#define ENABLE_NONTESTED 0

#if defined(ENABLE_NONTESTED) && ENABLE_NONTESTED

/* Algorithms taken from drm/imx/dcss/dcss-scaler.c
 * and adapted for HiChip 3-4 taps, 16 phases,
 * 8 frac bits destination. */

/* scaler coefficients generator */
#define PSC_BITS_FOR_PHASE 4
#define PSC_NUM_PHASES 16
#define PSC_STORED_PHASES (PSC_NUM_PHASES / 2 + 1)
#define PSC_NUM_TAPS_H 4
#define PSC_NUM_TAPS_V 3
#define PSC_NUM_TAPS_MAX PSC_NUM_TAPS_H
#define PSC_COEFF_PRECISION 8
#define PSC_PHASE_FRACTION_BITS 12
#define PSC_PHASE_MASK (PSC_NUM_PHASES - 1)
#define PSC_Q_FRACTION 19

typedef int q13_19_t;

#define Q13_19_One  (1 << PSC_Q_FRACTION)
#define Q13_19_Half (Q13_19_One / 2)

/**
 * mult_q13_19() - Performs fixed-point multiplication.
 * @A: multiplier
 * @B: multiplicand
 */
static inline q13_19_t mult_q13_19(q13_19_t A, q13_19_t B)
{
	q13_19_t result;
	s64 temp;

#if defined(__mips_dsp)
	/* signed 32x32 multiplication with 64-bit result */
	temp = __builtin_mips_mult(A, B);
	/* extract signed 32-bit with rounding */
	result = __builtin_mips_extr_r_w(temp, PSC_Q_FRACTION);
#else
	temp = (int64_t)A * (int64_t)B;
	temp += Q13_19_Half;
	result = (int)(temp >> PSC_Q_FRACTION);
#endif
	return result;
}

/**
 * div_q13_19() - Performs fixed-point division.
 * @A: dividend
 * @B: divisor (must be positive)
 */
static q13_19_t div_q13_19(q13_19_t A, q13_19_t B)
{
	q13_19_t result;
	s64 temp;

	temp = (int64_t)A * Q13_19_One;
	if ((A >= 0 && B >= 0) || (A < 0 && B < 0))
		temp += B / 2;
	else
		temp -= B / 2;

	result = div_s64(temp, B);
	return result;
}

/**
 * exp_approx_q() - Compute approximation to exp(x) function using Taylor
 *		    series.
 * @x: fixed-point argument of exp function
 */
static q13_19_t exp_approx_q13_19(q13_19_t x)
{
	int sum = Q13_19_One;
	int term = Q13_19_One;

	term = mult_q13_19(term, div_q13_19(x, Q13_19_One));
	sum += term;
	term = mult_q13_19(term, div_q13_19(x, 2 * Q13_19_One));
	sum += term;
	term = mult_q13_19(term, div_q13_19(x, 3 * Q13_19_One));
	sum += term;
	term = mult_q13_19(term, div_q13_19(x, 4 * Q13_19_One));
	sum += term;

	return sum;
}

/**
 * hichip_scaler_gaussian_filter() - Generate gaussian prototype filter.
 * @fc_q: fixed-point cutoff frequency normalized to range [0, 1]
 * @use_5_taps: indicates whether to use 5 taps or 7 taps
 * @phase0_identity: whether to override phase 0 coefficients with identity filter
 * @coef: output filter coefficients
 */
static void hichip_scaler_gaussian_filter(q13_19_t fc_q, bool phase0_identity, int taps,
					  q13_19_t coef[PSC_STORED_PHASES][PSC_NUM_TAPS_MAX])
{
	q13_19_t sigma_q, g0_q, g1_q, g2_q;
	int tap_cnt1, tap_cnt2, tap_idx, phase_cnt;
	int mid;
	int phase;
	int i;

	memset(coef, 0, sizeof(q13_19_t) * PSC_STORED_PHASES * PSC_NUM_TAPS_MAX);

	mid = (PSC_NUM_PHASES * taps) / 2 - 1;
	phase_cnt = (PSC_NUM_PHASES * (PSC_NUM_TAPS_MAX + 1)) / 2;
	tap_cnt1 = (PSC_NUM_PHASES * PSC_NUM_TAPS_MAX) / 2;
	tap_cnt2 = (PSC_NUM_PHASES * PSC_NUM_TAPS_MAX) / 2;

	/* seed gaussian filter generator */
	sigma_q = div_q13_19(Q13_19_Half, fc_q);
	g0_q = Q13_19_One;
	g1_q = exp_approx_q13_19(div_q13_19(-Q13_19_Half,
				 mult_q13_19(sigma_q, sigma_q)));
	g2_q = mult_q13_19(g1_q, g1_q);
	coef[phase_cnt & PSC_PHASE_MASK][tap_cnt1 >> PSC_BITS_FOR_PHASE] = g0_q;

	for (i = 0; i < mid; i++) {
		phase_cnt++;
		tap_cnt1--;
		tap_cnt2++;

		g0_q = mult_q13_19(g0_q, g1_q);
		g1_q = mult_q13_19(g1_q, g2_q);

		if ((phase_cnt & PSC_PHASE_MASK) <= 8) {
			tap_idx = tap_cnt1 >> PSC_BITS_FOR_PHASE;
			coef[phase_cnt & PSC_PHASE_MASK][tap_idx] = g0_q;
		}
		if (((-phase_cnt) & PSC_PHASE_MASK) <= 8) {
			tap_idx = tap_cnt2 >> PSC_BITS_FOR_PHASE;
			coef[(-phase_cnt) & PSC_PHASE_MASK][tap_idx] = g0_q;
		}
	}

	phase_cnt++;
	tap_cnt1--;
	coef[phase_cnt & PSC_PHASE_MASK][tap_cnt1 >> PSC_BITS_FOR_PHASE] = 0;

	/* override phase 0 with identity filter if specified */
	if (phase0_identity)
		for (i = 0; i < PSC_NUM_TAPS_MAX; i++)
			coef[0][i] = (i == (taps >> 1)) ? Q13_19_One : 0;

	/* normalize coef */
	for (phase = 0; phase < PSC_STORED_PHASES; phase++) {
		int sum = 0;
		s64 ll_temp;

		for (i = 0; i < PSC_NUM_TAPS_MAX; i++)
			sum += coef[phase][i];
		for (i = 0; i < PSC_NUM_TAPS_MAX; i++) {
			ll_temp = coef[phase][i];
			ll_temp <<= PSC_Q_FRACTION;
			ll_temp += sum >> 1;
			ll_temp = div_s64(ll_temp, sum);
			coef[phase][i] = (int)ll_temp;
		}
	}
}

static void hichip_scaler_nearest_neighbor_filter(int taps,
						q13_19_t coef[PSC_STORED_PHASES][PSC_NUM_TAPS_MAX])
{
	int i, j;

	for (i = 0; i < PSC_STORED_PHASES; i++)
		for (j = 0; j < PSC_NUM_TAPS_MAX; j++)
			coef[i][j] = (j == (taps >> 1)) ? Q13_19_One : 0;
}

/**
 * hichip_scaler_filter_design() - Compute filter coefficients using
 *				 Gaussian filter.
 * @src_length: length of input
 * @dst_length: length of output
 * @taps: 3 or 4 taps per phase accepted
 * @phase0_identity: whether to override phase 0 coefficients with identity filter
 * @coef: output coefficients
 * @nn_interpolation: whether to use nearest neighbor instead of gaussian filter
 */
static int
hichip_scaler_filter_design(int src_length, int dst_length,
			    int taps, bool phase0_identity,
			    q13_19_t coef[PSC_STORED_PHASES][PSC_NUM_TAPS_MAX],
			    bool nn_interpolation)
{
	int fc_q;

	if (taps != PSC_NUM_TAPS_H && taps != PSC_NUM_TAPS_V)
		return -EINVAL;

	if (src_length <= 0 || dst_length <= 0)
		return -EINVAL;

	/* compute cutoff frequency */
	if (dst_length >= src_length)
		fc_q = Q13_19_One / PSC_NUM_PHASES;
	else
		fc_q = div_s64((s64)dst_length * Q13_19_One,
			       (s64)src_length * PSC_NUM_PHASES);

	if (nn_interpolation)
		hichip_scaler_nearest_neighbor_filter(taps, coef);
	else
		hichip_scaler_gaussian_filter(fc_q, phase0_identity, taps, coef);
	return 0;
}

/* NB: Incorrect rounding for exact halfway point negatives */
static inline int q13_19_to_scale_coeff(q13_19_t c)
{
	const unsigned int shift = PSC_Q_FRACTION - PSC_COEFF_PRECISION;

#if defined(__mips_dsp)
	return __builtin_mips_shra_r_w(c, shift);
#else
	return ((c >> (shift - 1)) + 1) >> 1;
#endif
}

static void
hichip_write_h_filter(u16 out[128],
		      const q13_19_t coef[PSC_STORED_PHASES][PSC_NUM_TAPS_MAX])
{
	memset(out, 0, sizeof(u16) * 128);

	/* Direct phases: 0..8 */
	for (unsigned int i = 0; i < PSC_STORED_PHASES; i++) {
		u16 *p = &out[8 * i];

		p[0] = q13_19_to_scale_coeff(coef[i][3]) & 0x0ff;
		p[1] = q13_19_to_scale_coeff(coef[i][2]) & 0x1ff;
		p[2] = q13_19_to_scale_coeff(coef[i][1]) & 0x1ff;
		p[3] = q13_19_to_scale_coeff(coef[i][0]) & 0x0ff;
	}

	/* Mirrored phases: 9..15 */
	for (unsigned int i = PSC_STORED_PHASES; i < PSC_NUM_PHASES; i++) {
		u16 *p = &out[8 * i];
		unsigned int phase = PSC_NUM_PHASES - i;

		p[0] = q13_19_to_scale_coeff(coef[phase][0]) & 0x0ff;
		p[1] = q13_19_to_scale_coeff(coef[phase][1]) & 0x1ff;
		p[2] = q13_19_to_scale_coeff(coef[phase][2]) & 0x1ff;
		p[3] = q13_19_to_scale_coeff(coef[phase][3]) & 0x0ff;
	}
}

static void
hichip_write_v_filter(u16 out[128],
		      const q13_19_t coef[PSC_STORED_PHASES][PSC_NUM_TAPS_MAX])
{
	memset(out, 0, sizeof(u16) * 128);

	/* Direct phases: 0..8 */
	for (unsigned int i = 0; i < PSC_STORED_PHASES; i++) {
		u16 *p = &out[8 * i];

		p[1] = q13_19_to_scale_coeff(coef[i][2]) & 0x1ff;
		p[2] = q13_19_to_scale_coeff(coef[i][1]) & 0x1ff;
		p[3] = q13_19_to_scale_coeff(coef[i][0]) & 0x1ff;
	}

	/* Mirrored phases: 9..15 */
	for (unsigned int i = PSC_STORED_PHASES; i < PSC_NUM_PHASES; i++) {
		u16 *p = &out[8 * i];
		unsigned int phase = PSC_NUM_PHASES - i;

		p[1] = q13_19_to_scale_coeff(coef[phase][0]) & 0x1ff;
		p[2] = q13_19_to_scale_coeff(coef[phase][1]) & 0x1ff;
		p[3] = q13_19_to_scale_coeff(coef[phase][2]) & 0x1ff;
	}
}

#endif

void hichip_gma_setup_scale(hichip_gma_dmba_block_t *dmba,
			    int sx, int sy, int dx, int dy, bool nn)
{
	bool scale = sx != dx || sy != dy;
	bool upscale = sx < dx || sy < dy;
	bool tap3 = false;
	u32 val;

#if defined(ENABLE_NONTESTED) && ENABLE_NONTESTED
	/* Vendor enables TAP_3 for h-scale coefficients > 4/3 (downscale) */
	tap3 = sx * 3 >= dx * 4;

	if (scale) {
		q13_19_t coefx[PSC_STORED_PHASES][PSC_NUM_TAPS_MAX];
		q13_19_t coefy[PSC_STORED_PHASES][PSC_NUM_TAPS_MAX];
		s16 *h_flt, *v_flt;
		int ret;

		ret = hichip_scaler_filter_design(sx, dx, 4, sx == dx,
						  coefx, nn);
		BUG_ON (ret);
		ret = hichip_scaler_filter_design(sy, dy, 3, sy == dy,
						  coefy, nn);
		BUG_ON (ret);

		h_flt = (s16*)&dmba->buf[64];
		v_flt = &h_flt[128];
		hichip_write_h_filter(h_flt, coefx);
		hichip_write_v_filter(v_flt, coefy);
	}
#endif
	val = dmba->header.ctrl0;
	val &= ~GMA_SCALE_FIELDS_MASK;
	val |= scale ? GMA_SCALE_ENABLE : GMA_SCALE_DISABLE;
	val |= upscale ? GMA_SCALE_EDGE_PRESERVE : GMA_SCALE_NO_EDGE_PRESERVE;
	dmba->header.ctrl0 = val;

	dmba->header.scale_ctrl0 = GMA_SCALE_MODE_FILTER;
	if (tap3)
		dmba->header.scale_ctrl0 |= GMA_FILTER_SELECT_TAP_3;
	else
		dmba->header.scale_ctrl0 |= GMA_FILTER_SELECT_TAP_2;
	dmba->header.scale_ctrl1 =
		  GMA_SCALE_RATIO_H(DIV_ROUND_CLOSEST(0x1000 * sx, dx))
		| GMA_SCALE_RATIO_V(DIV_ROUND_CLOSEST(0x1000 * sy, dy));
}

int hichip_gma_check_scale(int sx, int sy, int dx, int dy)
{
	u32 hratio, vratio;
	if (sx <= 0 || sy <= 0 || dx <= 0 || dy <= 0)
		return -EINVAL;
#if !defined(ENABLE_NONTESTED) || !(ENABLE_NONTESTED)
	if (sx > dx || sy > dy) /* downscaling not tested */
		return -ENOTSUPP;
#endif
	hratio = DIV_ROUND_CLOSEST(0x1000 * sx, dx);
	vratio = DIV_ROUND_CLOSEST(0x1000 * sy, dy);
	if (!hratio || hratio > 0xffff)
		return -ENOTSUPP;
	if (!vratio || vratio > 0xffff)
		return -ENOTSUPP;
	return 0;
}
