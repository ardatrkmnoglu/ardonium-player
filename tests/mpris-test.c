/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Talks to src/mpris the way playerctl and the desktop do, on a bus of its own.
 * Skipped (exit code 77) if there is no dbus-daemon.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include <gio/gio.h>

#include "mpris/mpris.h"

#define NAME "org.mpris.MediaPlayer2.test-player"
#define PLAYER "org.mpris.MediaPlayer2.Player"
#define WAIT_US (5 * G_USEC_PER_SEC)

static int failures;

#define CHECK(ok, ...) do {						\
	int ok_ = (ok);							\
	printf("  %s  ", ok_ ? "ok  " : "FAIL");			\
	printf(__VA_ARGS__);						\
	printf("\n");							\
	failures += !ok_;						\
} while (0)

/* ---- the player: writes down what it is asked to do -------------------- */

static GString *asked;
static double position = 10;

static void do_play(void *user)
{
	(void)user;
	g_string_append(asked, "play ");
}

static void do_pause(void *user)
{
	(void)user;
	g_string_append(asked, "pause ");
}

static void do_next(void *user)
{
	(void)user;
	g_string_append(asked, "next ");
}

static void do_previous(void *user)
{
	(void)user;
	g_string_append(asked, "previous ");
}

static void do_seek(void *user, double sec)
{
	(void)user;
	g_string_append_printf(asked, "seek:%.1f ", sec);
}

static double get_position(void *user)
{
	(void)user;
	return position;
}

static void do_volume(void *user, double v)
{
	(void)user;
	g_string_append_printf(asked, "volume:%.2f ", v);
}

static void do_rate(void *user, double v)
{
	(void)user;
	g_string_append_printf(asked, "rate:%.2f ", v);
}

static void do_open(void *user, const char *uri)
{
	(void)user;
	g_string_append_printf(asked, "open:%s ", uri);
}

static void do_quit(void *user)
{
	(void)user;
	g_string_append(asked, "quit ");
}

static const struct ap_mpris_ops ops = {
	.play = do_play, .pause = do_pause, .next = do_next,
	.previous = do_previous, .seek = do_seek, .position = get_position,
	.set_volume = do_volume, .set_rate = do_rate, .open = do_open,
	.quit = do_quit,
};

static const struct ap_mpris_info info = {
	.name = "test-player", .identity = "Test", .min_rate = 0.25, .max_rate = 3,
};

/* ---- the desktop: a second connection to the same bus ------------------ */

static GDBusConnection *client;

static void got_reply(GObject *source, GAsyncResult *result, gpointer data)
{
	GVariant **reply = data;
	g_autoptr(GError) err = NULL;

	*reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &err);
	if (!*reply)
		*reply = g_variant_ref_sink(g_variant_new("(s)", err->message));
}

/* The player answers from this same thread, so the loop has to run meanwhile. */
static GVariant *call_name(const char *name, const char *iface, const char *method,
			   GVariant *args)
{
	GVariant *reply = NULL;

	g_dbus_connection_call(client, name, "/org/mpris/MediaPlayer2", iface,
			       method, args, NULL, G_DBUS_CALL_FLAGS_NONE, 5000,
			       NULL, got_reply, &reply);
	while (!reply)
		g_main_context_iteration(NULL, TRUE);
	return reply;
}

/* Calls a method and compares what the player was asked to do. */
static int asks(const char *method, GVariant *args, const char *want)
{
	g_autoptr(GVariant) reply = NULL;

	g_string_truncate(asked, 0);
	reply = call_name(NAME, PLAYER, method, args);
	if (!strcmp(asked->str, want))
		return 1;
	printf("        (%s: asked for \"%s\", expected \"%s\")\n", method,
	       asked->str, want);
	return 0;
}

static GVariant *get(const char *iface, const char *prop)
{
	g_autoptr(GVariant) reply = call_name(NAME,
		"org.freedesktop.DBus.Properties", "Get",
		g_variant_new("(ss)", iface, prop));
	GVariant *v = NULL;

	if (g_variant_is_of_type(reply, G_VARIANT_TYPE("(v)")))
		g_variant_get(reply, "(v)", &v);
	return v;
}

static int is_bool(const char *prop, gboolean want)
{
	g_autoptr(GVariant) v = get(PLAYER, prop);

	return v && g_variant_get_boolean(v) == want;
}

static int status_is(const char *want)
{
	g_autoptr(GVariant) v = get(PLAYER, "PlaybackStatus");

	return v && !strcmp(g_variant_get_string(v, NULL), want);
}

