#include "output.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

#include "decoder.h"

#define STRIDE (2 * sizeof(float))

struct ap_output {
	struct pw_thread_loop *loop;
	struct pw_context *context;
	struct pw_core *core;
	struct pw_stream *stream;
	struct spa_hook core_listener, stream_listener;
	ap_pull_fn pull;
	void *pull_user;
	ap_output_state_fn state;
	void *state_user;
	int lost;
};

static void on_process(void *data) {
	struct ap_output *o = data;
	struct pw_buffer *b = pw_stream_dequeue_buffer(o->stream);
	struct spa_data *d;
	uint32_t frames;

	if (!b)
		return;
	d = &b->buffer->datas[0];
	if (d->data) {
		frames = d->maxsize / STRIDE;
		if (b->requested && b->requested < frames)
			frames = (uint32_t)b->requested;
		o->pull(o->pull_user, d->data, (int)frames);
		d->chunk->offset = 0;
		d->chunk->stride = STRIDE;
		d->chunk->size = frames * STRIDE;
	}
	pw_stream_queue_buffer(o->stream, b);
}

static void lost(struct ap_output *o, const char *msg) {
	if (o->lost)
		return;
	o->lost = 1;
	o->state(o->state_user, 0, msg);
}

static void on_state(void *data, enum pw_stream_state old,
		     enum pw_stream_state now, const char *error) {
	struct ap_output *o = data;

	(void)old;
	if (now == PW_STREAM_STATE_ERROR)
		lost(o, error ? error : "The audio stream failed");
}

static void on_core_error(void *data, uint32_t id, int seq, int res,
			  const char *message) {
	(void)seq;
	// EPIPE on the core itself: the daemon is gone
	if (id == PW_ID_CORE && res == -EPIPE)
		lost(data, message);
}

static const struct pw_stream_events stream_events = {
	PW_VERSION_STREAM_EVENTS,
	.state_changed = on_state,
	.process = on_process,
};

static const struct pw_core_events core_events = {
	PW_VERSION_CORE_EVENTS,
	.error = on_core_error,
};

struct ap_output *ap_output_new(const char *app_name, const char *app_id,
				ap_pull_fn pull, void *pull_user,
				ap_output_state_fn state, void *state_user) {
	uint8_t pod[1024];
	struct spa_pod_builder pb = SPA_POD_BUILDER_INIT(pod, sizeof(pod));
	const struct spa_pod *params[1];
	struct ap_output *o;
	int ret = -1;

	pw_init(NULL, NULL);
	o = calloc(1, sizeof(*o));
	if (!o)
		return NULL;
	o->pull = pull;
	o->pull_user = pull_user;
	o->state = state;
	o->state_user = state_user;

	o->loop = pw_thread_loop_new("ap-output", NULL);
	if (!o->loop)
		goto fail;
	o->context = pw_context_new(pw_thread_loop_get_loop(o->loop), NULL, 0);
	if (!o->context || pw_thread_loop_start(o->loop) < 0)
		goto fail;

	pw_thread_loop_lock(o->loop);
	o->core = pw_context_connect(o->context, NULL, 0);
	if (o->core) {
		pw_core_add_listener(o->core, &o->core_listener, &core_events, o);
		o->stream = pw_stream_new(o->core, app_name,
			pw_properties_new(
				PW_KEY_MEDIA_TYPE, "Audio",
				PW_KEY_MEDIA_CATEGORY, "Playback",
				PW_KEY_MEDIA_ROLE, "Music",
				PW_KEY_APP_NAME, app_name,
				PW_KEY_APP_ID, app_id,
				PW_KEY_APP_ICON_NAME, app_id,
				PW_KEY_NODE_NAME, app_id,
				PW_KEY_NODE_LATENCY, "1024/48000",
				NULL));
	}
	if (o->stream) {
		pw_stream_add_listener(o->stream, &o->stream_listener,
				       &stream_events, o);
		params[0] = spa_format_audio_raw_build(&pb, SPA_PARAM_EnumFormat,
			&SPA_AUDIO_INFO_RAW_INIT(
				.format = SPA_AUDIO_FORMAT_F32,
				.rate = AP_RATE,
				.channels = 2,
				.position = { SPA_AUDIO_CHANNEL_FL,
					      SPA_AUDIO_CHANNEL_FR }));
		ret = pw_stream_connect(o->stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
					PW_STREAM_FLAG_AUTOCONNECT |
					PW_STREAM_FLAG_INACTIVE |
					PW_STREAM_FLAG_MAP_BUFFERS |
					PW_STREAM_FLAG_RT_PROCESS,
					params, 1);
	}
	pw_thread_loop_unlock(o->loop);
	if (ret >= 0)
		return o;
fail:
	ap_output_free(o);
	return NULL;
}

void ap_output_set_active(struct ap_output *o, int active) {
	pw_thread_loop_lock(o->loop);
	pw_stream_set_active(o->stream, active);
	pw_thread_loop_unlock(o->loop);
}

void ap_output_free(struct ap_output *o) {
	if (!o)
		return;
	if (o->loop)
		pw_thread_loop_stop(o->loop);
	if (o->stream) {
		spa_hook_remove(&o->stream_listener);
		pw_stream_destroy(o->stream);
	}
	if (o->core) {
		spa_hook_remove(&o->core_listener);
		pw_core_disconnect(o->core);
	}
	if (o->context)
		pw_context_destroy(o->context);
	if (o->loop)
		pw_thread_loop_destroy(o->loop);
	free(o);
	pw_deinit();
}
