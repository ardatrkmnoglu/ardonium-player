// Measures what comes out of the engine, without a sound card.
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "engine/deck.h"
#include "engine/decoder.h"
#include "engine/engine.h"
#include "engine/limiter.h"
#include "engine/reverb.h"

static int failures;
static char dir[] = "/tmp/ardonium-test-XXXXXX";

#define CHECK(ok, ...) do {						\
	int ok_ = (ok);							\
	printf("  %s  ", ok_ ? "ok  " : "FAIL");			\
	printf(__VA_ARGS__);						\
	printf("\n");							\
	failures += !ok_;						\
} while (0)

/* ---- test material ---------------------------------------------------- */

struct pcm {
	float *l, *r;
	int n;
};

static struct pcm pcm_new(int n) {
	struct pcm p = { calloc((size_t)n + 1, 4), calloc((size_t)n + 1, 4), n };

	return p;
}

static void pcm_free(struct pcm *p) {
	free(p->l);
	free(p->r);
}

static void put32(FILE *f, uint32_t v) {
	fwrite(&v, 4, 1, f);
}

static void put16(FILE *f, uint16_t v) {
	fwrite(&v, 2, 1, f);
}

/* 32-bit float WAV, so that comparisons can be exact */
static char *write_wav(const char *name, const struct pcm *p, int from, int n) {
	static char paths[16][128];
	static int at;
	char *path = paths[at++ % 16];
	FILE *f;

	snprintf(path, 128, "%s/%s", dir, name);
	f = fopen(path, "wb");
	fwrite("RIFF", 4, 1, f);
	put32(f, 36 + (uint32_t)n * 8);
	fwrite("WAVEfmt ", 8, 1, f);
	put32(f, 16);
	put16(f, 3);
	put16(f, 2);
	put32(f, AP_RATE);
	put32(f, AP_RATE * 8);
	put16(f, 8);
	put16(f, 32);
	fwrite("data", 4, 1, f);
	put32(f, (uint32_t)n * 8);
	for (int i = 0; i < n; i++) {
		fwrite(&p->l[from + i], 4, 1, f);
		fwrite(&p->r[from + i], 4, 1, f);
	}
	fclose(f);
	return path;
}

static struct pcm sine(double hz, double sec, double amp) {
	struct pcm p = pcm_new((int)(sec * AP_RATE));

	for (int i = 0; i < p.n; i++)
		p.l[i] = p.r[i] = (float)(amp * sin(2 * M_PI * hz * i / AP_RATE));
	return p;
}

static float rnd(void) {
	return (float)rand() / (float)RAND_MAX * 2.0f - 1.0f;
}

static struct pcm noise(double sec, float amp) {
	struct pcm p = pcm_new((int)(sec * AP_RATE));

	for (int i = 0; i < p.n; i++) {
		p.l[i] = rnd() * amp;
		p.r[i] = rnd() * amp;
	}
	return p;
}

/* ---- running the engine ------------------------------------------------ */

static _Atomic int loaded, started, ended, errors;

static void on_event(void *user, enum ap_event ev, uint64_t serial, const char *msg) {
	(void)user;
	(void)serial;
	(void)msg;
	switch (ev) {
	case AP_EVENT_LOADED:
		atomic_fetch_add(&loaded, 1);
		break;
	case AP_EVENT_STARTED:
		atomic_fetch_add(&started, 1);
		break;
	case AP_EVENT_ENDED:
		atomic_fetch_add(&ended, 1);
		break;
	case AP_EVENT_ERROR:
		atomic_fetch_add(&errors, 1);
		break;
	}
}

static struct ap_engine *engine(void) {
	struct ap_engine *e = ap_engine_new(on_event, NULL);

	loaded = started = ended = errors = 0;
	ap_engine_set_playing(e, 1);
	return e;
}

static int wait_for(_Atomic int *what, int n) {
	for (int i = 0; i < 5000; i++) {
		if (atomic_load(what) >= n)
			return 1;
		usleep(1000);
	}
	return 0;
}

static void pull_exact(struct ap_engine *e, struct pcm *out, int at, int n) {
	float buf[128 * 2];

	while (n > 0) {
		int k = n < 128 ? n : 128;

		for (int i = 0; ap_engine_buffered(e) < k && i < 3000; i++)
			usleep(200);
		ap_engine_pull(e, buf, k);
		for (int i = 0; i < k; i++) {
			out->l[at + i] = buf[i * 2];
			out->r[at + i] = buf[i * 2 + 1];
		}
		at += k;
		n -= k;
	}
}

