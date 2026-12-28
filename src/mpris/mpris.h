/* MPRIS functionality
 *
 * Shows a player to the rest of the desktop: the GNOME media controls, media
 * keys, playerctl. They all speak MPRIS, a D-Bus interface that every player
 * offers in the same way: https://specifications.freedesktop.org/mpris-spec/
 *
 * Used by both players. A player hands in its state whenever something may have
 * changed, and gets called back when somebody else presses a button. Everything
 * happens in one thread, the one with the main loop.
 *
 * Without a session bus all of this does nothing.
 */
#ifndef AP_MPRIS_H
#define AP_MPRIS_H

struct ap_mpris;

// what never changes: the strings are copied
struct ap_mpris_info {
	const char *name;               // for playerctl, such as "ardonium-player"
	const char *identity;           // for people, such as "Ardonium Player"
	const char *desktop_entry;      // NULL: there is no .desktop file
	double min_rate, max_rate;      // both 1: the speed cannot be changed
};

struct ap_mpris_state {
	const char *title;      // NULL: no song
	unsigned int track;     // another number for every song that comes on
	double length;          // seconds, 0 while unknown
	double rate;            // speed of the song, 1 = as recorded
	double volume;          // 0..1
	int playing;
	int can_next, can_previous;
};

// what others ask the player to do, those that say so can be NULL
struct ap_mpris_ops {
	void (*play)(void *user);
	void (*pause)(void *user);
	void (*next)(void *user);
	void (*previous)(void *user);
	void (*seek)(void *user, double sec);
	double (*position)(void *user);                 // seconds
	void (*set_volume)(void *user, double volume);
	void (*set_rate)(void *user, double rate);      // NULL: always 1
	void (*open)(void *user, const char *uri);      // NULL: cannot do that
	void (*raise)(void *user);                      // NULL: has no window
	void (*quit)(void *user);
};

struct ap_mpris *ap_mpris_new(const struct ap_mpris_info *info,
			      const struct ap_mpris_ops *ops, void *user);
void ap_mpris_free(struct ap_mpris *m);

// cheap when nothing has changed, so it can be called often
void ap_mpris_update(struct ap_mpris *m, const struct ap_mpris_state *state);

// the position has jumped, it is not needed for the start of a song
void ap_mpris_seeked(struct ap_mpris *m, double sec);

// for a program without a GLib main loop: handles what has arrived, does not wait
void ap_mpris_dispatch(struct ap_mpris *m);

#endif
