#ifndef AP_OUTPUT_H
#define AP_OUTPUT_H

struct ap_output;

typedef void (*ap_pull_fn)(void *user, float *out, int frames);
// called from the output's own thread. ok = 0: the sound server went away
typedef void (*ap_output_state_fn)(void *user, int ok, const char *msg);

// returns NULL if there is no sound server to connect to
struct ap_output *ap_output_new(const char *app_name, const char *app_id,
				ap_pull_fn pull, void *pull_user,
				ap_output_state_fn state, void *state_user);
void ap_output_free(struct ap_output *o);

// an inactive output lets the sound card go to sleep
void ap_output_set_active(struct ap_output *o, int active);

#endif
