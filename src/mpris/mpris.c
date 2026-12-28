#include "mpris.h"

#include <math.h>
#include <string.h>
#include <unistd.h>

#include <gio/gio.h>

#define PREFIX "org.mpris.MediaPlayer2."
#define PATH "/org/mpris/MediaPlayer2"
#define ROOT_IFACE "org.mpris.MediaPlayer2"
#define PLAYER_IFACE "org.mpris.MediaPlayer2.Player"
#define TRACK_PATH "/io/github/ardatrkmnoglu/ArdoniumPlayer/track/%u"

static const char xml[] =
	"<node>"
	" <interface name='" ROOT_IFACE "'>"
	"  <method name='Raise'/>"
	"  <method name='Quit'/>"
	"  <property name='CanQuit' type='b' access='read'/>"
	"  <property name='CanRaise' type='b' access='read'/>"
	"  <property name='HasTrackList' type='b' access='read'/>"
	"  <property name='Identity' type='s' access='read'/>"
	"  <property name='DesktopEntry' type='s' access='read'/>"
	"  <property name='SupportedUriSchemes' type='as' access='read'/>"
	"  <property name='SupportedMimeTypes' type='as' access='read'/>"
	" </interface>"
	" <interface name='" PLAYER_IFACE "'>"
	"  <method name='Next'/>"
	"  <method name='Previous'/>"
	"  <method name='Pause'/>"
	"  <method name='PlayPause'/>"
	"  <method name='Stop'/>"
	"  <method name='Play'/>"
	"  <method name='Seek'><arg name='Offset' type='x' direction='in'/></method>"
	"  <method name='SetPosition'>"
	"   <arg name='TrackId' type='o' direction='in'/>"
	"   <arg name='Position' type='x' direction='in'/>"
	"  </method>"
	"  <method name='OpenUri'><arg name='Uri' type='s' direction='in'/></method>"
	"  <signal name='Seeked'><arg name='Position' type='x'/></signal>"
	"  <property name='PlaybackStatus' type='s' access='read'/>"
	"  <property name='Rate' type='d' access='readwrite'/>"
	"  <property name='Metadata' type='a{sv}' access='read'/>"
	"  <property name='Volume' type='d' access='readwrite'/>"
	"  <property name='Position' type='x' access='read'>"
	"   <annotation name='org.freedesktop.DBus.Property.EmitsChangedSignal'"
	"               value='false'/>"
	"  </property>"
	"  <property name='MinimumRate' type='d' access='read'/>"
	"  <property name='MaximumRate' type='d' access='read'/>"
	"  <property name='CanGoNext' type='b' access='read'/>"
	"  <property name='CanGoPrevious' type='b' access='read'/>"
	"  <property name='CanPlay' type='b' access='read'/>"
	"  <property name='CanPause' type='b' access='read'/>"
	"  <property name='CanSeek' type='b' access='read'/>"
	"  <property name='CanControl' type='b' access='read'>"
	"   <annotation name='org.freedesktop.DBus.Property.EmitsChangedSignal'"
	"               value='false'/>"
	"  </property>"
	" </interface>"
	"</node>";

static const char *const schemes[] = { "file", NULL };
static const char *const mime_types[] = {
	"audio/mpeg", "audio/mp4", "audio/aac", "audio/flac", "audio/ogg",
	"audio/x-vorbis+ogg", "audio/x-opus+ogg", "audio/x-wav", "audio/vnd.wave",
	NULL
};
static const char *const nothing[] = { NULL };

// properties
static const char *const watched[] = {
	"PlaybackStatus", "Rate", "Metadata", "Volume",
	"CanGoNext", "CanGoPrevious", "CanPlay", "CanPause", "CanSeek",
};

struct ap_mpris {
	struct ap_mpris_ops ops;
	void *user;
	char *name, *identity, *desktop_entry;
	double min_rate, max_rate;

	struct ap_mpris_state state;	// its title is ours and valid UTF-8

	GDBusConnection *bus;		// NULL until there is one
	guint object_ids[2];
	guint name_id;
	guint second_name_id;		// 0 unless the plain name was taken
};