/* Plays until the engine says the music is over. */
static struct pcm run_to_end(struct ap_engine *e, double max_sec) {
	struct pcm out = pcm_new((int)(max_sec * AP_RATE));
	int at = 0, idle = 0;

	while (at + 128 <= out.n && !atomic_load(&ended) && idle < 20000) {
		if (ap_engine_buffered(e) >= 128) {
			pull_exact(e, &out, at, 128);
			at += 128;
			idle = 0;
		} else {
			usleep(100);
			if (idle++ > 200 && ap_engine_buffered(e)) {
				int k = ap_engine_buffered(e);

				pull_exact(e, &out, at, k < 128 ? k : 128);
				at += k < 128 ? k : 128;
			}
		}
	}
	out.n = at;
	return out;
}

static double rms(const float *x, int n) {
	double s = 0;

	for (int i = 0; i < n; i++)
		s += (double)x[i] * x[i];
	return sqrt(s / n);
}

static double db(double x) {
	return 20 * log10(x > 1e-12 ? x : 1e-12);
}

/* Frequency of a clean tone, from its phase advance between two windows. */
static double tone_hz(const float *x, int n, double guess) {
	double best = 0, hz = guess;

	for (int pass = 0; pass < 4; pass++) {
		double span = guess * 0.06 / pow(12, pass), at = hz;

		best = 0;
		for (int k = -24; k <= 24; k++) {
			double f = at + span * k / 24, re = 0, im = 0, p;

			for (int i = 0; i < n; i++) {
				double w = 0.5 - 0.5 * cos(2 * M_PI * i / n);
				double ph = 2 * M_PI * f * i / AP_RATE;

				re += w * x[i] * cos(ph);
				im += w * x[i] * sin(ph);
			}
			p = re * re + im * im;
			if (p > best) {
				best = p;
				hz = f;
			}
		}
	}
	return hz;
}

static int first_loud(const struct pcm *p, float level) {
	for (int i = 0; i < p->n; i++)
		if (fabsf(p->l[i]) > level)
			return i;
	return -1;
}

static int last_loud(const struct pcm *p, float level) {
	for (int i = p->n - 1; i >= 0; i--)
		if (fabsf(p->l[i]) > level)
			return i;
	return -1;
}

/* ---- tests ------------------------------------------------------------- */

static const struct ap_fx neutral = AP_FX_NEUTRAL;
static const struct ap_transition gapless = { 0 };

static void test_passthrough(void) {
	struct pcm in = noise(3, 0.99f), out;
	struct ap_engine *e = engine();
	char *path = write_wav("noise.wav", &in, 0, in.n);
	int bad = 0;

	printf("untouched playback\n");
	ap_engine_play(e, 1, path, 0, &neutral);
	wait_for(&loaded, 1);
	out = run_to_end(e, 5);
	/* the first 10 ms are the fade-in of pressing play */
	for (int i = 600; i < in.n; i++)
		bad += in.l[i] != out.l[i + AP_LIMITER_DELAY] ||
		       in.r[i] != out.r[i + AP_LIMITER_DELAY];
	CHECK(bad == 0, "bit-exact at normal speed (%d samples differ)", bad);
	CHECK(atomic_load(&ended) == 1, "reports the end once");
	ap_engine_free(e);
	pcm_free(&in);
	pcm_free(&out);
}

static void test_speed_pitch(void) {
	static const struct { double speed, semi; } c[] = {
		{ 0.5, 0 }, { 0.85, 0 }, { 1.25, 0 }, { 2.0, 0 },
		{ 1.0, 7 }, { 1.0, -12 }, { 0.8, 3 }, { 1.5, -5 },
		{ 0.85, -2.8137 },	// the tape effect: both by the same ratio
	};
	struct pcm in = sine(440, 6, 0.5);
	char *path = write_wav("a440.wav", &in, 0, in.n);

	printf("speed and pitch are independent\n");
	for (size_t i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
		struct ap_fx fx = neutral;
		struct ap_engine *e = engine();
		double want_hz = 440 * pow(2, c[i].semi / 12);
		double want_s = 6 / c[i].speed, hz, len, cents, level;
		struct pcm out;

		fx.speed = c[i].speed;
		fx.pitch = c[i].semi;
		ap_engine_play(e, 1, path, 0, &fx);
		wait_for(&loaded, 1);
		out = run_to_end(e, 14);
		len = (double)(last_loud(&out, 0.05f) - first_loud(&out, 0.05f)) / AP_RATE;
		hz = tone_hz(out.l + out.n / 3, 24000, want_hz);
		cents = 1200 * log2(hz / want_hz);
		level = db(rms(out.l + out.n / 3, 24000) / (0.5 / M_SQRT2));
		CHECK(fabs(cents) < 3 && fabs(len - want_s) < 0.03 && fabs(level) < 1,
		      "x%.2f %+6.2f st: %8.2f Hz (%+.2f cents), %.3f s (want %.3f), level %+.2f dB",
		      c[i].speed, c[i].semi, hz, cents, len, want_s, level);
		ap_engine_free(e);
		pcm_free(&out);
	}
	pcm_free(&in);
}

