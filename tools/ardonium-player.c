#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

#include "../src/engine/engine.h"
#include "../src/engine/output.h"
#include "../src/library/music_queue.h"
#include "../src/mpris/mpris.h"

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

static struct ap_mpris *mpris;  // media keys, playerctl, the desktop
static double volume = 1;

static int pipefd[2];         // engine events, delivered to the main loop
static int running = 1;
static int status;            // for the shell: 1 if something went wrong
static int line_open;         // the status line is the last thing on the screen
static struct termios saved;
static int raw;

struct note {
	int quit;             // Ctrl+C; the rest is empty then
	enum ap_event ev;
	uint64_t serial;      // 0: not about a song, but about the output
	char msg[200];
};

// runs in an engine thread
static void on_event(void *user, enum ap_event ev, uint64_t track, const char *msg) {
	struct note n = {0};

	(void)user;
	n.ev = ev;
	n.serial = track;

	snprintf(n.msg, sizeof(n.msg), "%s", msg ? msg : "");
	if (write(pipefd[1], &n, sizeof(n)) != sizeof(n))
		perror("Cannot reach the main loop");
}

// runs in the output thread
static void on_output(void *user, int ok, const char *msg) {
	if (!ok)
		on_event(user, AP_EVENT_ERROR, 0, msg);
}

// can interrupt main anywhere, so only calls that are safe in a signal handler
static void on_signal(int sig) {
	struct note n = { .quit = 1 };

	(void)sig;
	if (write(pipefd[1], &n, sizeof(n)) != sizeof(n))
		_exit(1);
}

static void restore_terminal(void) {
	if (raw)
		tcsetattr(STDIN_FILENO, TCSANOW, &saved);
}

// keys arrive at once, without Enter, and are not printed
static void raw_terminal(void) {
	struct termios t;

	if (!isatty(STDIN_FILENO) || tcgetattr(STDIN_FILENO, &saved) < 0)
		return;
	t = saved;
	t.c_lflag &= ~(tcflag_t)(ICANON | ECHO);
	if (tcsetattr(STDIN_FILENO, TCSANOW, &t) < 0)
		return;
	raw = 1;
	atexit(restore_terminal);
}

static void set_playing(int on) {
	playing = on;
	ap_engine_set_playing(engine, on);
}

// play the current song of the queue
static void play(void) {
	const char *path = ap_queue_current(&queue);
	if (!path) return;

	last_serial++;
	serial = last_serial;
	next_serial = 0;
	ended = 0;
	playing = 1;    // on_note tells the engine once the song is loaded
	ap_engine_play(engine, serial, path, 0, &fx);
}

// hand the engine the song after the current one if there is one
static void prep_next(void) {
	const char *path = ap_queue_peek(&queue);

	next_serial = path ? ++last_serial : 0;
	if (path)
		ap_engine_set_next(engine, next_serial, path, &fx, &transition);
}

static void limit_fx(void) {
	fx.speed = fmin(fmax(fx.speed, AP_SPEED_MIN), AP_SPEED_MAX);
	fx.reverb = fmin(fmax(fx.reverb, 0), 1);
	if (tape)
		fx.pitch = 12 * log2(fx.speed);
	fx.pitch = fmin(fmax(fx.pitch, AP_PITCH_MIN), AP_PITCH_MAX);
}

static void apply(void) {
	limit_fx();
	ap_engine_set_fx(engine, serial, &fx);
	if (next_serial)
		ap_engine_set_fx(engine, next_serial, &fx);
}

static void seek(double sec) {
	sec = fmax(sec, 0);
	ap_engine_seek(engine, serial, sec);
	ap_mpris_seeked(mpris, sec);
}

static void key(char c) {
	double pos = ap_engine_position(engine, serial);
	int part;

	switch (c) {
	case ' ':
		set_playing(!playing);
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
	case '0' ... '9':
		part = (c - '0' + 9) % 10;
		seek(ap_engine_duration(engine, serial) * part / 10);
		break;
	}
}

static void show_status(void) {
	int pos = (int)ap_engine_position(engine, serial);
	int len = (int)ap_engine_duration(engine, serial);

	printf("\r\033[K%s %d:%02d / %d:%02d   speed %.2fx   pitch %+.1f%s   reverb %.0f%%",
	       playing ? ">" : "=", pos / 60, pos % 60, len / 60, len % 60,
	       fx.speed, fx.pitch, tape ? " (linked)" : "", fx.reverb * 100);
	fflush(stdout);
	line_open = 1;
}

static void show_title(const char *path) {
	printf("\r\033[K%s\n", path);
	line_open = 0;
}

// mpris helpers
static void mpris_remote_play(void *user) {
	(void)user;
	set_playing(1);
}

static void mpris_remote_pause(void *user) {
	(void)user;
	set_playing(0);
}

static void mpris_remote_next(void *user) {
	(void)user;
	key('l');
}

static void mpris_remote_previous(void *user) {
	(void)user;
	key('h');
}

static void mpris_remote_seek(void *user, double sec) {
	(void)user;
	seek(sec);
}

static double mpris_remote_position(void *user) {
	(void)user;
	return ap_engine_position(engine, serial);
}

static void mpris_remote_set_volume(void *user, double v) {
	(void)user;
	volume = v;
	ap_engine_set_volume(engine, (float)(v * v * v));
}

static void mpris_remote_set_rate(void *user, double rate) {
	(void)user;
	fx.speed = rate;
	apply();
}

static void mpris_remote_quit(void *user) {
	(void)user;
	running = 0;
}

