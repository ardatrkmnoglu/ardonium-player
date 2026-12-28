// takes the place of mpris.c when GIO is not installed
#include "mpris.h"

#include <stddef.h>

struct ap_mpris *ap_mpris_new(const struct ap_mpris_info *info,
			      const struct ap_mpris_ops *ops, void *user) {
	(void)info;
	(void)ops;
	(void)user;
	return NULL;
}

void ap_mpris_free(struct ap_mpris *m) {
	(void)m;
}

void ap_mpris_update(struct ap_mpris *m, const struct ap_mpris_state *state) {
	(void)m;
	(void)state;
}

void ap_mpris_seeked(struct ap_mpris *m, double sec) {
	(void)m;
	(void)sec;
}

void ap_mpris_dispatch(struct ap_mpris *m) {
	(void)m;
}