/* Changing the speed while playing must not click or drop out. */
static void test_engage(void) {
	struct pcm in = sine(440, 8, 0.5);
	char *path = write_wav("engage.wav", &in, 0, in.n);
	struct ap_engine *e = engine();
	struct ap_fx fx = neutral;
	struct pcm out = pcm_new(5 * AP_RATE);
	double worst = 0, low = 1, high = 0, limit = 0.5 * 2 * M_PI * 440 / AP_RATE;

	printf("moving the sliders while playing\n");
	ap_engine_play(e, 1, path, 0, &neutral);
	wait_for(&loaded, 1);
	pull_exact(e, &out, 0, AP_RATE);
	for (int i = 0; i < 40; i++) {
		fx.speed = 1.0 - 0.01 * i;
		ap_engine_set_fx(e, 1, &fx);
		pull_exact(e, &out, AP_RATE + i * 2400, 2400);
	}
	pull_exact(e, &out, 3 * AP_RATE, 2 * AP_RATE);
	for (int i = 2000; i < out.n; i++)
		worst = fmax(worst, fabs(out.l[i] - out.l[i - 1]));
	for (int i = 2000; i + 1200 < out.n; i += 300) {
		double v = rms(out.l + i, 1200) / (0.5 / M_SQRT2);

		low = fmin(low, v);
		high = fmax(high, v);
	}
	CHECK(worst < limit * 1.35, "no clicks: largest step is %.2fx a clean sine's",
	      worst / limit);
	CHECK(low > 0.8 && high < 1.2, "no drop-outs: level stays within %+.1f..%+.1f dB",
	      db(low), db(high));
	ap_engine_free(e);
	pcm_free(&in);
	pcm_free(&out);
}

static void test_gapless(void) {
	struct pcm in = sine(331, 4, 0.7), out;
	int cut = 2 * AP_RATE + 77, bad = 0;
	char *a = write_wav("join-a.wav", &in, 0, cut);
	char *b = write_wav("join-b.wav", &in, cut, in.n - cut);
	struct ap_engine *e = engine();

	printf("two halves of one recording, played as two songs\n");
	ap_engine_play(e, 1, a, 0, &neutral);
	ap_engine_set_next(e, 2, b, &neutral, &gapless);
	wait_for(&loaded, 1);
	usleep(100000);
	out = run_to_end(e, 6);
	for (int i = 600; i < in.n; i++)
		bad += in.l[i] != out.l[i + AP_LIMITER_DELAY];
	CHECK(bad == 0 && atomic_load(&started) == 1,
	      "joined without a gap (%d samples differ)", bad);
	ap_engine_free(e);
	pcm_free(&in);
	pcm_free(&out);
}

static void test_crossfade(void) {
	struct pcm a = noise(6, 0.4f), b = noise(6, 0.4f), out;
	struct ap_transition tr = { 2.0 };
	struct ap_engine *e = engine();
	double low = 1e9, high = 0, ref = rms(a.l, a.n), len;

	printf("crossfade\n");
	ap_engine_play(e, 1, write_wav("xa.wav", &a, 0, a.n), 0, &neutral);
	ap_engine_set_next(e, 2, write_wav("xb.wav", &b, 0, b.n), &neutral, &tr);
	wait_for(&loaded, 1);
	usleep(100000);
	out = run_to_end(e, 14);
	len = (double)(last_loud(&out, 0.05f) - first_loud(&out, 0.05f)) / AP_RATE;
	for (int i = 4800; i < 9.8 * AP_RATE; i += 4800) {
		double v = rms(out.l + i, 4800) / ref;

		low = fmin(low, v);
		high = fmax(high, v);
	}
	CHECK(fabs(len - 10) < 0.02, "6 s + 6 s with a 2 s overlap plays for %.3f s", len);
	CHECK(db(low) > -0.6 && db(high) < 0.6, "level stays even: %+.2f..%+.2f dB",
	      db(low), db(high));
	ap_engine_free(e);
	pcm_free(&a);
	pcm_free(&b);
	pcm_free(&out);
}