static int set(const char *prop, double x, const char *want)
{
	g_autoptr(GVariant) reply = NULL;

	g_string_truncate(asked, 0);
	reply = call_name(NAME, "org.freedesktop.DBus.Properties", "Set",
			  g_variant_new("(ssv)", PLAYER, prop, g_variant_new_double(x)));
	return !strcmp(asked->str, want);
}

static int signals;
static GVariant *last_changed;
static gint64 last_seeked;

static void on_signal(GDBusConnection *bus, const char *sender, const char *path,
		      const char *iface, const char *name, GVariant *args,
		      gpointer data)
{
	(void)bus;
	(void)sender;
	(void)path;
	(void)iface;
	(void)data;
	if (!strcmp(name, "Seeked")) {
		g_variant_get(args, "(x)", &last_seeked);
		return;
	}
	signals++;
	g_clear_pointer(&last_changed, g_variant_unref);
	last_changed = g_variant_get_child_value(args, 1);
}

/* A round trip: everything sent before it has arrived afterwards. */
static void settle(void)
{
	g_autoptr(GVariant) v = get(PLAYER, "Rate");
}

static int wait_for_name(const char *name)
{
	gint64 until = g_get_monotonic_time() + WAIT_US;

	while (g_get_monotonic_time() < until) {
		g_autoptr(GVariant) reply = NULL;
		gboolean there = FALSE;

		while (g_main_context_iteration(NULL, FALSE))
			;
		reply = g_dbus_connection_call_sync(client, "org.freedesktop.DBus",
			"/org/freedesktop/DBus", "org.freedesktop.DBus",
			"NameHasOwner", g_variant_new("(s)", name), NULL,
			G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL);
		g_variant_get(reply, "(b)", &there);
		if (there)
			return 1;
		g_usleep(1000);
	}
	return 0;
}

/* ---- tests ------------------------------------------------------------- */

static void test_empty(void)
{
	g_autoptr(GVariant) identity = get("org.mpris.MediaPlayer2", "Identity");
	g_autoptr(GVariant) entry = get("org.mpris.MediaPlayer2", "DesktopEntry");

	printf("no song yet\n");
	CHECK(identity && !strcmp(g_variant_get_string(identity, NULL), "Test"),
	      "says who it is");
	CHECK(!entry, "has no desktop file, and says so");
	CHECK(status_is("Stopped") && is_bool("CanPlay", FALSE) &&
	      is_bool("CanSeek", FALSE), "stopped, nothing to play");
	CHECK(asks("PlayPause", NULL, "") && asks("Next", NULL, "") &&
	      asks("Seek", g_variant_new("(x)", G_USEC_PER_SEC), ""),
	      "buttons do nothing");
}

static void test_song(struct ap_mpris *m, struct ap_mpris_state *st)
{
	g_autoptr(GVariant) meta = NULL, pos = NULL;
	const char *title = NULL, *id = NULL;
	gint64 length = 0;

	printf("a song comes on\n");
	st->title = "Şarkı & <1>";
	st->track = 7;
	st->length = 180.5;
	st->playing = 1;
	st->can_next = 1;
	signals = 0;
	ap_mpris_update(m, st);
	settle();
	CHECK(signals == 1, "one message for all of it (%d)", signals);
	CHECK(status_is("Playing") && is_bool("CanPlay", TRUE) &&
	      is_bool("CanGoNext", TRUE) && is_bool("CanGoPrevious", FALSE),
	      "playing, with a song after it and none before");

	meta = get(PLAYER, "Metadata");
	g_variant_lookup(meta, "xesam:title", "&s", &title);
	g_variant_lookup(meta, "mpris:length", "x", &length);
	g_variant_lookup(meta, "mpris:trackid", "&o", &id);
	CHECK(!g_strcmp0(title, "Şarkı & <1>") && length == 180500000 && id,
	      "title and length arrive: %s, %.1f s", title, (double)length / 1e6);
	pos = get(PLAYER, "Position");
	CHECK(pos && g_variant_get_int64(pos) == 10000000, "position in microseconds");

	signals = 0;
	for (int i = 0; i < 100; i++)
		ap_mpris_update(m, st);
	settle();
	CHECK(signals == 0, "silent while nothing changes");

	st->playing = 0;
	ap_mpris_update(m, st);
	settle();
	CHECK(signals == 1 && g_variant_n_children(last_changed) == 1,
	      "a pause mentions only the pause");

	st->title = "bad \xff name";
	ap_mpris_update(m, st);
	settle();
	CHECK(status_is("Paused"), "a file name that is not UTF-8 does no harm");
	st->title = "Song";
	ap_mpris_update(m, st);
}

static GVariant *to(const char *id, double sec)
{
	return g_variant_new("(ox)", id, (gint64)(sec * G_USEC_PER_SEC));
}

