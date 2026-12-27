/*
 * Ardonium Sound Engine
 * Threads:
 *   caller  - posts commands, never waits
 *   loader  - opens files, so that a slow disk cannot interrupt the music
 *   engine  - renders blocks into the ring
 *   output  - ap_engine_pull(), real-time: no locks, no allocation
 */
#include "engine.h"

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <libavutil/log.h>

#include "deck.h"
#include "limiter.h"

#define DECKS 4
#define RING_FRAMES 32768u              // power of two, multiple of AP_BLOCK
#define RING_MASK (RING_FRAMES - 1)
#define STAMPS (RING_FRAMES / AP_BLOCK)
#define FILL_FRAMES 7680u               // 160 ms
#define GATE_STEP (1.0f / 480.0f)       // 10 ms ramp on play and pause
#define FLUSH_STEP (1.0f / 240.0f)      // 5 ms around a seek

enum cmd_type {
	CMD_PLAY,               // loader, then engine
	CMD_NEXT,               // loader, then engine
	CMD_CLEAR_NEXT,
	CMD_FX,
	CMD_SEEK,
	CMD_STOP,
};

struct cmd {
	struct cmd *link;
	enum cmd_type type;
	uint64_t serial;
	uint64_t ticket;        // position bookkeeping, see ap_engine_position()
	struct ap_fx fx;
	struct ap_transition tr;
	double sec;
	struct ap_decoder *dec;
	char *path;
};

struct queue {
	struct cmd *head, **tail;
	int kicked;             // wake up although there is no command
	pthread_mutex_t lock;
	pthread_cond_t wake;
};

// settings that arrived before the song they are for
struct wish {
	uint64_t serial;
	int has_fx, has_seek;
	struct ap_fx fx;
	double sec;
	uint64_t ticket;
};

// what a block of the ring contains, for the position display
struct stamp {
	_Atomic uint64_t serial;
	_Atomic double pos;
	_Atomic double speed;
};

struct ap_engine {
	ap_event_fn fn;
	void *user;
	pthread_t engine_thread, loader_thread;
	struct queue cmds, loads;
	_Atomic int quit;

	// ring: written by the engine thread, read by the output
	float ring[RING_FRAMES * 2];
	_Atomic uint64_t w, r;
	_Atomic uint64_t flush_to;
	_Atomic uint32_t flush_gen;
	struct stamp stamps[STAMPS];

	// output side
	_Atomic int playing;
	_Atomic float volume;
	float vol, gate, flush_gate;
	uint32_t flush_seen;

	// newest requests, to throw away loads that were overtaken
	_Atomic uint64_t want_play, want_next;

	// position while a play or seek is still on its way
	_Atomic uint64_t ticket_issued, ticket_done;
	_Atomic uint64_t aim_serial;
	_Atomic double aim_pos;
	_Atomic uint64_t len_serial;
	_Atomic double len;

	// engine thread only
	struct ap_deck *decks[DECKS];
	struct ap_deck *cur, *next;
	struct ap_transition next_tr;
	struct ap_limiter limiter;
	struct wish wishes[4];
	int wish_at;
	uint64_t last_serial;
	uint64_t ticket_pending;
	int drain;                // silent blocks owed to the limiter's delay
	int ended_due;
	float mix[2][AP_BLOCK], tmp[2][AP_BLOCK];
};

// command queues
static void queue_init(struct queue *q) {
	pthread_condattr_t attr;

	q->head = NULL;
	q->tail = &q->head;
	q->kicked = 0;
	pthread_mutex_init(&q->lock, NULL);
	pthread_condattr_init(&attr);
	pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
	pthread_cond_init(&q->wake, &attr);
	pthread_condattr_destroy(&attr);
}

static void queue_push(struct queue *q, struct cmd *c) {
	pthread_mutex_lock(&q->lock);
	c->link = NULL;
	*q->tail = c;
	q->tail = &c->link;
	pthread_cond_signal(&q->wake);
	pthread_mutex_unlock(&q->lock);
}

// wait_ms: 0 returns at once, < 0 waits for ever
static struct cmd *queue_pop(struct queue *q, int wait_ms, _Atomic int *quit) {
	struct timespec until;
	struct cmd *c;

