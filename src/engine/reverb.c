//   in -> low cut -> pre-delay -> 4 allpasses -> [ 8 delays <- Hadamard ] -> out
#include "reverb.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "decoder.h"

#define LINES 8
#define LINE_CAP 4096           // power of two, longer than the longest line
#define LINE_MASK (LINE_CAP - 1)
#define DIFF 4
#define DIFF_CAP 1024
#define DIFF_MASK (DIFF_CAP - 1)
#define PRE_CAP 2048
#define PRE_MASK (PRE_CAP - 1)
#define PRE_DELAY 960           // 20 ms
#define MOD_DEPTH 9.0f          // samples
#define MOD_HZ 0.43

// mutually prime, so that the echoes do not line up into a pitch
static const int line_len[LINES] = {
	1523, 1787, 1987, 2297, 2557, 2927, 3259, 3539
};
static const int diff_len[2][DIFF] = {
	{ 229, 173, 613, 449 },
	{ 241, 163, 631, 433 },
};
static const float diff_gain[DIFF] = { 0.75f, 0.75f, 0.625f, 0.625f };

struct ap_reverb {
	float line[LINES][LINE_CAP];
	float diff[2][DIFF][DIFF_CAP];
	float pre[2][PRE_CAP];
	float lp[LINES];
	float gain[LINES];
	float hp_state[2];
	float mod_s, mod_c, rot_s, rot_c;
	unsigned int pos;

	double amount, decay, damping;          // gliding
	double t_amount, t_decay, t_damping;    // targets
	float dry, wet;                         // gains at the end of last block
	int clean;                              // all buffers are zero
};

void ap_reverb_reset(struct ap_reverb *rv) {
	memset(rv->line, 0, sizeof(rv->line));
	memset(rv->diff, 0, sizeof(rv->diff));
	memset(rv->pre, 0, sizeof(rv->pre));
	memset(rv->lp, 0, sizeof(rv->lp));
	memset(rv->hp_state, 0, sizeof(rv->hp_state));
	rv->mod_s = 0.0f;
	rv->mod_c = 1.0f;
	rv->pos = 0;
	rv->clean = 1;
}

struct ap_reverb *ap_reverb_new(void) {
	struct ap_reverb *rv = calloc(1, sizeof(*rv));

	if (!rv)
		return NULL;
	rv->rot_s = (float)sin(2.0 * M_PI * MOD_HZ / AP_RATE);
	rv->rot_c = (float)cos(2.0 * M_PI * MOD_HZ / AP_RATE);
	ap_reverb_reset(rv);
	ap_reverb_set(rv, 0.0, 2.5, 0.4, 1);
	return rv;
}

void ap_reverb_free(struct ap_reverb *rv) {
	free(rv);
}

static void mix_gains(double amount, double decay, float *dry, float *wet) {
	// a longer tail holds more energy: scale it back to the same loudness
	double g = pow(10.0, -3.0 * 2485.0 / (decay * AP_RATE));
	double norm = sqrt(1.0 - g * g);

	*dry = (float)cos(amount * M_PI_2 * 0.7);
	*wet = (float)(sin(amount * M_PI_2) * norm * 0.62);
}

void ap_reverb_set(struct ap_reverb *rv, double amount, double decay,
		   double damping, int snap) {
	rv->t_amount = fmin(fmax(amount, 0.0), 1.0);
	rv->t_decay = fmin(fmax(decay, 0.2), 20.0);
	rv->t_damping = fmin(fmax(damping, 0.0), 1.0);
	if (snap) {
		rv->amount = rv->t_amount;
		rv->decay = rv->t_decay;
		rv->damping = rv->t_damping;
		mix_gains(rv->amount, rv->decay, &rv->dry, &rv->wet);
	}
}

static double glide(double cur, double target, double eps) {
	double next = cur + (target - cur) * 0.12;

	return fabs(target - next) < eps ? target : next;
}

static inline float diffuse(float buf[DIFF][DIFF_CAP], const int *len,
			    unsigned int pos, float x) {
	for (int i = 0; i < DIFF; i++) {
		float d = buf[i][(pos - (unsigned int)len[i]) & DIFF_MASK];
		float v = x - diff_gain[i] * d;

		buf[i][pos & DIFF_MASK] = v;
		x = d + diff_gain[i] * v;
	}
	return x;
}

