#include "deck.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <rubberband/rubberband-c.h>

#include "reverb.h"

#define SRC_CAP 65536           // decoded audio kept in memory, in frames
#define HISTORY 16384           // of which this much is already played
#define LEAD_IN 0.15            // seconds decoded ahead of a seek target
#define FEED 512                // largest chunk handed to the stretcher
#define JOIN 512                // crossfade when the stretcher joins in
#define TAIL_FLOOR 3e-5f        // -90 dB
#define TAIL_QUIET 40           // blocks below the floor before the deck stops

// the deck plays one song: decoder -> speed/pitch -> reverb -> fade
struct ap_deck {
	enum ap_deck_state state;
	uint64_t serial;
	struct ap_decoder *dec;
	double duration;

	// source window: src[c][0] is frame "base" of the song
	float *src[2];
	int64_t base;
	int fill;
	int64_t rd;             // next frame to consume
	int eof;

	double pos;             // song position of the next output frame

	struct ap_fx fx;        // target
	double speed, pitch;    // gliding towards it

	RubberBandState rb;
	int stretching;
	int rb_final;
	int rb_skip;            // start-up delay still to throw away
	int join_left;
	float join[2][JOIN];

	struct ap_reverb *rv;
	int quiet;

	float fade_from, fade_to;
	int64_t fade_at, fade_len;
};

struct ap_deck *ap_deck_new(void) {
	struct ap_deck *dk = calloc(1, sizeof(*dk));

	if (!dk)
		return NULL;
	dk->src[0] = calloc(SRC_CAP, sizeof(float));
	dk->src[1] = calloc(SRC_CAP, sizeof(float));
	dk->rv = ap_reverb_new();
	if (!dk->src[0] || !dk->src[1] || !dk->rv) {
		ap_deck_free(dk);
		return NULL;
	}
	dk->fade_to = 1.0f;
	return dk;
}

void ap_deck_free(struct ap_deck *dk) {
	if (!dk)
		return;
	ap_decoder_close(dk->dec);
	if (dk->rb)
		rubberband_delete(dk->rb);
	ap_reverb_free(dk->rv);
	free(dk->src[0]);
	free(dk->src[1]);
	free(dk);
}

// source window
double ap_deck_lead_in(double start) {
	return start > LEAD_IN ? start - LEAD_IN : 0.0;
}

static void src_reset(struct ap_deck *dk, double sec) {
	dk->base = llrint(ap_deck_lead_in(sec) * AP_RATE);
	dk->rd = llrint(sec * AP_RATE);
	dk->fill = 0;
	dk->eof = 0;
	dk->pos = (double)dk->rd;
}

// frames available from the read position, decoding up to "want" of them
static int src_ensure(struct ap_deck *dk, int want) {
	int have = (int)(dk->base + dk->fill - dk->rd);

	while (have < want && !dk->eof) {
		int chunk = 2048, got;

		if (dk->fill + chunk > SRC_CAP) {
			int drop = (int)(dk->rd - dk->base) - HISTORY;

			if (drop <= 0)
				break;
			for (int c = 0; c < 2; c++)
				memmove(dk->src[c], dk->src[c] + drop,
					(size_t)(dk->fill - drop) * sizeof(float));
			dk->base += drop;
			dk->fill -= drop;
		}
		got = ap_decoder_read(dk->dec, dk->src[0] + dk->fill,
				      dk->src[1] + dk->fill, chunk);
		dk->fill += got;
		have += got;
		if (got < chunk)
			dk->eof = 1;
	}
	if (have < 0)
		return 0;
	return have < want ? have : want;
}

// copies n frames starting at "from", zeros where the window has nothing
static void src_copy(const struct ap_deck *dk, int64_t from, int n,
		     float *l, float *r) {
	for (int i = 0; i < n; i++) {
		int64_t at = from + i - dk->base;
		int ok = at >= 0 && at < dk->fill;

		l[i] = ok ? dk->src[0][at] : 0.0f;
		r[i] = ok ? dk->src[1][at] : 0.0f;
	}
}

// speed and pitch
static double pitch_ratio(double semitones) {
	return pow(2.0, semitones / 12.0);
}

static void rb_apply(struct ap_deck *dk) {
	rubberband_set_time_ratio(dk->rb, 1.0 / dk->speed);
	rubberband_set_pitch_scale(dk->rb, pitch_ratio(dk->pitch));
}

static void rb_feed(struct ap_deck *dk, const float *l, const float *r, int n,
		    int final) {
	const float *in[2] = { l, r };

	rubberband_process(dk->rb, in, (unsigned int)n, final);
}

