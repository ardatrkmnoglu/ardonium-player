#include "decoder.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avstring.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>

// codecs with inter-frame state (e.g. mp3 bit reservoir, opus, aac overlap)
// need a run-up before the target or the first decoded frames are wrong
#define SEEK_PREROLL 0.25

struct ap_decoder {
	AVFormatContext *fmt;
	AVCodecContext *codec;
	SwrContext *swr;
	AVPacket *pkt;
	AVFrame *frame;
	int stream;

	// format in which the resampler is currently set up for
	int in_rate;
	enum AVSampleFormat in_fmt;
	AVChannelLayout in_layout;
	int mono;

	// resampled audio that has not been handed out yet
	float *buf[2];
	int cap;
	int rd;
	int len;

	double duration;
	double next_time;     // expected time of the next frame, if it has no pts
	double skip_until;    // discard decoded audio before this time, < 0: off
	int drop;             // resampled frames still to discard for that
	int eof;
};

static int buf_reserve(struct ap_decoder *d, int frames) {
	int cap = d->cap ? d->cap : 8192;

	if (frames <= d->cap)
		return 0;
	while (cap < frames)
		cap *= 2;
	for (int c = 0; c < 2; c++) {
		float *p = realloc(d->buf[c], (size_t)cap * sizeof(float));

		if (!p)
			return -1;
		d->buf[c] = p;
	}
	d->cap = cap;
	return 0;
}

static int swr_setup(struct ap_decoder *d, const AVFrame *f) {
	const AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
	const AVChannelLayout mono = AV_CHANNEL_LAYOUT_MONO;
	AVChannelLayout in = { 0 };
	int ret;

	if (d->swr && f->sample_rate == d->in_rate && f->format == d->in_fmt &&
	    f->ch_layout.nb_channels == d->in_layout.nb_channels)
		return 0;

	if (f->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC)
		av_channel_layout_default(&in, f->ch_layout.nb_channels);
	else if (av_channel_layout_copy(&in, &f->ch_layout) < 0)
		return -1;

	// mono is copied to both sides by hand, swr would lower it by 3 dB
	d->mono = in.nb_channels == 1;

	swr_free(&d->swr);
	ret = swr_alloc_set_opts2(&d->swr, d->mono ? &mono : &stereo,
				  AV_SAMPLE_FMT_FLTP, AP_RATE, &in,
				  f->format, f->sample_rate, 0, NULL);
	if (ret >= 0) {
		av_opt_set_int(d->swr, "filter_size", 64, 0);
		ret = swr_init(d->swr);
	}
	if (ret < 0) {
		swr_free(&d->swr);
		av_channel_layout_uninit(&in);
		return -1;
	}

	av_channel_layout_uninit(&d->in_layout);
	d->in_layout = in;
	d->in_rate = f->sample_rate;
	d->in_fmt = f->format;
	return 0;
}

// resample into the empty buffer. in == NULL flushes the resampler.
static int convert(struct ap_decoder *d, const uint8_t **in, int nb) {
	int want, got;

	d->rd = 0;
	d->len = 0;
	if (!d->swr)
		return 0;
	want = swr_get_out_samples(d->swr, nb);
	if (want <= 0)
		return 0;
	if (buf_reserve(d, want) < 0)
		return -1;
	got = swr_convert(d->swr, (uint8_t **)d->buf, d->cap, in, nb);
	if (got < 0)
		return -1;
	if (d->mono)
		memcpy(d->buf[1], d->buf[0], (size_t)got * sizeof(float));
	d->len = got;
	return 0;
}

static double frame_time(const struct ap_decoder *d, const AVFrame *f) {
	const AVStream *st = d->fmt->streams[d->stream];
	int64_t start = st->start_time == AV_NOPTS_VALUE ? 0 : st->start_time;

	if (f->best_effort_timestamp == AV_NOPTS_VALUE)
		return d->next_time;
	return (double)(f->best_effort_timestamp - start) * av_q2d(st->time_base);
}

// the resampler holds back a few frames at first,
// so what has to be dropped can reach into the audio of the next frame.
static void drop_front(struct ap_decoder *d) {
	int k = d->drop < d->len ? d->drop : d->len;

	d->rd = k;
	d->drop -= k;
}

static void take_frame(struct ap_decoder *d, AVFrame *f) {
	double t0, t1;

	if (f->nb_samples <= 0 || f->sample_rate <= 0)
		return;
	t0 = frame_time(d, f);
	t1 = t0 + (double)f->nb_samples / f->sample_rate;
	d->next_time = t1;

	if (d->skip_until >= 0) {
		if (t1 <= d->skip_until)
			return;
		if (t0 < d->skip_until)
			d->drop = (int)lrint((d->skip_until - t0) * AP_RATE);
		d->skip_until = -1;
	}

	if (swr_setup(d, f) < 0 ||
	    convert(d, (const uint8_t **)f->extended_data, f->nb_samples) < 0) {
		d->rd = d->len = 0;
		return;
	}
	drop_front(d);
}

