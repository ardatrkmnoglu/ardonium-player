#ifndef AP_REVERB_H
#define AP_REVERB_H

struct ap_reverb;

struct ap_reverb *ap_reverb_new(void);
void ap_reverb_free(struct ap_reverb *rv);
void ap_reverb_reset(struct ap_reverb *rv);

// amount 0..1 (0 is an exact bypass), decay is the time in seconds to fall by
// 60 dB, damping 0..1 makes the tail darker. snap skips the parameter glide.
void ap_reverb_set(struct ap_reverb *rv, double amount, double decay,
		   double damping, int snap);

// in place, returns the peak of the reverberant part alone
float ap_reverb_process(struct ap_reverb *rv, float *l, float *r, int n);

#endif
