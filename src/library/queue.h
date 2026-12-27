#ifndef AP_QUEUE_H
#define AP_QUEUE_H

struct ap_queue {
	char **paths;
	int count;
	int capacity;
	int current;
};

void ap_queue_init(struct ap_queue *q);
void ap_queue_clear(struct ap_queue *q);

// copies path and returns 0, or -1 when out of memory.
int ap_queue_add(struct ap_queue *q, const char *path);

// i -> current song  =>  i+1 -> next song, removing i from the queue
// makes the next song current.
// removing the last song from the queue makes the previous song current.
void ap_queue_remove(struct ap_queue *q, int i);

// these return NULL if there is no such song. peek does not move.
const char *ap_queue_current(const struct ap_queue *q);
const char *ap_queue_peek(const struct ap_queue *q);
const char *ap_queue_next(struct ap_queue *q);
const char *ap_queue_prev(struct ap_queue *q);

#endif