// decode until there is audio in the buffer or the file ends
static void fill(struct ap_decoder *d) {
	int ret;

	while (!d->eof && d->rd >= d->len) {
		ret = avcodec_receive_frame(d->codec, d->frame);
		if (ret == 0) {
			take_frame(d, d->frame);
			av_frame_unref(d->frame);
			continue;
		}
		if (ret == AVERROR_EOF) {
			convert(d, NULL, 0);
			drop_front(d);
			d->eof = 1;
			return;
		}
		ret = av_read_frame(d->fmt, d->pkt);
		if (ret < 0) {
			// end of file
			if (avcodec_send_packet(d->codec, NULL) < 0)
				d->eof = 1;
			continue;
		}
		if (d->pkt->stream_index == d->stream)
			avcodec_send_packet(d->codec, d->pkt);
		av_packet_unref(d->pkt);
	}
}

int ap_decoder_read(struct ap_decoder *d, float *l, float *r, int n) {
	int done = 0;

	while (done < n) {
		int k;

		if (d->rd >= d->len) {
			fill(d);
			if (d->rd >= d->len)
				break;
		}
		k = d->len - d->rd;
		if (k > n - done)
			k = n - done;
		memcpy(l + done, d->buf[0] + d->rd, (size_t)k * sizeof(float));
		memcpy(r + done, d->buf[1] + d->rd, (size_t)k * sizeof(float));
		d->rd += k;
		done += k;
	}
	return done;
}

int ap_decoder_seek(struct ap_decoder *d, double sec) {
	AVStream *st = d->fmt->streams[d->stream];
	int64_t start = st->start_time == AV_NOPTS_VALUE ? 0 : st->start_time;
	double from;
	int64_t ts;

	if (!(sec > 0))
		sec = 0;
	from = sec > SEEK_PREROLL ? sec - SEEK_PREROLL : 0;
	ts = start + (int64_t)(from / av_q2d(st->time_base));

	if (avformat_seek_file(d->fmt, d->stream, INT64_MIN, ts, ts, 0) < 0 &&
	    av_seek_frame(d->fmt, d->stream, ts, AVSEEK_FLAG_BACKWARD) < 0)
		return -1;

	avcodec_flush_buffers(d->codec);
	/* forget the resampler's history as well */
	swr_free(&d->swr);
	d->rd = d->len = 0;
	d->eof = 0;
	d->next_time = from;
	d->skip_until = sec;
	d->drop = 0;
	return 0;
}

double ap_decoder_duration(const struct ap_decoder *d) {
	return d->duration;
}

void ap_decoder_close(struct ap_decoder *d) {
	if (!d)
		return;
	av_channel_layout_uninit(&d->in_layout);
	swr_free(&d->swr);
	av_frame_free(&d->frame);
	av_packet_free(&d->pkt);
	avcodec_free_context(&d->codec);
	avformat_close_input(&d->fmt);
	free(d->buf[0]);
	free(d->buf[1]);
	free(d);
}

static struct ap_decoder *open_fail(struct ap_decoder *d, char *err,
				    size_t errlen, const char *msg, int code) {
	if (err && errlen) {
		char why[AV_ERROR_MAX_STRING_SIZE] = "";

		if (code < 0) {
			av_strerror(code, why, sizeof(why));
			snprintf(err, errlen, "%s", why);
		} else {
			snprintf(err, errlen, "%s", msg);
		}
	}
	ap_decoder_close(d);
	return NULL;
}

struct ap_decoder *ap_decoder_open(const char *path, char *err, size_t errlen) {
	const AVCodec *codec = NULL;
	struct ap_decoder *d;
	AVStream *st;
	char *url;
	int ret;

	d = calloc(1, sizeof(*d));
	if (!d)
		return NULL;
	d->skip_until = -1;

	// "file:" keeps names such as "a:b.mp3" from being read as a protocol
	url = av_asprintf("file:%s", path);
	if (!url)
		return open_fail(d, err, errlen, "Out of memory", 0);
	ret = avformat_open_input(&d->fmt, url, NULL, NULL);
	av_free(url);
	if (ret < 0)
		return open_fail(d, err, errlen, NULL, ret);
	ret = avformat_find_stream_info(d->fmt, NULL);
	if (ret < 0)
		return open_fail(d, err, errlen, NULL, ret);

	d->stream = av_find_best_stream(d->fmt, AVMEDIA_TYPE_AUDIO, -1, -1,
					&codec, 0);
	if (d->stream < 0 || !codec)
		return open_fail(d, err, errlen, "No audio in this file", 0);
	for (unsigned int i = 0; i < d->fmt->nb_streams; i++)
		if ((int)i != d->stream)
			d->fmt->streams[i]->discard = AVDISCARD_ALL;

	st = d->fmt->streams[d->stream];
	d->codec = avcodec_alloc_context3(codec);
	d->pkt = av_packet_alloc();
	d->frame = av_frame_alloc();
	if (!d->codec || !d->pkt || !d->frame)
		return open_fail(d, err, errlen, "Out of memory", 0);
	ret = avcodec_parameters_to_context(d->codec, st->codecpar);
	if (ret < 0)
		return open_fail(d, err, errlen, NULL, ret);
	d->codec->pkt_timebase = st->time_base;
	d->codec->thread_count = 1;
	ret = avcodec_open2(d->codec, codec, NULL);
	if (ret < 0)
		return open_fail(d, err, errlen, NULL, ret);

	if (st->duration > 0)
		d->duration = (double)st->duration * av_q2d(st->time_base);
	else if (d->fmt->duration > 0)
		d->duration = (double)d->fmt->duration / AV_TIME_BASE;

	fill(d);
	if (d->rd >= d->len)
		return open_fail(d, err, errlen, "No playable audio in this file", 0);
	return d;
}