// MPRIS counts in microseconds
static gint64 to_usec(double sec) {
	return (gint64)llrint(sec * G_USEC_PER_SEC);
}

static GVariant *metadata(const struct ap_mpris_state *st) {
	GVariantBuilder b;

	g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
	if (st->title) {
		g_autofree char *id = g_strdup_printf(TRACK_PATH, st->track);

		g_variant_builder_add(&b, "{sv}", "mpris:trackid",
				      g_variant_new_object_path(id));
		g_variant_builder_add(&b, "{sv}", "xesam:title",
				      g_variant_new_string(st->title));
		if (st->length > 0)
			g_variant_builder_add(&b, "{sv}", "mpris:length",
				g_variant_new_int64(to_usec(st->length)));
	}
	return g_variant_builder_end(&b);
}

// One of watched[], as it is in st.
static GVariant *watched_property(const struct ap_mpris_state *st, const char *name) {
	if (!strcmp(name, "PlaybackStatus"))
		return g_variant_new_string(!st->title ? "Stopped" :
					    st->playing ? "Playing" : "Paused");
	if (!strcmp(name, "Rate"))
		return g_variant_new_double(st->rate);
	if (!strcmp(name, "Metadata"))
		return metadata(st);
	if (!strcmp(name, "Volume"))
		return g_variant_new_double(st->volume);
	if (!strcmp(name, "CanGoNext"))
		return g_variant_new_boolean(st->can_next);
	if (!strcmp(name, "CanGoPrevious"))
		return g_variant_new_boolean(st->can_previous);
	if (!strcmp(name, "CanSeek"))
		return g_variant_new_boolean(st->title && st->length > 0);
	if (!strcmp(name, "CanPlay") || !strcmp(name, "CanPause"))
		return g_variant_new_boolean(st->title != NULL);
	return NULL;
}

static GVariant *on_get(GDBusConnection *bus, const char *sender, const char *path,
			const char *iface, const char *name, GError **error,
			gpointer data) {
	struct ap_mpris *m = data;
	GVariant *v = watched_property(&m->state, name);

	(void)bus;
	(void)sender;
	(void)path;
	(void)iface;
	if (v)
		return v;
	if (!strcmp(name, "Position"))
		return g_variant_new_int64(to_usec(m->ops.position(m->user)));
	if (!strcmp(name, "MinimumRate"))
		return g_variant_new_double(m->min_rate);
	if (!strcmp(name, "MaximumRate"))
		return g_variant_new_double(m->max_rate);
	if (!strcmp(name, "CanControl") || !strcmp(name, "CanQuit"))
		return g_variant_new_boolean(TRUE);
	if (!strcmp(name, "CanRaise"))
		return g_variant_new_boolean(m->ops.raise != NULL);
	if (!strcmp(name, "HasTrackList"))
		return g_variant_new_boolean(FALSE);
	if (!strcmp(name, "Identity"))
		return g_variant_new_string(m->identity);
	if (!strcmp(name, "DesktopEntry") && m->desktop_entry)
		return g_variant_new_string(m->desktop_entry);
	if (!strcmp(name, "SupportedUriSchemes"))
		return g_variant_new_strv(m->ops.open ? schemes : nothing, -1);
	if (!strcmp(name, "SupportedMimeTypes"))
		return g_variant_new_strv(m->ops.open ? mime_types : nothing, -1);
	g_set_error(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_PROPERTY,
		    "%s is not available", name);
	return NULL;
}

static gboolean on_set(GDBusConnection *bus, const char *sender, const char *path,
		       const char *iface, const char *name, GVariant *value,
		       GError **error, gpointer data) {
	struct ap_mpris *m = data;
	double x = g_variant_get_double(value);  // both that can be set are doubles

	(void)bus;
	(void)sender;
	(void)path;
	(void)iface;
	if (!isfinite(x)) {
		g_set_error(error, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS,
			    "%s has to be a number", name);
		return FALSE;
	}
	if (!strcmp(name, "Volume"))
		m->ops.set_volume(m->user, CLAMP(x, 0, 1));
	else if (x <= 0)
		m->ops.pause(m->user);  // a speed of 0, says the specification
	else if (m->ops.set_rate)
		m->ops.set_rate(m->user, CLAMP(x, m->min_rate, m->max_rate));
	return TRUE;
}