static const struct ap_mpris_ops mpris_ops = {
	.play = mpris_remote_play,
	.pause = mpris_remote_pause,
	.next = mpris_remote_next,
	.previous = mpris_remote_previous,
	.seek = mpris_remote_seek,
	.position = mpris_remote_position,
	.set_volume = mpris_remote_set_volume,
	.set_rate = mpris_remote_set_rate,
	.quit = mpris_remote_quit,
};

static const struct ap_mpris_info mpris_info = {
	.name = "ardonium-player",
	.identity = "Ardonium Audio Player",
	.min_rate = AP_SPEED_MIN,
	.max_rate = AP_SPEED_MAX,
};

// the name of the file without folder and ending
static void title_of(const char *path, char *title, size_t size) {
	const char *slash = strrchr(path, '/');
	char *dot;

	snprintf(title, size, "%s", slash ? slash + 1 : path);
	dot = strrchr(title, '.');
	if (dot && dot != title)
		*dot = '\0';
}

// only sends something when it differs from the last time
static void mpris_update(void) {
	const char *path = ap_queue_current(&queue);
	char title[256] = "";
	struct ap_mpris_state state = {
		.title = path ? title : NULL,
		.track = (unsigned int)serial,
		.length = ap_engine_duration(engine, serial),
		.rate = fx.speed,
		.volume = volume,
		.playing = playing,
		.can_next = ap_queue_peek(&queue) != NULL,
		.can_previous = queue.current > 0,
	};

	if (path)
		title_of(path, title, sizeof(title));
	ap_mpris_update(mpris, &state);
}
// end of mpris helpers

static void failed(const char *what, const char *msg) {
	fprintf(stderr, "\r\033[K%s: %s\n", what, msg);
	line_open = 0;
	status = 1;
}

// songs that cannot be played leave the queue, the one after them moves up
static void on_note(const struct note *n) {
	if (n->quit) {
		running = 0;
		return;
	}
	if (n->serial == 0) {
		failed("Lost the sound server", n->msg);
		running = 0;
		return;
	}

	if (n->serial == serial && n->ev == AP_EVENT_LOADED) {
		ap_engine_set_playing(engine, playing);
		show_title(ap_queue_current(&queue));
		prep_next();
	}
	else if (n->serial == serial && n->ev == AP_EVENT_ENDED) {
		// the next song can still be on its way, from a slow disk
		ended = 1;
	}
	else if (n->serial == serial && n->ev == AP_EVENT_ERROR) {
		int last = !ap_queue_peek(&queue);

		failed(ap_queue_current(&queue), n->msg);
		ap_queue_remove(&queue, queue.current);
		if (last)
			ended = 1;
		else
			play();
	}
	else if (n->serial == next_serial && n->ev == AP_EVENT_STARTED) {
		serial = next_serial;
		ended = 0;
		show_title(ap_queue_next(&queue));
		prep_next();
	}
	else if (n->serial == next_serial && n->ev == AP_EVENT_ERROR) {
		failed(ap_queue_peek(&queue), n->msg);
		ap_queue_remove(&queue, queue.current + 1);
		prep_next();
	}
	// anything else is about a song that has been replaced since

	if (ended && !next_serial)
		running = 0;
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

// the number after an option, anything else ends the program
static double number(const char *arg) {
	char *end;
	double x = strtod(arg, &end);

	if (end == arg || *end) {
		fprintf(stderr, "ardonium-player: \"%s\" is not a number\n", arg);
		exit(2);
	}
	return x;
}

int main(int argc, char **argv) {
	struct ap_output *out;
	struct pollfd fds[2];
	int opt;

	while ((opt = getopt(argc, argv, "s:p:tr:d:x:h")) != -1) {
		switch (opt) {
		case 's':
			fx.speed = number(optarg);
			break;
		case 'p':
			fx.pitch = number(optarg);
			break;
		case 't':
			tape = 1;
			break;
		case 'r':
			fx.reverb = number(optarg);
			break;
		case 'd':
			fx.decay = number(optarg);
			break;
		case 'x':
			transition.seconds = number(optarg);
			break;
		default:
			return usage();
		}
	}
	limit_fx();

	// getopt has moved the files to the end, optind is the first one
	if (optind >= argc)
		return usage();
	ap_queue_init(&queue);
	for (int i = optind; i < argc; i++)
		if (ap_queue_add(&queue, argv[i]) < 0)
			return 1;

	if (pipe(pipefd) < 0)
		return 1;

	engine = ap_engine_new(on_event, NULL);
	out = ap_output_new("Ardonium Audio Player", "io.github.ardatrkmnoglu.ArdoniumPlayer",
			ap_engine_pull, engine, on_output, NULL);

	if (!engine || !out) {
		fprintf(stderr, "Cannot connect to PipeWire\n");
		return 1;
	}

	raw_terminal();
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);

	mpris = ap_mpris_new(&mpris_info, &mpris_ops, NULL);
	play();
	ap_output_set_active(out, 1);

	fds[0].fd = pipefd[0];
	fds[0].events = POLLIN;
	fds[1].fd = STDIN_FILENO;
	fds[1].events = POLLIN;

	while (running) {
		struct note n;
		char c;

		// every 100 ms at the latest, for the status line and the desktop
		if (poll(fds, 2, 100) > 0) {
			if (fds[1].revents) {
				if (read(STDIN_FILENO, &c, 1) == 1)
					key(c);
				else
					fds[1].fd = -1;    // closed
			}
			if (fds[0].revents & POLLIN && read(pipefd[0], &n, sizeof(n)) == sizeof(n))
				on_note(&n);
		}

		ap_mpris_dispatch(mpris);
		mpris_update();
		if (running)
			show_status();
	}
	if (line_open)
		printf("\n");    // leave the status line alone

	ap_mpris_free(mpris);
	ap_output_free(out);
	ap_engine_free(engine);
	ap_queue_clear(&queue);
	return status;
}
