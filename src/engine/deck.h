#ifndef AP_DECK_H
#define AP_DECK_H

#include <stdint.h>

#include "decoder.h"
#include "engine.h"

#define AP_BLOCK 256

struct ap_deck;

enum ap_deck_state {
	AP_DECK_IDLE,
	AP_DECK_READY,        // loaded, waiting for its turn
	AP_DECK_PLAYING,
	AP_DECK_TAIL,         // song is over, the reverb still rings
};

struct ap_deck *ap_deck_new(void);
void ap_deck_free(struct ap_deck *dk);

// takes ownership of dec. for start > 0 the decoder must already stand at
// ap_deck_lead_in(start): the deck wants to know what came just before.
double ap_deck_lead_in(double start);
void ap_deck_load(struct ap_deck *dk, struct ap_decoder *dec, uint64_t serial,
		  double start, const struct ap_fx *fx);
void ap_deck_unload(struct ap_deck *dk);
int ap_deck_seek(struct ap_deck *dk, double sec);
void ap_deck_set_fx(struct ap_deck *dk, const struct ap_fx *fx);

// gain ramp over n frames, following an equal-power curve
void ap_deck_fade(struct ap_deck *dk, float from, float to, int64_t frames);

// renders one block into l/r. the song starts at frame off; whatever comes
// before it is silent. returns the frame at which the song ended, or AP_BLOCK
// if it goes on.
int ap_deck_render(struct ap_deck *dk, float *l, float *r, int off);

enum ap_deck_state ap_deck_state(const struct ap_deck *dk);
void ap_deck_start(struct ap_deck *dk);
uint64_t ap_deck_serial(const struct ap_deck *dk);
double ap_deck_position(const struct ap_deck *dk);  // seconds of the song
double ap_deck_duration(const struct ap_deck *dk);
double ap_deck_speed(const struct ap_deck *dk);

#endif
