#include "music_queue.h"

#include <stdlib.h>
#include <string.h>

#define INITIAL_CAP 16

void ap_queue_init(struct ap_queue *q) {
	memset(q, 0, sizeof(*q));
}

void ap_queue_clear(struct ap_queue *q) {
	for (int i = 0; i < q->count; i++)
		free(q->paths[i]);
	free(q->paths);
	ap_queue_init(q);
}

// makes room for one more song
static int grow(struct ap_queue *q) {
	int cap = q->capacity ? q->capacity * 2 : INITIAL_CAP;
	char **paths;

	if (q->count < q->capacity)
		return 0;

	paths = realloc(q->paths, (size_t)cap * sizeof(*paths));
	if (!paths)
		return -1;

	q->paths = paths;
	q->capacity = cap;
	return 0;
}

int ap_queue_add(struct ap_queue *q, const char *path) {
	char *copy;

	if (grow(q) < 0)
		return -1;

	copy = strdup(path);
	if (!copy)
		return -1;

	q->paths[q->count] = copy;
	q->count++;

	return 0;
}

void ap_queue_remove(struct ap_queue *q, int i) {
	if (i < 0 || i >= q->count) return;
	free(q->paths[i]);

	// everything behind i moves up by one
	memmove(&q->paths[i], &q->paths[i + 1],
		(size_t)(q->count - i - 1) * sizeof(*q->paths));
	q->count--;

	// the current song moved up as well...
	if (i < q->current)
		q->current--;
	// ...or it was the last one, and now there is nothing in its place
	if (q->current == q->count && q->current > 0)
		q->current--;
}

static const char *at(const struct ap_queue *q, int i) {
	return i >= 0 && i < q->count ? q->paths[i] : NULL;
}

const char *ap_queue_current(const struct ap_queue *q) {
	return at(q, q->current);
}

const char *ap_queue_peek(const struct ap_queue *q) {
	return at(q, q->current + 1);
}

const char *ap_queue_next(struct ap_queue *q) {
	if (!at(q, q->current + 1))
		return NULL;
	return q->paths[++q->current];
}

const char *ap_queue_prev(struct ap_queue *q) {
	if (!at(q, q->current - 1))
		return NULL;
	return q->paths[--q->current];
}
