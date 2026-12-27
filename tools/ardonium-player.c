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
static _Atomic int quit;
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

static void show_status(void) {
	int pos = (int)ap_engine_position(engine, serial);
	int len = (int)ap_engine_duration(engine, serial);

	printf("\r\033[K%s %d:%02d / %d:%02d   speed %.2fx   pitch %+.1f   reverb %.0f%%",
	       playing ? ">" : "=", pos / 60, pos % 60, len / 60, len % 60,
	       fx.speed, fx.pitch, fx.reverb * 100);
	fflush(stdout);
}

int main(int argc, char **argv) {
	struct ap_output *out;
	struct pollfd fds[2];
	int running = 1;
	int status = 0;

	if (argc < 2) {
		fprintf(stderr, "usage: ardonium-player file\n");
		return 2;
	}

	ap_queue_init(&queue);    // initialize the queue
	if (ap_queue_add(&queue, argv[1]) < 0 || pipe(pipefd) < 0)
		return 1;

	if (pipe(pipefd))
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

		if (fds[1].revents & POLLIN) {
			// TODO: the keys
			if (read(STDIN_FILENO, &c, 1) <= 0)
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