	if (wait_ms > 0) {
		clock_gettime(CLOCK_MONOTONIC, &until);
		until.tv_nsec += (long)wait_ms * 1000000L;
		until.tv_sec += until.tv_nsec / 1000000000L;
		until.tv_nsec %= 1000000000L;
	}
	pthread_mutex_lock(&q->lock);
	while (!q->head && !q->kicked && wait_ms && !atomic_load(quit)) {
		if (wait_ms < 0)
			pthread_cond_wait(&q->wake, &q->lock);
		else if (pthread_cond_timedwait(&q->wake, &q->lock, &until))
			break;
	}
	q->kicked = 0;
	c = q->head;
	if (c) {
		q->head = c->link;
		if (!q->head)
			q->tail = &q->head;
	}
	pthread_mutex_unlock(&q->lock);
	return c;
}

static void queue_kick(struct queue *q) {
	pthread_mutex_lock(&q->lock);
	q->kicked = 1;
	pthread_cond_broadcast(&q->wake);
	pthread_mutex_unlock(&q->lock);
}

static void cmd_free(struct cmd *c) {
	if (!c)
		return;
	ap_decoder_close(c->dec);
	free(c->path);
	free(c);
}

static void queue_destroy(struct queue *q) {
	struct cmd *c;
	_Atomic int quit = 1;

	while ((c = queue_pop(q, 0, &quit)))
		cmd_free(c);
	pthread_mutex_destroy(&q->lock);
	pthread_cond_destroy(&q->wake);
}

// loader thread
static int overtaken(struct ap_engine *e, const struct cmd *c) {
	if (c->type == CMD_PLAY)
		return atomic_load(&e->want_play) != c->serial;
	return atomic_load(&e->want_next) != c->serial;
}

static void *loader_main(void *arg) {
	struct ap_engine *e = arg;

	while (!atomic_load(&e->quit)) {
		struct cmd *c = queue_pop(&e->loads, -1, &e->quit);
		char err[256] = "";

		if (!c)
			continue;
		if (overtaken(e, c)) {
			cmd_free(c);
			continue;
		}
		c->dec = ap_decoder_open(c->path, err, sizeof(err));
		if (!c->dec) {
			if (!overtaken(e, c))
				e->fn(e->user, AP_EVENT_ERROR, c->serial, err);
			cmd_free(c);
			continue;
		}
		if (c->sec > 0 &&
		    ap_decoder_seek(c->dec, ap_deck_lead_in(c->sec)) < 0) {
			// not seekable: play it from the start instead
			ap_decoder_close(c->dec);
			c->dec = ap_decoder_open(c->path, err, sizeof(err));
			c->sec = 0;
			if (!c->dec) {
				cmd_free(c);
				continue;
			}
		}
		queue_push(&e->cmds, c);
	}
	return NULL;
}

// engine thread
static uint64_t ring_start(struct ap_engine *e) {
	uint64_t r = atomic_load(&e->r);
	uint64_t f = atomic_load(&e->flush_to);

	return r > f ? r : f;
}

static void ticket_finish(struct ap_engine *e, uint64_t ticket) {
	if (ticket > atomic_load(&e->ticket_done))
		atomic_store(&e->ticket_done, ticket);
}

// everything rendered so far is out of date
static void flush_ring(struct ap_engine *e) {
	atomic_store(&e->flush_to, atomic_load(&e->w));
	atomic_fetch_add(&e->flush_gen, 1);
	ap_limiter_reset(&e->limiter);
}

static struct ap_deck *find_deck(struct ap_engine *e, uint64_t serial) {
	for (int i = 0; i < DECKS; i++)
		if (ap_deck_state(e->decks[i]) != AP_DECK_IDLE &&
		    ap_deck_serial(e->decks[i]) == serial)
			return e->decks[i];
	return NULL;
}

// a deck to load into; if all are busy, the oldest leftover has to go
static struct ap_deck *spare_deck(struct ap_engine *e) {
	struct ap_deck *old = NULL;

	for (int i = 0; i < DECKS; i++) {
		struct ap_deck *dk = e->decks[i];

		if (ap_deck_state(dk) == AP_DECK_IDLE)
			return dk;
		if (dk != e->cur && dk != e->next &&
		    (!old || ap_deck_serial(dk) < ap_deck_serial(old)))
			old = dk;
	}
	ap_deck_unload(old);
	return old;
}

static struct wish *find_wish(struct ap_engine *e, uint64_t serial, int make) {
	struct wish *w;