static void test_buttons(struct ap_mpris *m, struct ap_mpris_state *st)
{
	const char *song = "/io/github/ardatrkmnoglu/ArdoniumPlayer/track/7";
	const char *old = "/io/github/ardatrkmnoglu/ArdoniumPlayer/track/6";

	printf("buttons\n");
	CHECK(asks("PlayPause", NULL, "play "), "PlayPause while paused plays");
	st->playing = 1;
	ap_mpris_update(m, st);
	CHECK(asks("PlayPause", NULL, "pause "), "and while playing it pauses");
	CHECK(asks("Play", NULL, "play ") && asks("Pause", NULL, "pause ") &&
	      asks("Stop", NULL, "pause seek:0.0 "), "Play, Pause, Stop");
	CHECK(asks("Next", NULL, "next ") && asks("Previous", NULL, ""),
	      "Next goes on, Previous has nowhere to go");
	CHECK(asks("Seek", g_variant_new("(x)", (gint64)5 * G_USEC_PER_SEC),
		   "seek:15.0 ") &&
	      asks("Seek", g_variant_new("(x)", (gint64)-60 * G_USEC_PER_SEC),
		   "seek:0.0 "), "Seek is relative and stops at the start");
	CHECK(asks("Seek", g_variant_new("(x)", (gint64)900 * G_USEC_PER_SEC),
		   "next "), "past the end it is the next song");
	CHECK(asks("SetPosition", to(song, 60), "seek:60.0 "), "SetPosition");
	CHECK(asks("SetPosition", to(old, 60), "") &&
	      asks("SetPosition", to(song, 181), "") &&
	      asks("SetPosition", to(song, -1), ""),
	      "but not for an old song, and not outside of it");
	CHECK(asks("OpenUri", g_variant_new("(s)", "file:///a.mp3"),
		   "open:file:///a.mp3 "), "OpenUri");
	CHECK(set("Volume", 0.5, "volume:0.50 ") && set("Volume", 7, "volume:1.00 "),
	      "volume, at most 1");
	CHECK(set("Rate", 0.85, "rate:0.85 ") && set("Rate", 9, "rate:3.00 ") &&
	      set("Rate", 0, "pause ") && set("Rate", NAN, ""),
	      "speed within its limits, 0 is a pause");
	ap_mpris_seeked(m, 42.5);
	settle();
	CHECK(last_seeked == 42500000, "a jump is announced");
}

/* Another process, because each one has its own connection to the bus. */
static G_NORETURN void second_player(void)
{
	struct ap_mpris *m = ap_mpris_new(&info, &ops, NULL);

	(void)m;
	for (;;)
		g_main_context_iteration(NULL, TRUE);
}

static void test_second(const char *self)
{
	g_autoptr(GSubprocess) other = g_subprocess_new(G_SUBPROCESS_FLAGS_NONE,
							NULL, self, "second", NULL);
	g_autofree char *name = NULL;

	printf("two at once\n");
	name = g_strconcat(NAME ".instance", g_subprocess_get_identifier(other), NULL);
	CHECK(wait_for_name(name), "the second one gets a name of its own");
	CHECK(status_is("Playing"), "and the first one keeps the plain name");
	g_subprocess_force_exit(other);
	g_subprocess_wait(other, NULL, NULL);
}

int main(int argc, char **argv)
{
	g_autoptr(GTestDBus) bus = NULL;
	g_autofree char *daemon = g_find_program_in_path("dbus-daemon");
	struct ap_mpris_state st = { .rate = 1, .volume = 1 };
	struct ap_mpris *m;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc > 1)
		second_player();
	if (!daemon) {
		printf("dbus-daemon is not installed\n");
		return 77;
	}
	bus = g_test_dbus_new(G_TEST_DBUS_NONE);
	g_test_dbus_up(bus);
	client = g_dbus_connection_new_for_address_sync(
		g_test_dbus_get_bus_address(bus),
		G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
		G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL, NULL);
	g_dbus_connection_signal_subscribe(client, NAME, NULL, NULL,
		"/org/mpris/MediaPlayer2", NULL, G_DBUS_SIGNAL_FLAGS_NONE,
		on_signal, NULL, NULL);

	asked = g_string_new(NULL);
	m = ap_mpris_new(&info, &ops, NULL);
	CHECK(wait_for_name(NAME), "the player is on the bus");
	test_empty();
	test_song(m, &st);
	test_buttons(m, &st);
	test_second(argv[0]);
	ap_mpris_free(m);

	g_string_free(asked, TRUE);
	g_clear_pointer(&last_changed, g_variant_unref);
	g_clear_object(&client);
	printf("%s: %d failed\n", failures ? "FAIL" : "PASS", failures);
	return failures != 0;
}