static void test_seek(void) {
	struct pcm in = pcm_new(20 * AP_RATE), out = pcm_new(4800);
	struct ap_engine *e = engine();
	double worst = 0, worst_pos = 0;
	char *path;

	printf("seeking\n");
	/* a slow ramp: every value says where in the song it is */
	for (int i = 0; i < in.n; i++)
		in.l[i] = in.r[i] = (float)i / (float)in.n;
	path = write_wav("ramp.wav", &in, 0, in.n);
	ap_engine_play(e, 1, path, 0, &neutral);
	wait_for(&loaded, 1);
	pull_exact(e, &out, 0, 4800);
	for (int i = 0; i < 30; i++) {
		double want = 0.3 + 19.0 * (rand() % 1000) / 1000.0, got, pos;

		ap_engine_seek(e, 1, want);
		pos = ap_engine_position(e, 1);
		worst_pos = fmax(worst_pos, fabs(pos - want));
		usleep(20000);
		pull_exact(e, &out, 0, 2400);
		got = (double)out.l[2399] * 20.0;
		/* 5 ms fade of the old audio, then the limiter's delay */
		want += (2400.0 - 240 - AP_LIMITER_DELAY) / AP_RATE;
		worst = fmax(worst, fabs(got - want));
		pos = ap_engine_position(e, 1);
		worst_pos = fmax(worst_pos, fabs(pos - want));
	}
	CHECK(worst < 0.0005, "lands within %.3f ms", worst * 1000);
	CHECK(worst_pos < 0.012, "position shown is right within %.1f ms",
	      worst_pos * 1000);
	ap_engine_free(e);
	pcm_free(&in);
	pcm_free(&out);
}

/* The position has to follow the music through speed changes too. */
static void test_position_drift(void) {
	struct pcm in = pcm_new(60 * AP_RATE), out = pcm_new(40 * AP_RATE);
	struct ap_engine *e = engine();
	struct ap_fx fx = neutral;
	double err = 0, pos_at = 0;
	int at = 0, click;
	char *path;

	/* a click every second, to compare against the reported position */
	for (int s = 0; s < 60; s++)
		for (int i = 0; i < 400; i++)
			in.l[s * AP_RATE + i] = in.r[s * AP_RATE + i] =
				(float)(0.9 * sin(i * 0.35) * exp(-i / 60.0));
	path = write_wav("clicks.wav", &in, 0, in.n);
	ap_engine_play(e, 1, path, 0, &neutral);
	wait_for(&loaded, 1);
	for (int i = 0; i < 200; i++) {
		fx.speed = 0.5 + (rand() % 150) / 100.0;
		fx.pitch = (rand() % 240) / 10.0 - 12;
		ap_engine_set_fx(e, 1, &fx);
		pull_exact(e, &out, at, 4800);
		at += 4800;
	}
	fx = neutral;
	ap_engine_set_fx(e, 1, &fx);
	pull_exact(e, &out, at, 24000);
	at += 24000;
	pos_at = ap_engine_position(e, 1);
	pull_exact(e, &out, at, 2 * AP_RATE);
	click = -1;
	for (int i = at; i < at + 2 * AP_RATE; i++)
		if (fabsf(out.l[i]) > 0.3f) {
			click = i;
			break;
		}
	if (click >= 0) {
		double heard = pos_at + (double)(click - at) / AP_RATE;

		err = heard - round(heard);
	}
	CHECK(click >= 0 && fabs(err) < 0.06,
	      "after 200 random speed changes the position is off by %.0f ms",
	      err * 1000);
	ap_engine_free(e);
	pcm_free(&in);
	pcm_free(&out);
}

/* Octave band around hz: reverb times are quoted for the middle of the range. */
static void band(float *x, int n, double hz) {
	double w = 2 * M_PI * hz / AP_RATE, al = sin(w) / (2 * M_SQRT2 / 2);
	double b = al / (1 + al), a1 = -2 * cos(w) / (1 + al), a2 = (1 - al) / (1 + al);

	for (int pass = 0; pass < 2; pass++) {
		double x1 = 0, x2 = 0, y1 = 0, y2 = 0;

		for (int i = 0; i < n; i++) {
			double y = b * x[i] - b * x2 - a1 * y1 - a2 * y2;

			x2 = x1;
			x1 = x[i];
			y2 = y1;
			y1 = y;
			x[i] = (float)y;
		}
	}
}

