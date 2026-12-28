#include <locale.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/poll.h>
#include <termios.h>
#include <unistd.h>

#include "../src/engine/engine.h"
#include "../src/engine/output.h"
#include "../src/library/music_queue.h"

static struct ap_engine *engine;
static struct ap_fx fx = AP_FX_NEUTRAL;
static struct ap_transition transition;
static int tape;              // pitch follows speed, like slowing a record
static int playing = 1;

static struct ap_queue queue;
static uint64_t last_serial;  // they only go up
static uint64_t serial;       // of the current song
static uint64_t next_serial;  // of the one that is ready, 0: none
static int ended;             // the current song is over

static double volume = 1;

static int pipefd[2];         // engine events, delivered to the main loop
static int running = 1;
static struct termios saved;
static int raw;

struct note {
	enum ap_event ev;
	uint64_t serial;
	char msg[200];
};

// runs in an engine thread
static void on_event(void *user, enum ap_event ev, uint64_t serial, const char *msg) {
	struct note n;
	n.ev = ev;
	n.serial = serial;

	snprintf(n.msg, sizeof(n.msg), "%s", msg ? msg : "");
	if (write(pipefd[1], &n, sizeof(n)) != sizeof(n))
		perror("Cannot reach the main loop");
}

// runs in the output thread
static void on_output(void *user, int ok, const char *msg) {
	(void)msg;
	if (!ok)
		on_event(user, AP_EVENT_ERROR, 0, "An error occured on the sound server");
}

// play the current song of the queue
static void play(void) {
	const char *path = ap_queue_current(&queue);
	if (!path) return;

	last_serial++;
	serial = last_serial;
	next_serial = 0;
	ended = 0;
	playing = 1;
	ap_engine_play(engine, serial, path, 0, &fx);
	ap_engine_set_playing(engine, playing);
}

static void apply(void) {
	fx.speed = fmin(fmax(fx.speed, AP_SPEED_MIN), AP_SPEED_MAX);
	fx.reverb = fmin(fmax(fx.reverb, 0), 1);
	if (tape)
		fx.pitch = 12 * log2(fx.speed);
	fx.pitch = fmin(fmax(fx.pitch, AP_PITCH_MIN), AP_PITCH_MAX);
	ap_engine_set_fx(engine, serial, &fx);
	if (next_serial)
		ap_engine_set_fx(engine, next_serial, &fx);
}

static void seek(double sec) {
	sec = fmax(sec, 0);
	ap_engine_seek(engine, serial, sec);
}

static void key(char c) {
	double pos = ap_engine_position(engine, serial);

	switch (c) {
	case ' ':
		playing = !playing;
		ap_engine_set_playing(engine, playing);
		break;
	case 'h':
		if (ap_queue_prev(&queue))
			play();
		break;
	case 'l':
		if (ap_queue_next(&queue))
			play();
		break;
	case 's':
		fx.speed -= 0.01;
		apply();
		break;
	case 'S':
		fx.speed += 0.01;
		apply();
		break;
	case 'p':
		fx.pitch -= 0.5;
		apply();
		break;
	case 'P':
		fx.pitch += 0.5;
		apply();
		break;
	case 'r':
		fx.reverb -= 0.05;
		apply();
		break;
	case 'R':
		fx.reverb += 0.05;
		apply();
		break;
	case 't':
		tape = !tape;
		apply();
		break;
	case 'j':
		seek(pos - 5);
		break;
	case 'k':
		seek(pos + 5);
		break;
	case 'q':
		running = 0;
		break;
	}
}

static void show_status(void) {
	int pos = (int)ap_engine_position(engine, serial);
	int len = (int)ap_engine_duration(engine, serial);

	printf("\r\033[K%s %d:%02d / %d:%02d   speed %.2fx   pitch %+.1f   reverb %.0f%%",
	       playing ? ">" : "=", pos / 60, pos % 60, len / 60, len % 60,
	       fx.speed, fx.pitch, fx.reverb * 100);
	fflush(stdout);
}

static int usage(void) {
	fprintf(stderr,
		"usage: ardonium-player [options] file...\n"
		"  -s N  speed, 1 = as recorded     -r N  reverb, 0..1\n"
		"  -p N  pitch in semitones         -d N  reverb time in seconds\n"
		"  -t    pitch follows speed        -x N  crossfade in seconds\n"
		"keys: space pause, h/l previous/next song, j/k seek, s/S speed,\n"
		"      p/P pitch, r/R reverb, t link pitch to speed, q quit\n");
	return 2;
}

int main(int argc, char **argv) {
	struct ap_output *out;
	struct pollfd fds[2];
	int status = 0;

	if (argc < 2)
		return usage();

	ap_queue_init(&queue);    // initialize the queue
	if (ap_queue_add(&queue, argv[1]) < 0 || pipe(pipefd) < 0)
		return 1;

	engine = ap_engine_new(on_event, NULL);
	out = ap_output_new("Ardonium Audio Player", "io.github.ardatrkmnoglu.ArdoniumPlayer",
			ap_engine_pull, engine, on_output, NULL);

	if (!engine || !out)
		return 1;

	play();
	ap_output_set_active(out, 1);

	fds[0].fd = pipefd[0];
	fds[0].events = POLLIN;
	fds[1].fd = STDIN_FILENO;
	fds[1].events = POLLIN;

	while(running) {
		struct note n;
		char c;

		if (poll(fds, 2, 100) <= 0) {
			show_status();
			continue;
		}

		if (fds[1].revents) {
			if (read(STDIN_FILENO, &c, 1) == 1)
				key(c);
			else
				fds[1].fd = -1;
		}
		if (fds[0].revents & POLLIN && read(pipefd[0], &n, sizeof(n)) == sizeof(n)) {
			switch (n.ev) {
				case AP_EVENT_LOADED:
					printf("\r\033[K%s\n", ap_queue_current(&queue));
					break;
				case AP_EVENT_STARTED:
					break;    // needs a next song, comes with gapless
				case AP_EVENT_ENDED:
					running = 0;
					break;
				case AP_EVENT_ERROR:
					fprintf(stderr, "\r\033[K%s\n", n.msg);
					status = 1;
					running = 0;
					break;
			}
		}

		if (!status)
			show_status();
	}
	if (!status)
		printf("\n");    // leave the status line alone

	// the output pulls from the engine, so it has to go first
	ap_output_free(out);
	ap_engine_free(engine);
	ap_queue_clear(&queue);
	return status;
}