// start stretching at the current position without a gap in the sound
static void stretch_begin(struct ap_deck *dk, int join) {
	float l[FEED], r[FEED];
	int64_t from;
	int pad;

	if (!dk->rb) {
		// only the "finer" engine: the other one resets its phases on
		// false transients, which leaves steady notes up to 30 cents
		// flat, and saves no more than a few percent of one core.
		dk->rb = rubberband_new(AP_RATE, 2,
			RubberBandOptionProcessRealTime |
			RubberBandOptionPitchHighConsistency |
			RubberBandOptionChannelsTogether |
			RubberBandOptionThreadingNever |
			RubberBandOptionEngineFiner,
			1.0 / dk->speed, pitch_ratio(dk->pitch));
		if (!dk->rb)
			return;
		rubberband_set_max_process_size(dk->rb, FEED);
	} else {
		rubberband_reset(dk->rb);
	}
	rb_apply(dk);

	dk->join_left = 0;
	if (join) {
		int n = src_ensure(dk, JOIN);

		src_copy(dk, dk->rd, JOIN, dk->join[0], dk->join[1]);
		dk->join_left = n < JOIN ? 0 : JOIN;
	}

	// the stretcher wants a lead-in before the first real sample.
	// giving it the audio that has just been played, rather than silence,
	// lets it come in at full level.
	src_ensure(dk, FEED);
	pad = (int)rubberband_get_preferred_start_pad(dk->rb);
	dk->rb_skip = (int)rubberband_get_start_delay(dk->rb);
	for (from = dk->rd - pad; pad > 0; ) {
		int n = pad < FEED ? pad : FEED;

		src_copy(dk, from, n, l, r);
		rb_feed(dk, l, r, n, 0);
		from += n;
		pad -= n;
	}
	dk->rb_final = 0;
	dk->stretching = 1;
}

static int pull_stretched(struct ap_deck *dk, float *l, float *r, int n) {
	double left;
	int done = 0;

	while (done < n) {
		float *out[2] = { l + done, r + done };
		int avail = rubberband_available(dk->rb);
		int k;

		if (avail > 0 && dk->rb_skip > 0) {
			float sl[FEED], sr[FEED];
			float *trash[2] = { sl, sr };

			k = dk->rb_skip < avail ? dk->rb_skip : avail;
			k = k < FEED ? k : FEED;
			dk->rb_skip -= (int)rubberband_retrieve(dk->rb, trash,
								(unsigned int)k);
			continue;
		}
		if (avail > 0) {
			k = avail < n - done ? avail : n - done;
			done += (int)rubberband_retrieve(dk->rb, out,
							 (unsigned int)k);
			continue;
		}
		if (dk->rb_final)
			break;

		k = (int)rubberband_get_samples_required(dk->rb);
		if (k <= 0 || k > FEED)
			k = FEED;
		{
			float fl[FEED], fr[FEED];
			int got = src_ensure(dk, k);

			src_copy(dk, dk->rd, got, fl, fr);
			dk->rd += got;
			dk->rb_final = got < k;
			rb_feed(dk, fl, fr, got, dk->rb_final);
		}
	}

	// the stretcher rounds the end up; the song ends where it ends
	if (dk->eof) {
		left = ((double)(dk->base + dk->fill) - dk->pos) / dk->speed;
		if (left < done)
			done = left > 0 ? (int)ceil(left) : 0;
	}

	for (int i = 0; i < done && dk->join_left > 0; i++, dk->join_left--) {
		int at = JOIN - dk->join_left;
		float w = (float)(at + 1) / (JOIN + 1);

		l[i] = l[i] * w + dk->join[0][at] * (1.0f - w);
		r[i] = r[i] * w + dk->join[1][at] * (1.0f - w);
	}

	dk->pos += done * dk->speed;
	return done;
}

static double glide(double cur, double target) {
	double next = cur + (target - cur) * 0.15;

	return fabs(target - next) < 1e-4 ? target : next;
}

static int pull(struct ap_deck *dk, float *l, float *r, int n) {
	int got;

	if (dk->speed != dk->fx.speed || dk->pitch != dk->fx.pitch) {
		if (!dk->stretching)
			stretch_begin(dk, 1);
		dk->speed = glide(dk->speed, dk->fx.speed);
		dk->pitch = glide(dk->pitch, dk->fx.pitch);
		if (dk->stretching)
			rb_apply(dk);
	}
	if (dk->stretching)
		return pull_stretched(dk, l, r, n);

	got = src_ensure(dk, n);
	src_copy(dk, dk->rd, got, l, r);
	dk->rd += got;
	dk->pos = (double)dk->rd;
	return got;
}

// control
static struct ap_fx sane(const struct ap_fx *fx) {
	struct ap_fx f = *fx;

	f.speed = fmin(fmax(f.speed, AP_SPEED_MIN), AP_SPEED_MAX);
	f.pitch = fmin(fmax(f.pitch, AP_PITCH_MIN), AP_PITCH_MAX);
	return f;
}

// take over the target values at once: nothing is sounding yet
static void snap(struct ap_deck *dk) {
	dk->speed = dk->fx.speed;
	dk->pitch = dk->fx.pitch;
	dk->stretching = 0;
	dk->join_left = 0;
	if (fabs(dk->speed - 1.0) > 1e-9 || fabs(dk->pitch) > 1e-9)
		stretch_begin(dk, 0);
}

