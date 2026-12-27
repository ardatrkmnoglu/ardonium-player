#include "limiter.h"

#include <math.h>
#include <string.h>

#include "decoder.h"

#define N AP_LIMITER_DELAY
#define WIN (N + 1)

void ap_limiter_reset(struct ap_limiter *lm) {
	memset(lm, 0, sizeof(*lm));
	for (int i = 0; i < N; i++)
		lm->env[i] = 1.0f;
	lm->env_sum = N;
	lm->env_last = 1.0f;
}

// smallest gain wanted by any sample still in the look-ahead window
static float window_min(struct ap_limiter *lm, float g) {
	while (lm->min_len) {
		int tail = (lm->min_head + lm->min_len - 1) % WIN;

		if (lm->min_val[tail] < g)
			break;
		lm->min_len--;
	}
	if (lm->min_len && lm->min_idx[lm->min_head] <= lm->now - WIN) {
		lm->min_head = (lm->min_head + 1) % WIN;
		lm->min_len--;
	}
	{
		int slot = (lm->min_head + lm->min_len) % WIN;

		lm->min_val[slot] = g;
		lm->min_idx[slot] = lm->now;
		lm->min_len++;
	}
	lm->now++;
	return lm->min_val[lm->min_head];
}

void ap_limiter_process(struct ap_limiter *lm, float *l, float *r, int n) {
	// 80 ms release
	const float release = 1.0f - expf(-1.0f / (0.08f * AP_RATE));

	for (int i = 0; i < n; i++) {
		float peak = fmaxf(fabsf(l[i]), fabsf(r[i]));
		float want = window_min(lm, peak > 1.0f ? 1.0f / peak : 1.0f);
		float env = lm->env_last, old = lm->env[lm->at], gain;
		float outl = lm->delay[0][lm->at], outr = lm->delay[1][lm->at];

		if (want < env)
			env = want;
		else
			env += (want - env) * release;
		if (env > 0.99999f)
			env = 1.0f;
		lm->env_last = env;

		// averaging the envelope over the look-ahead turns the attack
		// into a ramp that has fully arrived when the peak does
		lm->env_active += (env < 1.0f) - (old < 1.0f);
		lm->env_sum += (double)env - (double)old;
		lm->env[lm->at] = env;
		if (!lm->env_active) {
			lm->env_sum = N;
			gain = 1.0f;
		} else {
			gain = (float)(lm->env_sum / N);
		}

		lm->delay[0][lm->at] = l[i];
		lm->delay[1][lm->at] = r[i];
		lm->at = (lm->at + 1) % N;

		if (gain != 1.0f) {
			outl = fminf(fmaxf(outl * gain, -1.0f), 1.0f);
			outr = fminf(fmaxf(outr * gain, -1.0f), 1.0f);
		}
		l[i] = outl;
		r[i] = outr;
	}
}