// methods
static void seek_by(struct ap_mpris *m, gint64 offset) {
	double sec = m->ops.position(m->user) + (double)offset / G_USEC_PER_SEC;

	// past the end means the next song, if there is one
	if (sec > m->state.length && m->state.can_next)
		m->ops.next(m->user);
	else
		m->ops.seek(m->user, CLAMP(sec, 0, m->state.length));
}

static void set_position(struct ap_mpris *m, const char *id, gint64 usec) {
	g_autofree char *now = g_strdup_printf(TRACK_PATH, m->state.track);
	double sec = (double)usec / G_USEC_PER_SEC;

	// meant for a song that has ended in the meantime, or outside of it
	if (strcmp(id, now) || sec < 0 || sec > m->state.length)
		return;
	m->ops.seek(m->user, sec);
}

static void call_player(struct ap_mpris *m, const char *name, GVariant *args) {
	int seekable = m->state.title && m->state.length > 0;

	if (!strcmp(name, "Next")) {
		if (m->state.can_next)
			m->ops.next(m->user);
	} else if (!strcmp(name, "Previous")) {
		if (m->state.can_previous)
			m->ops.previous(m->user);
	} else if (!m->state.title) {
		return;		// the rest needs a song
	} else if (!strcmp(name, "Play")) {
		m->ops.play(m->user);
	} else if (!strcmp(name, "Pause")) {
		m->ops.pause(m->user);
	} else if (!strcmp(name, "PlayPause")) {
		if (m->state.playing)
			m->ops.pause(m->user);
		else
			m->ops.play(m->user);
	} else if (!strcmp(name, "Stop")) {
		m->ops.pause(m->user);
		if (seekable)
			m->ops.seek(m->user, 0);
	} else if (!strcmp(name, "Seek") && seekable) {
		gint64 offset;

		g_variant_get(args, "(x)", &offset);
		seek_by(m, offset);
	} else if (!strcmp(name, "SetPosition") && seekable) {
		const char *id;
		gint64 usec;

		g_variant_get(args, "(&ox)", &id, &usec);
		set_position(m, id, usec);
	}
}

static void on_call(GDBusConnection *bus, const char *sender, const char *path,
		    const char *iface, const char *name, GVariant *args,
		    GDBusMethodInvocation *call, gpointer data) {
	struct ap_mpris *m = data;

	(void)bus;
	(void)sender;
	(void)path;
	(void)iface;
	if (!strcmp(name, "OpenUri")) {
		const char *uri;

		if (!m->ops.open) {
			g_dbus_method_invocation_return_error(call, G_DBUS_ERROR,
				G_DBUS_ERROR_NOT_SUPPORTED,
				"This player takes its songs when it starts");
			return;
		}
		g_variant_get(args, "(&s)", &uri);
		m->ops.open(m->user, uri);
	} else if (!strcmp(name, "Raise")) {
		if (m->ops.raise)
			m->ops.raise(m->user);
	} else if (!strcmp(name, "Quit")) {
		m->ops.quit(m->user);
	} else {
		call_player(m, name, args);
	}
	g_dbus_method_invocation_return_value(call, NULL);
}

static const GDBusInterfaceVTable vtable = {
	.method_call = on_call,
	.get_property = on_get,
	.set_property = on_set,
};

static void on_bus(GDBusConnection *bus, const char *name, gpointer data) {
	struct ap_mpris *m = data;
	g_autoptr(GDBusNodeInfo) node = g_dbus_node_info_new_for_xml(xml, NULL);

	(void)name;

	// the objects have to be there before the name is: the desktop looks at
	// them the moment it sees a new player. GDBus asks for the name after this.

	m->bus = g_object_ref(bus);
	for (int i = 0; i < 2; i++)
		m->object_ids[i] = g_dbus_connection_register_object(bus, PATH,
			node->interfaces[i], &vtable, m, NULL, NULL);
	// the default is to end the program when the bus goes away
	g_dbus_connection_set_exit_on_close(bus, FALSE);
}

