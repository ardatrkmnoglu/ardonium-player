// ardonium audio engine
#ifndef AP_ENGINE_H
#define AP_ENGINE_H

#include <stdint.h>

#define AP_SPEED_MIN 0.25
#define AP_SPEED_MAX 3.0
#define AP_PITCH_MIN -12.0
#define AP_PITCH_MAX 12.0

// how a song sounds
struct ap_fx {
	double speed;    // 1 = as recorded, changes tempo only
	double pitch;    // semitones, does not change tempo
	double reverb;   // 0..1
	double decay;    // reverb time in seconds
	double damping;  // 0..1, how dark the reverb is
};

#define AP_FX_NEUTRAL { 1.0, 0.0, 0.0, 3.0, 0.4 }

// how one song hands over to the next
struct ap_transition {
	double seconds;  // overlap as heard; 0 joins them without a gap
};

enum ap_event {
	AP_EVENT_LOADED,        // the song passed to ap_engine_play() is on
	AP_EVENT_STARTED,       // the queued next song has taken over
	AP_EVENT_ENDED,         // the last song is over and has faded away
	AP_EVENT_ERROR,         // msg says why this song cannot be played
};

// called from an engine thread
typedef void (*ap_event_fn)(void *user, enum ap_event ev, uint64_t serial,
			    const char *msg);

struct ap_engine;

struct ap_engine *ap_engine_new(ap_event_fn fn, void *user);
void ap_engine_free(struct ap_engine *e);

// songs are identified by a serial that the caller picks and never reuses;
// serials have to increase. None of these calls block on the disk.
void ap_engine_play(struct ap_engine *e, uint64_t serial, const char *path,
		    double start, const struct ap_fx *fx);
void ap_engine_set_next(struct ap_engine *e, uint64_t serial, const char *path,
			const struct ap_fx *fx, const struct ap_transition *tr);
void ap_engine_clear_next(struct ap_engine *e);
void ap_engine_set_fx(struct ap_engine *e, uint64_t serial,
		      const struct ap_fx *fx);
void ap_engine_seek(struct ap_engine *e, uint64_t serial, double sec);
void ap_engine_stop(struct ap_engine *e);

void ap_engine_set_playing(struct ap_engine *e, int playing);
void ap_engine_set_volume(struct ap_engine *e, float gain);

// what is coming out of the speakers right now. 0 if that is another song
double ap_engine_position(struct ap_engine *e, uint64_t serial);
// exact once the end has been decoded, the container's word until then
double ap_engine_duration(struct ap_engine *e, uint64_t serial);

// for the output: real-time safe, writes n interleaved stereo frames
void ap_engine_pull(void *engine, float *out, int n);
// frames ready to be pulled
int ap_engine_buffered(struct ap_engine *e);

#endif