float ap_reverb_process(struct ap_reverb *rv, float *l, float *r, int n) {
	float dry0 = rv->dry, wet0 = rv->wet, dry1, wet1, peak = 0.0f;
	float damp, hp;

	if (rv->amount == 0.0 && rv->t_amount == 0.0) {
		if (!rv->clean)
			ap_reverb_reset(rv);
		return 0.0f;
	}
	rv->clean = 0;

	rv->amount = glide(rv->amount, rv->t_amount, 1e-4);
	rv->decay = glide(rv->decay, rv->t_decay, 1e-3);
	rv->damping = glide(rv->damping, rv->t_damping, 1e-3);
	mix_gains(rv->amount, rv->decay, &dry1, &wet1);
	for (int i = 0; i < LINES; i++)
		rv->gain[i] = (float)(pow(10.0, -3.0 * line_len[i] /
					  (rv->decay * AP_RATE)) / sqrt(LINES));
	damp = (float)(rv->damping * 0.8);
	hp = (float)(1.0 - exp(-2.0 * M_PI * 110.0 / AP_RATE));

	for (int s = 0; s < n; s++) {
		unsigned int p = rv->pos++;
		float k = (float)(s + 1) / (float)n;
		float dry = dry0 + (dry1 - dry0) * k;
		float wet = wet0 + (wet1 - wet0) * k;
		float in[2] = { l[s], r[s] };
		float x[LINES], y[LINES], mod[4], wl, wr, t;

		for (int c = 0; c < 2; c++) {
			rv->hp_state[c] += hp * (in[c] - rv->hp_state[c]);
			rv->pre[c][p & PRE_MASK] = in[c] - rv->hp_state[c];
			in[c] = diffuse(rv->diff[c], diff_len[c], p,
					rv->pre[c][(p - PRE_DELAY) & PRE_MASK]);
		}

		t = rv->mod_s * rv->rot_c + rv->mod_c * rv->rot_s;
		rv->mod_c = rv->mod_c * rv->rot_c - rv->mod_s * rv->rot_s;
		rv->mod_s = t;
		mod[0] = MOD_DEPTH * (1.0f + rv->mod_s);
		mod[1] = MOD_DEPTH * (1.0f + rv->mod_c);
		mod[2] = MOD_DEPTH * (1.0f - rv->mod_s);
		mod[3] = MOD_DEPTH * (1.0f - rv->mod_c);

		for (int i = 0; i < LINES; i++) {
			float m = mod[i & 3];
			unsigned int whole = (unsigned int)m;
			float frac = m - (float)whole;
			unsigned int at = p - (unsigned int)line_len[i] + whole;
			float a = rv->line[i][at & LINE_MASK];
			float b = rv->line[i][(at + 1) & LINE_MASK];
			float v = a + (b - a) * frac;

			rv->lp[i] = v + damp * (rv->lp[i] - v);
			y[i] = rv->lp[i];
			x[i] = y[i] * rv->gain[i];
		}

		// 8-point Hadamard transform: the lossless feedback matrix
		for (int h = 4; h; h >>= 1)
			for (int i = 0; i < LINES; i++)
				if (!(i & h)) {
					float a = x[i], b = x[i + h];

					x[i] = a + b;
					x[i + h] = a - b;
				}

		for (int i = 0; i < LINES; i++)
			rv->line[i][p & LINE_MASK] = x[i] + in[i & 1] + 1e-20f;

		wl = (y[0] - y[2] + y[4] - y[6]) * wet;
		wr = (y[1] - y[3] + y[5] - y[7]) * wet;
		l[s] = l[s] * dry + wl;
		r[s] = r[s] * dry + wr;
		peak = fmaxf(peak, fmaxf(fabsf(wl), fabsf(wr)));
	}

	// the rotation drifts by rounding error, pull it back to unit length
	{
		float m = 1.0f / sqrtf(rv->mod_s * rv->mod_s + rv->mod_c * rv->mod_c);

		rv->mod_s *= m;
		rv->mod_c *= m;
	}
	rv->dry = dry1;
	rv->wet = wet1;
	return peak;
}