static void test_reverb(void) {
	static const double decays[] = { 1.0, 2.5, 6.0 };
	enum { N = 12 * AP_RATE };
	float *l = calloc(N, 4), *r = calloc(N, 4);

	printf("reverb\n");
	for (size_t k = 0; k < 3; k++) {
		struct ap_reverb *rv = ap_reverb_new();
		double want = decays[k], sum = 0, d5 = 0, d35 = 0, rt;

		memset(l, 0, N * 4);
		memset(r, 0, N * 4);
		l[0] = r[0] = 1;
		ap_reverb_set(rv, 1, want, 0, 1);
		for (int i = 0; i < N; i += AP_BLOCK)
			ap_reverb_process(rv, l + i, r + i, AP_BLOCK);
		/* Schroeder: integrate the energy backwards, time -5 to -35 dB */
		l[0] = r[0] = 0;
		band(l, N, 1000);
		for (int i = N - 1; i >= 0; i--)
			sum += (double)l[i] * l[i];
		{
			double left = sum;

			for (int i = 0; i < N; i++) {
				double lev = 10 * log10(left / sum);

				if (!d5 && lev < -5)
					d5 = i;
				if (!d35 && lev < -35) {
					d35 = i;
					break;
				}
				left -= (double)l[i] * l[i];
			}
		}
		rt = (d35 - d5) / AP_RATE * 2;
		CHECK(fabs(rt / want - 1) < 0.08, "decay set to %.1f s measures %.2f s",
		      want, rt);
		ap_reverb_free(rv);
	}
	for (int k = 0; k <= 4; k++) {
		struct ap_reverb *rv = ap_reverb_new();
		double level, amount = k / 4.0;

		for (int i = 0; i < N; i++) {
			l[i] = rnd() * 0.3f;
			r[i] = rnd() * 0.3f;
		}
		level = rms(l + 6 * AP_RATE, AP_RATE);
		ap_reverb_set(rv, amount, 3.5, 0.4, 1);
		for (int i = 0; i < N; i += AP_BLOCK)
			ap_reverb_process(rv, l + i, r + i, AP_BLOCK);
		level = db(rms(l + 6 * AP_RATE, AP_RATE) / level);
		CHECK(fabs(level) < 4, "amount %3.0f%%: loudness %+.1f dB", amount * 100,
		      level);
		ap_reverb_free(rv);
	}
	free(l);
	free(r);
}

static void test_reverb_tail(void) {
	struct pcm in = noise(1, 0.5f), out;
	struct ap_engine *e = engine();
	struct ap_fx fx = neutral;
	int last;

	fx.reverb = 0.6;
	fx.decay = 2;
	ap_engine_play(e, 1, write_wav("burst.wav", &in, 0, in.n), 0, &fx);
	wait_for(&loaded, 1);
	out = run_to_end(e, 10);
	last = last_loud(&out, 1e-4f);
	CHECK(last > 2.2 * AP_RATE && atomic_load(&ended) == 1,
	      "rings out after the last song (%.2f s), then stops",
	      (double)last / AP_RATE - 1);
	ap_engine_free(e);
	pcm_free(&in);
	pcm_free(&out);
}

static void test_limiter(void) {
	struct ap_limiter lm;
	struct pcm p = noise(2, 1.0f), q = noise(2, 1.0f);
	float peak = 0;
	int bad = 0;

	printf("limiter\n");
	ap_limiter_reset(&lm);
	for (int i = 0; i < p.n; i++) {
		p.l[i] *= i % 9000 < 40 ? 4.0f : 0.9f;
		q.l[i] = p.l[i] = p.l[i];
	}
	ap_limiter_process(&lm, p.l, p.r, p.n);
	for (int i = 0; i < p.n; i++)
		peak = fmaxf(peak, fmaxf(fabsf(p.l[i]), fabsf(p.r[i])));
	CHECK(peak <= 1.0f, "peaks of 4.0 come out at %.4f", (double)peak);

	ap_limiter_reset(&lm);
	for (int i = 0; i < p.n; i++)
		p.l[i] = q.l[i] = q.r[i];
	memcpy(p.r, q.r, (size_t)p.n * 4);
	ap_limiter_process(&lm, p.l, p.r, p.n);
	for (int i = AP_LIMITER_DELAY; i < p.n; i++)
		bad += p.l[i] != q.l[i - AP_LIMITER_DELAY];
	CHECK(bad == 0, "audio that fits is not touched");
	pcm_free(&p);
	pcm_free(&q);
}