void ap_deck_load(struct ap_deck *dk, struct ap_decoder *dec, uint64_t serial,
		  double start, const struct ap_fx *fx) {
	ap_deck_unload(dk);
	dk->dec = dec;
	dk->serial = serial;
	dk->duration = ap_decoder_duration(dec);
	dk->fx = sane(fx);
	src_reset(dk, start);
	snap(dk);
	ap_reverb_reset(dk->rv);
	ap_reverb_set(dk->rv, dk->fx.reverb, dk->fx.decay, dk->fx.damping, 1);
	dk->quiet = 0;
	dk->fade_from = dk->fade_to = 1.0f;
	dk->fade_at = dk->fade_len = 0;
	dk->state = AP_DECK_READY;
}

void ap_deck_unload(struct ap_deck *dk) {
	ap_decoder_close(dk->dec);
	dk->dec = NULL;
	dk->serial = 0;
	dk->state = AP_DECK_IDLE;
}

int ap_deck_seek(struct ap_deck *dk, double sec) {
	if (!dk->dec || ap_decoder_seek(dk->dec, ap_deck_lead_in(sec)) < 0)
		return -1;
	src_reset(dk, sec);
	snap(dk);
	ap_reverb_reset(dk->rv);
	dk->fade_from = dk->fade_to = 1.0f;
	dk->fade_len = 0;
	if (dk->state == AP_DECK_TAIL)
		dk->state = AP_DECK_PLAYING;
	return 0;
}

void ap_deck_set_fx(struct ap_deck *dk, const struct ap_fx *fx) {
	dk->fx = sane(fx);
	ap_reverb_set(dk->rv, dk->fx.reverb, dk->fx.decay, dk->fx.damping,
		      dk->state == AP_DECK_READY);
	if (dk->state == AP_DECK_READY) {
		// not audible yet: restart from the beginning with the new sound
		dk->rd = (int64_t)dk->pos;
		snap(dk);
	}
}

void ap_deck_fade(struct ap_deck *dk, float from, float to, int64_t frames) {
	dk->fade_from = from;
	dk->fade_to = to;
	dk->fade_at = 0;
	dk->fade_len = frames;
}

static float fade_gain(const struct ap_deck *dk, int64_t at) {
	double x;

	if (at >= dk->fade_len)
		return dk->fade_to;
	x = (double)at / (double)dk->fade_len;
	if (dk->fade_to > dk->fade_from)
		return dk->fade_from + (dk->fade_to - dk->fade_from) *
			(float)sin(x * M_PI_2);
	return dk->fade_to + (dk->fade_from - dk->fade_to) *
		(float)cos(x * M_PI_2);
}

int ap_deck_render(struct ap_deck *dk, float *l, float *r, int off) {
	int got = 0, end = AP_BLOCK;
	float tail;

	if (dk->state == AP_DECK_PLAYING) {
		got = pull(dk, l + off, r + off, AP_BLOCK - off);
		if (off + got < AP_BLOCK) {
			end = off + got;
			dk->state = AP_DECK_TAIL;
			dk->quiet = 0;
		}
	} else {
		end = 0;
	}
	if (off) {
		memset(l, 0, (size_t)off * sizeof(float));
		memset(r, 0, (size_t)off * sizeof(float));
	}
	memset(l + off + got, 0, (size_t)(AP_BLOCK - off - got) * sizeof(float));
	memset(r + off + got, 0, (size_t)(AP_BLOCK - off - got) * sizeof(float));

	tail = ap_reverb_process(dk->rv, l, r, AP_BLOCK);

	if (dk->fade_at < dk->fade_len || dk->fade_to != 1.0f) {
		float g0 = fade_gain(dk, dk->fade_at);
		float g1 = fade_gain(dk, dk->fade_at + AP_BLOCK);

		for (int i = 0; i < AP_BLOCK; i++) {
			float g = g0 + (g1 - g0) * (float)i / AP_BLOCK;

			l[i] *= g;
			r[i] *= g;
		}
		tail *= g1;
		dk->fade_at += AP_BLOCK;
		// faded out completely: nothing of it can be heard any more
		if (dk->fade_at >= dk->fade_len && dk->fade_to == 0.0f) {
			ap_deck_unload(dk);
			return end;
		}
	}

	if (dk->state == AP_DECK_TAIL) {
		dk->quiet = tail < TAIL_FLOOR ? dk->quiet + 1 : 0;
		// without reverb there is no tail and nothing to wait for
		if (dk->quiet >= TAIL_QUIET ||
		    (tail == 0.0f && dk->fx.reverb == 0.0))
			ap_deck_unload(dk);
	}
	return end;
}

enum ap_deck_state ap_deck_state(const struct ap_deck *dk) {
	return dk->state;
}

void ap_deck_start(struct ap_deck *dk) {
	if (dk->state == AP_DECK_READY)
		dk->state = AP_DECK_PLAYING;
}

uint64_t ap_deck_serial(const struct ap_deck *dk) {
	return dk->serial;
}

double ap_deck_position(const struct ap_deck *dk) {
	return dk->pos / AP_RATE;
}

double ap_deck_duration(const struct ap_deck *dk) {
	// once the end has been decoded the exact length is known
	if (dk->eof)
		return (double)(dk->base + dk->fill) / AP_RATE;
	return dk->duration;
}

double ap_deck_speed(const struct ap_deck *dk) {
	return dk->speed;
}