static void on_name_lost(GDBusConnection *bus, const char *name, gpointer data) {
	struct ap_mpris *m = data;
	g_autofree char *other = NULL;

	(void)name;
	if (!bus || m->second_name_id)
		return;		// no bus, and so nobody to be seen by

	// another one is already running. the specification has a form of the name
	// for that, and playerctl still finds it under the plain one.
	other = g_strdup_printf(PREFIX "%s.instance%d", m->name, (int)getpid());
	m->second_name_id = g_bus_own_name_on_connection(bus, other,
		G_BUS_NAME_OWNER_FLAGS_DO_NOT_QUEUE, NULL, NULL, NULL, NULL);
}

struct ap_mpris *ap_mpris_new(const struct ap_mpris_info *info,
			      const struct ap_mpris_ops *ops, void *user) {
	struct ap_mpris *m = g_new0(struct ap_mpris, 1);
	g_autofree char *full = g_strconcat(PREFIX, info->name, NULL);

	m->ops = *ops;
	m->user = user;
	m->name = g_strdup(info->name);
	m->identity = g_strdup(info->identity);
	m->desktop_entry = g_strdup(info->desktop_entry);
	m->min_rate = info->min_rate;
	m->max_rate = info->max_rate;
	m->state.rate = 1;
	m->state.volume = 1;
	m->name_id = g_bus_own_name(G_BUS_TYPE_SESSION, full,
		G_BUS_NAME_OWNER_FLAGS_DO_NOT_QUEUE, on_bus, NULL, on_name_lost,
		m, NULL);
	return m;
}

void ap_mpris_free(struct ap_mpris *m) {
	if (!m)
		return;
	g_bus_unown_name(m->name_id);
	if (m->second_name_id)
		g_bus_unown_name(m->second_name_id);
	for (int i = 0; i < 2; i++)
		if (m->object_ids[i])
			g_dbus_connection_unregister_object(m->bus, m->object_ids[i]);
	g_clear_object(&m->bus);
	g_free((char *)m->state.title);
	g_free(m->name);
	g_free(m->identity);
	g_free(m->desktop_entry);
	g_free(m);
}

// telling others
void ap_mpris_update(struct ap_mpris *m, const struct ap_mpris_state *state) {
	struct ap_mpris_state old;
	GVariantBuilder changed;
	int n = 0;

	if (!m)
		return;
	old = m->state;
	m->state = *state;
	// D-Bus cuts the connection over a string that is not UTF-8
	m->state.title = state->title ? g_utf8_make_valid(state->title, -1) : NULL;

	g_variant_builder_init(&changed, G_VARIANT_TYPE_VARDICT);
	for (size_t i = 0; i < G_N_ELEMENTS(watched); i++) {
		g_autoptr(GVariant) was = NULL, is = NULL;

		was = g_variant_ref_sink(watched_property(&old, watched[i]));
		is = g_variant_ref_sink(watched_property(&m->state, watched[i]));
		if (g_variant_equal(was, is))
			continue;
		g_variant_builder_add(&changed, "{sv}", watched[i], is);
		n++;
	}
	g_free((char *)old.title);

	if (n && m->bus)
		g_dbus_connection_emit_signal(m->bus, NULL, PATH,
			"org.freedesktop.DBus.Properties", "PropertiesChanged",
			g_variant_new("(sa{sv}as)", PLAYER_IFACE, &changed, NULL),
			NULL);
	else
		g_variant_builder_clear(&changed);
}

void ap_mpris_seeked(struct ap_mpris *m, double sec) {
	if (m && m->bus)
		g_dbus_connection_emit_signal(m->bus, NULL, PATH, PLAYER_IFACE,
			"Seeked", g_variant_new("(x)", to_usec(sec)), NULL);
}

void ap_mpris_dispatch(struct ap_mpris *m) {
	(void)m;
	while (g_main_context_iteration(NULL, FALSE))
		;
}
