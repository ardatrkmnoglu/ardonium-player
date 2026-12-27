#ifndef AP_LIMITER_H
#define AP_LIMITER_H

#define AP_LIMITER_DELAY 240    // 5 ms of look-ahead

// keeps the mix within -1..1
// audio that already fits passes through bit for bit, only delayed
struct ap_limiter {
	float delay[2][AP_LIMITER_DELAY];
	float env[AP_LIMITER_DELAY];
	int at;

	// sliding minimum over the look-ahead window
	float min_val[AP_LIMITER_DELAY + 1];
	long long min_idx[AP_LIMITER_DELAY + 1];
	int min_head, min_len;
	long long now;

	double env_sum;
	int env_active;    // entries of env[] below 1
	float env_last;
};

void ap_limiter_reset(struct ap_limiter *lm);
void ap_limiter_process(struct ap_limiter *lm, float *l, float *r, int n);

#endif