	for (int i = 0; i < 4; i++)
		if (e->wishes[i].serial == serial)
			return &e->wishes[i];
	if (!make)
		return NULL;
	w = &e->wishes[e->wish_at++ & 3];
	memset(w, 0, sizeof(*w));
	w->serial = serial;
	return w;
}

static void publish_length(struct ap_engine *e) {
	if (!e->cur)
		return;
	atomic_store(&e->len, ap_deck_duration(e->cur));
	atomic_store(&e->len_serial, ap_deck_serial(e->cur));
}

static void drop_others(struct ap_engine *e) {
	for (int i = 0; i < DECKS; i++)
		if (e->decks[i] != e->cur && e->decks[i] != e->next)
			ap_deck_unload(e->decks[i]);
}

static void do_play(struct ap_engine *e, struct cmd *c) {
	struct wish *w = find_wish(e, c->serial, 0);
	double sec = c->sec;

	// a new song replaces everything, including what was queued behind
	if (e->next)
		ap_deck_unload(e->next);
	e->next = NULL;
	e->cur = NULL;
	drop_others(e);

	e->cur = spare_deck(e);
	ap_deck_load(e->cur, c->dec, c->serial, sec,
		     w && w->has_fx ? &w->fx : &c->fx);
	c->dec = NULL;
	e->ticket_pending = c->ticket;
	if (w && w->has_seek) {
		ap_deck_seek(e->cur, w->sec);
		e->ticket_pending = w->ticket;
	}
	ap_deck_start(e->cur);
	e->last_serial = c->serial;
	e->ended_due = 0;
	flush_ring(e);
	publish_length(e);
	e->fn(e->user, AP_EVENT_LOADED, c->serial, NULL);
}

static void do_next(struct ap_engine *e, struct cmd *c) {
	struct wish *w = find_wish(e, c->serial, 0);

	if (e->next)
		ap_deck_unload(e->next);
	e->next = NULL;
	e->next = spare_deck(e);
	ap_deck_load(e->next, c->dec, c->serial, 0,
		     w && w->has_fx ? &w->fx : &c->fx);
	c->dec = NULL;
	e->next_tr = c->tr;
}

static void do_seek(struct ap_engine *e, struct cmd *c) {
	struct ap_deck *dk = find_deck(e, c->serial);

	if (!dk) {
		// either still loading, or it ended a moment ago and is gone.
		// only the first can use the wish.
		struct wish *w;

		if (c->serial <= e->last_serial) {
			ticket_finish(e, c->ticket);
			return;
		}
		w = find_wish(e, c->serial, 1);
		w->has_seek = 1;
		w->sec = c->sec;
		w->ticket = c->ticket;
		return;
	}
	// if another song has taken over in the meantime, the caller is about
	// to hear of it; jumping back into the old one would confuse both.
	if (dk == e->next || (e->cur && dk != e->cur) ||
	    ap_deck_seek(dk, c->sec) < 0) {
		ticket_finish(e, c->ticket);
		return;
	}
	e->cur = dk;
	drop_others(e);
	e->ended_due = 0;
	e->ticket_pending = c->ticket;
	flush_ring(e);
}

static void run_cmd(struct ap_engine *e, struct cmd *c) {
	struct ap_deck *dk;

	switch (c->type) {
	case CMD_PLAY:
		if (!overtaken(e, c))
			do_play(e, c);
		break;
	case CMD_NEXT:
		if (!overtaken(e, c))
			do_next(e, c);
		break;
	case CMD_CLEAR_NEXT:
		if (e->next)
			ap_deck_unload(e->next);
		e->next = NULL;
		break;
	case CMD_FX:
		dk = find_deck(e, c->serial);
		if (dk) {
			ap_deck_set_fx(dk, &c->fx);
		} else if (c->serial > e->last_serial) {
			struct wish *w = find_wish(e, c->serial, 1);

			w->has_fx = 1;
			w->fx = c->fx;
		}
		break;
	case CMD_SEEK:
		do_seek(e, c);
		break;
	case CMD_STOP:
		if (e->next)
			ap_deck_unload(e->next);
		e->next = NULL;
		e->cur = NULL;
		drop_others(e);
		e->ended_due = 0;
		flush_ring(e);
		break;
	}
	cmd_free(c);
}