static void test_errors(void) {
	struct ap_engine *e = engine();
	char path[160];
	FILE *f;

	printf("broken files\n");
	snprintf(path, sizeof(path), "%s/garbage.mp3", dir);
	f = fopen(path, "wb");
	for (int i = 0; i < 5000; i++)
		fputc(rand(), f);
	fclose(f);
	ap_engine_play(e, 1, "/nonexistent.flac", 0, &neutral);
	CHECK(wait_for(&errors, 1), "missing file is reported");
	ap_engine_play(e, 2, path, 0, &neutral);
	CHECK(wait_for(&errors, 2), "garbage is reported");
	ap_engine_free(e);
}

/* Random orders from one thread while another one pulls audio. */
static void test_stress(int rounds) {
	struct pcm in = noise(3, 0.5f), out = pcm_new(4096);
	struct ap_engine *e = engine();
	uint64_t serial = 1;
	char *paths[3];
	int bad = 0;

	printf("random use\n");
	paths[0] = write_wav("s0.wav", &in, 0, in.n);
	paths[1] = write_wav("s1.wav", &in, 0, 900);
	paths[2] = write_wav("s2.wav", &in, 0, in.n / 2);
	for (int i = 0; i < rounds; i++) {
		struct ap_fx fx = {
			rand() % 3 ? 1.0 : 0.25 + (rand() % 275) / 100.0,
			rand() % 3 ? 0.0 : (rand() % 24) - 12.0,
			rand() % 2 ? 0.0 : (rand() % 100) / 100.0, 2.0, 0.5,
		};
		struct ap_transition tr = { rand() % 3 };

		switch (rand() % 9) {
		case 0:
			ap_engine_play(e, ++serial, paths[rand() % 3],
				       (rand() % 30) / 10.0, &fx);
			break;
		case 1:
		case 2:
			ap_engine_set_next(e, ++serial, paths[rand() % 3], &fx, &tr);
			break;
		case 3:
			ap_engine_clear_next(e);
			break;
		case 4:
		case 5:
			ap_engine_set_fx(e, serial - (uint64_t)(rand() % 2), &fx);
			break;
		case 6:
			ap_engine_seek(e, serial - (uint64_t)(rand() % 2),
				       (rand() % 40) / 10.0);
			break;
		case 7:
			ap_engine_set_playing(e, rand() % 4 != 0);
			break;
		case 8:
			if (rand() % 6 == 0)
				ap_engine_stop(e);
			break;
		}
		for (int k = rand() % 8; k > 0; k--) {
			float buf[2048];

			ap_engine_pull(e, buf, 1024);
			for (int s = 0; s < 2048; s++)
				bad += !(fabsf(buf[s]) <= 1.0f);
			usleep((useconds_t)(rand() % 1500));
		}
		ap_engine_position(e, serial);
	}
	/* after all that it still has to play a song */
	ap_engine_set_playing(e, 1);
	atomic_store(&loaded, 0);
	atomic_store(&ended, 0);
	ap_engine_play(e, ++serial, paths[0], 0, &neutral);
	wait_for(&loaded, 1);
	{
		struct pcm rest = run_to_end(e, 5);

		CHECK(rms(rest.l + 24000, 48000) > 0.2 && atomic_load(&ended) == 1,
		      "still plays correctly after %d random commands", rounds);
		pcm_free(&rest);
	}
	CHECK(bad == 0, "every sample stayed within range");
	ap_engine_free(e);
	pcm_free(&in);
	pcm_free(&out);
}

int main(int argc, char **argv) {
	int rounds = argc > 1 ? atoi(argv[1]) : 1500;

	setvbuf(stdout, NULL, _IOLBF, 0);
	srand(7);
	if (!mkdtemp(dir))
		return 1;
	if (argc <= 1) {
		test_passthrough();
		test_limiter();
		test_reverb();
		test_reverb_tail();
		test_speed_pitch();
		test_engage();
		test_gapless();
		test_crossfade();
		test_seek();
		test_position_drift();
		test_errors();
	}
	test_stress(rounds);
	{
		char cmd[64];

		snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
		if (system(cmd))
			return 1;
	}
	printf("%s: %d failed\n", failures ? "FAIL" : "PASS", failures);
	return failures != 0;
}
