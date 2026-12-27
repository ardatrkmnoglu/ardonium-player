// Encodes a known signal with the ffmpeg program and checks that every format
// decodes to the right length, in the right place, also after a seek.
// Skipped (exit code 77) if ffmpeg is not installed.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "engine/decoder.h"

#define SEC 25
#define LEN (SEC * AP_RATE)
#define WIN 4096
#define LAG 3000
#define SEEK_LAG 600

static float *ref_l, *ref_r;
static int failures;

/* Offset at which got matches the reference best, around frame `at`. */
static int find_lag(const float *ref, const float *got, int at, int range,
		    double *quality)
{
	double best = -2, eg = 0;
	int lag = 0;

	for (int i = 0; i < WIN; i++)
		eg += (double)got[i] * got[i];
	for (int k = -range; k <= range; k++) {
		double s = 0, er = 0;

		if (at + k < 0 || at + k + WIN > LEN)
			continue;
		for (int i = 0; i < WIN; i++) {
			s += (double)got[i] * ref[at + k + i];
			er += (double)ref[at + k + i] * ref[at + k + i];
		}
		s /= sqrt(er * eg) + 1e-9;
		if (s > best) {
			best = s;
			lag = k;
		}
	}
	*quality = best;
	return lag;
}

static void check(const char *dir, const char *file, const char *args, int tol,
		  double max_db)
{
	static float l[LEN * 2], r[LEN * 2];
	char cmd[1024], path[256], err[256] = "";
	struct ap_decoder *d;
	double q, q2 = 1, level = 0, want = 0;
	int n, lag, worst = 0, ok;

	snprintf(path, sizeof(path), "%s/%s", dir, file);
	snprintf(cmd, sizeof(cmd),
		 "ffmpeg -nostdin -v error -y -f f32le -ar %d -ac 2 -i '%s/ref.raw' %s '%s'",
		 AP_RATE, dir, args, path);
	if (system(cmd)) {
		printf("  skip  %s: this ffmpeg cannot encode it\n", file);
		return;
	}
	d = ap_decoder_open(path, err, sizeof(err));
	if (!d) {
		printf("  FAIL  %s: %s\n", file, err);
		failures++;
		return;
	}
	n = ap_decoder_read(d, l, r, LEN * 2);
	lag = find_lag(ref_l, l + 5 * AP_RATE, 5 * AP_RATE, LAG, &q);
	for (int i = 0; i < WIN; i++) {
		level += (double)l[5 * AP_RATE + i] * l[5 * AP_RATE + i];
		want += (double)ref_l[5 * AP_RATE + i] * ref_l[5 * AP_RATE + i];
	}
	level = 10 * log10(level / want);
	for (int i = 0; i < 60; i++) {
		int at = (int)((0.2 + 0.4 * i + (i & 1 ? 0.0137 : 0)) * AP_RATE), k;
		double quality;

		if (ap_decoder_seek(d, (double)at / AP_RATE) < 0 ||
		    ap_decoder_read(d, l, r, WIN) != WIN) {
			worst = 99999;
			break;
		}
		k = find_lag(ref_l, l, at, SEEK_LAG, &quality);
		worst = abs(k) > worst ? abs(k) : worst;
		q2 = fmin(q2, quality);
	}
	ok = abs(n - LEN) <= tol && abs(lag) <= 2 && q > 0.98 && q2 > 0.98 &&
	     worst <= 2 && fabs(level) < max_db;
	failures += !ok;
	printf("  %s  %-22s length %+5d frames, offset %d, after seeks %d, match %.3f/%.3f, level %+.2f dB\n",
	       ok ? "ok  " : "FAIL", file, n - LEN, lag, worst, q, q2, level);
	ap_decoder_close(d);
}

int main(void)
{
	char dir[] = "/tmp/ardonium-formats-XXXXXX", path[128], cmd[128];
	float s = 0, s2 = 0;
	FILE *f;

	if (system("command -v ffmpeg >/dev/null 2>&1")) {
		printf("ffmpeg is not installed\n");
		return 77;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (!mkdtemp(dir))
		return 1;
	ref_l = malloc(LEN * 4);
	ref_r = malloc(LEN * 4);
	srand(3);
	snprintf(path, sizeof(path), "%s/ref.raw", dir);
	f = fopen(path, "wb");
	for (int i = 0; i < LEN; i++) {
		/* low-passed noise: survives lossy codecs, matches nowhere else */
		s += 0.25f * (((float)rand() / (float)RAND_MAX - 0.5f) - s);
		s2 += 0.25f * (s - s2);
		ref_l[i] = ref_r[i] = s2 * 1.6f;
		fwrite(&ref_l[i], 4, 1, f);
		fwrite(&ref_r[i], 4, 1, f);
	}
	fclose(f);

	check(dir, "float.wav", "-c:a pcm_f32le", 0, 0.05);
	check(dir, "cd.wav", "-c:a pcm_s16le -ar 44100", 4, 0.05);
	check(dir, "48k.flac", "-c:a flac", 0, 0.05);
	check(dir, "44k1.flac", "-c:a flac -ar 44100", 4, 0.05);
	check(dir, "96k.flac", "-c:a flac -ar 96000", 4, 0.05);
	/* ffmpeg-made MP3s carry 11 extra samples, its own tools show them too */
	check(dir, "cbr.mp3", "-c:a libmp3lame -b:a 192k -ar 44100", 16, 0.6);
	check(dir, "vbr.mp3", "-c:a libmp3lame -q:a 2 -ar 44100", 16, 0.6);
	/* AAC only stores its length in whole frames */
	check(dir, "aac.m4a", "-c:a aac -b:a 192k -ar 44100", 1200, 0.6);
	check(dir, "vorbis.ogg", "-c:a libvorbis -q:a 6", 1200, 0.6);
	check(dir, "opus.opus", "-c:a libopus -b:a 160k", 1000, 0.6);
	check(dir, "mono.mp3", "-c:a libmp3lame -b:a 128k -af 'pan=mono|c0=c0' -ar 44100", 16, 0.6);
	/* mono must not come out 3 dB quieter, which is what swr does by default */
	check(dir, "mono.flac", "-c:a flac -af 'pan=mono|c0=c0'", 0, 0.05);
	check(dir, "Şarkı: 100% (canlı) #1.flac", "-c:a flac", 0, 0.05);

	snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
	if (system(cmd))
		return 1;
	free(ref_l);
	free(ref_r);
	printf("%s: %d failed\n", failures ? "FAIL" : "PASS", failures);
	return failures != 0;
}