static void promote_next(struct ap_engine *e) {
	e->cur = e->next;
	e->next = NULL;
	ap_deck_start(e->cur);
	e->last_serial = ap_deck_serial(e->cur);
	e->ended_due = 0;
	publish_length(e);
	e->fn(e->user, AP_EVENT_STARTED, e->last_serial, NULL);
}

// is it time for the next song to come in on top of this one?
static void maybe_overlap(struct ap_engine *e) {
	double left, len, dur = ap_deck_duration(e->cur);
	double next_dur = ap_deck_duration(e->next);
	int64_t frames;

	if (e->next_tr.seconds <= 0 || dur <= 0)
		return;
	left = (dur - ap_deck_position(e->cur)) / ap_deck_speed(e->cur);
	len = fmin(e->next_tr.seconds, dur / ap_deck_speed(e->cur) / 2);
	if (next_dur > 0)
		len = fmin(len, next_dur / ap_deck_speed(e->next) / 2);
	if (left > len || left * AP_RATE < 4 * AP_BLOCK)
		return;

	frames = (int64_t)(left * AP_RATE);
	frames -= frames % AP_BLOCK;
	ap_deck_fade(e->cur, 1.0f, 0.0f, frames);
	ap_deck_fade(e->next, 0.0f, 1.0f, frames);
	promote_next(e);
}

static int any_deck_active(struct ap_engine *e) {
	for (int i = 0; i < DECKS; i++) {
		enum ap_deck_state s = ap_deck_state(e->decks[i]);

		if (s == AP_DECK_PLAYING || s == AP_DECK_TAIL)
			return 1;
	}
	return 0;
}

static void add_deck(struct ap_engine *e, struct ap_deck *dk, int off, int *end) {
	*end = ap_deck_render(dk, e->tmp[0], e->tmp[1], off);
	for (int c = 0; c < 2; c++)
		for (int i = 0; i < AP_BLOCK; i++)
			e->mix[c][i] += e->tmp[c][i];
}

static void render_block(struct ap_engine *e) {
	uint64_t w = atomic_load_explicit(&e->w, memory_order_relaxed);
	struct stamp *st = &e->stamps[(w / AP_BLOCK) % STAMPS];
	struct ap_deck *done[2] = { NULL, NULL };
	int end;

	memset(e->mix, 0, sizeof(e->mix));

	if (!e->cur && e->next)
		promote_next(e);
	if (e->cur && e->next)
		maybe_overlap(e);

	if (e->cur) {
		atomic_store_explicit(&st->pos, ap_deck_position(e->cur),
				      memory_order_relaxed);
		atomic_store_explicit(&st->speed, ap_deck_speed(e->cur),
				      memory_order_relaxed);
		atomic_store_explicit(&st->serial, ap_deck_serial(e->cur),
				      memory_order_relaxed);

		done[0] = e->cur;
		add_deck(e, e->cur, 0, &end);
		if (end < AP_BLOCK) {
			// the song ended inside this block: join the next one on
			publish_length(e);
			e->cur = NULL;
			e->ended_due = 1;
			if (e->next) {
				promote_next(e);
				done[1] = e->cur;
				add_deck(e, e->cur, end, &end);
				if (end < AP_BLOCK) {
					e->cur = NULL;
					e->ended_due = 1;
				}
			}
		}
	} else {
		// only a reverb tail is left: hold the position at the end
		atomic_store_explicit(&st->pos, atomic_load(&e->len),
				      memory_order_relaxed);
		atomic_store_explicit(&st->speed, 0.0, memory_order_relaxed);
		atomic_store_explicit(&st->serial, e->last_serial,
				      memory_order_relaxed);
	}

	for (int i = 0; i < DECKS; i++) {
		struct ap_deck *dk = e->decks[i];
		enum ap_deck_state s = ap_deck_state(dk);

		if (dk != done[0] && dk != done[1] &&
		    (s == AP_DECK_PLAYING || s == AP_DECK_TAIL))
			add_deck(e, dk, 0, &end);
	}

	ap_limiter_process(&e->limiter, e->mix[0], e->mix[1], AP_BLOCK);

	for (int i = 0; i < AP_BLOCK; i++) {
		size_t at = ((w + (uint64_t)i) & RING_MASK) * 2;

		e->ring[at] = e->mix[0][i];
		e->ring[at + 1] = e->mix[1][i];
	}
	atomic_store_explicit(&e->w, w + AP_BLOCK, memory_order_release);

	if (e->ticket_pending) {
		ticket_finish(e, e->ticket_pending);
		e->ticket_pending = 0;
	}
	if (e->cur)
		publish_length(e);
}

