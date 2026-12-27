#ifndef AP_DECODER_H
#define AP_DECODER_H

#include <stdlib.h>

// everything after the decoder runs at this rate (in stereo float)
#define AP_RATE 48000

struct ap_decoder;

struct ap_decoder *ap_decoder_open(const char *path, char *err, size_t errlen);
void ap_decoder_close(struct ap_decoder *d);

// fills up to n frames, returns less than n only at the end of the file
int ap_decoder_read(struct ap_decoder *d, float *l, float *r, int n);

// sample-accurate seek, returns 0, or -1 if the file cannot be seeked
int ap_decoder_seek(struct ap_decoder *d, double sec);

// duration (seconds), 0 when unknown
double ap_decoder_duration(const struct ap_decoder *d);

#endif