static void *engine_main(void *arg) {
	struct ap_engine *e = arg;
	int wait = -1;

	while (!atomic_load(&e->quit)) {
		struct cmd *c = queue_pop(&e->cmds, wait, &e->quit);
		uint64_t w, r;
		int busy;

		if (c) {
			run_cmd(e, c);
			wait = 0;
			continue;
		}

		busy = any_deck_active(e) || e->next;
		if (busy)
			e->drain = 2;
		w = atomic_load(&e->w);
		r = ring_start(e);

		if ((busy || e->drain) && w - r < FILL_FRAMES &&
		    w - atomic_load(&e->r) + AP_BLOCK <= RING_FRAMES) {
			render_block(e);
			if (!busy)
				e->drain--;
			wait = 0;
			continue;
		}

		if (!busy && !e->drain && e->ended_due) {
			if (w == r) {
				e->ended_due = 0;
				e->fn(e->user, AP_EVENT_ENDED, e->last_serial, NULL);
			}
			wait = 20;
			continue;
		}
		// the ring is full, or there is nothing to do at all
		wait = (busy || e->drain) && atomic_load(&e->playing) ? 10 : -1;
	}
	return NULL;
}

// output side
int ap_engine_buffered(struct ap_engine *e) {
	return (int)(atomic_load(&e->w) - ring_start(e));
}

void ap_engine_pull(void *engine, float *out, int n) {
	struct ap_engine *e = engine;
	uint64_t r = atomic_load_explicit(&e->r, memory_order_relaxed);
	uint64_t w = atomic_load_explicit(&e->w, memory_order_acquire);
	uint32_t gen = atomic_load(&e->flush_gen);
	uint64_t flush_to = atomic_load(&e->flush_to);
	float target = atomic_load(&e->volume);
	int playing = atomic_load(&e->playing);

	for (int i = 0; i < n; i++) {
		float g, s[2] = { 0.0f, 0.0f };

		if (gen != e->flush_seen) {
			// let go of the old audio gently, then jump over it
			e->flush_gate -= FLUSH_STEP;
			if (e->flush_gate <= 0.0f || e->gate <= 0.0f ||
			    r >= flush_to) {
				e->flush_gate = 0.0f;
				e->flush_seen = gen;
				if (r < flush_to)
					r = flush_to;
			}
		} else if (e->flush_gate < 1.0f) {
			e->flush_gate = fminf(e->flush_gate + FLUSH_STEP, 1.0f);
		}

		if (playing)
			e->gate = fminf(e->gate + GATE_STEP, 1.0f);
		else
			e->gate = fmaxf(e->gate - GATE_STEP, 0.0f);

		if (e->vol != target) {
			e->vol += (target - e->vol) * 0.002f;
			if (fabsf(target - e->vol) < 1e-5f)
				e->vol = target;
		}

		// paused: hold the position by not consuming anything
		if (e->gate > 0.0f && r < w) {
			size_t at = (r & RING_MASK) * 2;

			g = e->gate * e->flush_gate * e->vol;
			s[0] = e->ring[at] * g;
			s[1] = e->ring[at + 1] * g;
			r++;
		}
		out[i * 2] = s[0];
		out[i * 2 + 1] = s[1];
	}
	atomic_store_explicit(&e->r, r, memory_order_release);
}

// caller side
static struct cmd *cmd_new(enum cmd_type type, uint64_t serial) {
	struct cmd *c = calloc(1, sizeof(*c));

	if (!c)
		abort();
	c->type = type;
	c->serial = serial;
	return c;
}

// from here until the ticket is done, the position is `sec` by definition
static uint64_t aim(struct ap_engine *e, uint64_t serial, double sec) {
	atomic_store(&e->aim_pos, sec);
	atomic_store(&e->aim_serial, serial);
	return atomic_fetch_add(&e->ticket_issued, 1) + 1;
}

void ap_engine_play(struct ap_engine *e, uint64_t serial, const char *path,
		    double start, const struct ap_fx *fx) {
	struct cmd *c = cmd_new(CMD_PLAY, serial);

	c->path = strdup(path);
	c->sec = start > 0 ? start : 0;
	c->fx = *fx;
	c->ticket = aim(e, serial, c->sec);
	atomic_store(&e->want_next, 0);
	atomic_store(&e->want_play, serial);
	queue_push(&e->loads, c);
}

void ap_engine_set_next(struct ap_engine *e, uint64_t serial, const char *path,
			const struct ap_fx *fx, const struct ap_transition *tr) {
	struct cmd *c = cmd_new(CMD_NEXT, serial);

	c->path = strdup(path);
	c->fx = *fx;
	c->tr = *tr;
	atomic_store(&e->want_next, serial);
	queue_push(&e->loads, c);
}

void ap_engine_clear_next(struct ap_engine *e) {
	atomic_store(&e->want_next, 0);
	queue_push(&e->cmds, cmd_new(CMD_CLEAR_NEXT, 0));
}

void ap_engine_set_fx(struct ap_engine *e, uint64_t serial,
		      const struct ap_fx *fx) {
	struct cmd *c = cmd_new(CMD_FX, serial);

	c->fx = *fx;
	queue_push(&e->cmds, c);
}

void ap_engine_seek(struct ap_engine *e, uint64_t serial, double sec) {
	struct cmd *c = cmd_new(CMD_SEEK, serial);

	c->sec = sec > 0 ? sec : 0;
	c->ticket = aim(e, serial, c->sec);
	queue_push(&e->cmds, c);
}

void ap_engine_stop(struct ap_engine *e) {
	atomic_store(&e->want_play, 0);
	atomic_store(&e->want_next, 0);
	atomic_store(&e->aim_serial, 0);
	queue_push(&e->cmds, cmd_new(CMD_STOP, 0));
}

void ap_engine_set_playing(struct ap_engine *e, int playing) {
	atomic_store(&e->playing, !!playing);
	queue_kick(&e->cmds);
}

void ap_engine_set_volume(struct ap_engine *e, float gain) {
	atomic_store(&e->volume, fminf(fmaxf(gain, 0.0f), 1.0f));
}

double ap_engine_position(struct ap_engine *e, uint64_t serial) {
	uint64_t r, w;
	struct stamp *st;

	if (atomic_load(&e->ticket_done) < atomic_load(&e->ticket_issued))
		return atomic_load(&e->aim_serial) == serial ?
			atomic_load(&e->aim_pos) : 0.0;

	r = ring_start(e);
	w = atomic_load(&e->w);
	if (r == w && r > 0)
		r--;                // ran dry: the last thing that was heard
	st = &e->stamps[(r / AP_BLOCK) % STAMPS];
	if (atomic_load(&st->serial) != serial)
		return 0.0;
	return atomic_load(&st->pos) + (double)(r % AP_BLOCK) *
		atomic_load(&st->speed) / AP_RATE;
}

double ap_engine_duration(struct ap_engine *e, uint64_t serial) {
	return atomic_load(&e->len_serial) == serial ? atomic_load(&e->len) : 0.0;
}

struct ap_engine *ap_engine_new(ap_event_fn fn, void *user) {
	struct ap_engine *e = calloc(1, sizeof(*e));

	if (!e)
		return NULL;
	av_log_set_level(AV_LOG_QUIET);
	e->fn = fn;
	e->user = user;
	atomic_store(&e->volume, 1.0f);
	e->vol = 1.0f;
	e->flush_gate = 1.0f;
	ap_limiter_reset(&e->limiter);
	for (int i = 0; i < DECKS; i++) {
		e->decks[i] = ap_deck_new();
		if (!e->decks[i])
			abort();
	}
	queue_init(&e->cmds);
	queue_init(&e->loads);
	if (pthread_create(&e->engine_thread, NULL, engine_main, e) ||
	    pthread_create(&e->loader_thread, NULL, loader_main, e))
		abort();
	pthread_setname_np(e->engine_thread, "ap-engine");
	pthread_setname_np(e->loader_thread, "ap-loader");
	return e;
}

void ap_engine_free(struct ap_engine *e) {
	if (!e)
		return;
	atomic_store(&e->quit, 1);
	queue_kick(&e->cmds);
	queue_kick(&e->loads);
	pthread_join(e->loader_thread, NULL);
	pthread_join(e->engine_thread, NULL);
	queue_destroy(&e->cmds);
	queue_destroy(&e->loads);
	for (int i = 0; i < DECKS; i++)
		ap_deck_free(e->decks[i]);
	free(e);
}
