#include <stdio.h>
#include <string.h>

#include "library/music_queue.h"

static int failures;

#define CHECK(ok, ...) do {						\
	int ok_ = (ok);							\
	printf("  %s  ", ok_ ? "ok  " : "FAIL");			\
	printf(__VA_ARGS__);						\
	printf("\n");							\
	failures += !ok_;						\
} while (0)

/* want NULL: there must be no song */
static int is(const char *path, const char *want) {
	return want ? path && !strcmp(path, want) : !path;
}

/* A queue of the songs "a", "b", "c", ... with song number current on. */
static struct ap_queue make(int n, int current) {
	struct ap_queue q;

	ap_queue_init(&q);
	for (int i = 0; i < n; i++) {
		char name[2] = { (char)('a' + i), '\0' };

		ap_queue_add(&q, name);
	}
	while (q.current < current && ap_queue_next(&q))
		;
	return q;
}

static void test_empty(void) {
	struct ap_queue q = make(0, 0);

	printf("empty\n");
	CHECK(is(ap_queue_current(&q), NULL) && is(ap_queue_peek(&q), NULL),
	      "no song is on, none is next");
	CHECK(is(ap_queue_next(&q), NULL) && is(ap_queue_prev(&q), NULL),
	      "nowhere to go");
	ap_queue_remove(&q, 0);
	ap_queue_remove(&q, -1);
	CHECK(q.count == 0 && q.current == 0, "nothing to remove");
	ap_queue_clear(&q);
	ap_queue_clear(&q);
	CHECK(q.count == 0, "clearing twice is fine");
}

static void test_moving(void) {
	struct ap_queue q = make(1, 0);

	printf("moving\n");
	CHECK(is(ap_queue_current(&q), "a") && is(ap_queue_next(&q), NULL) &&
	      is(ap_queue_prev(&q), NULL), "one song is first and last");
	ap_queue_clear(&q);

	q = make(3, 0);
	CHECK(is(ap_queue_peek(&q), "b") && is(ap_queue_peek(&q), "b") &&
	      is(ap_queue_current(&q), "a"), "peek does not move");
	CHECK(is(ap_queue_next(&q), "b") && is(ap_queue_next(&q), "c"),
	      "next goes through all of them");
	CHECK(is(ap_queue_next(&q), NULL) && is(ap_queue_next(&q), NULL) &&
	      is(ap_queue_current(&q), "c"), "and stays on the last one");
	CHECK(is(ap_queue_prev(&q), "b") && is(ap_queue_prev(&q), "a"),
	      "prev goes back");
	CHECK(is(ap_queue_prev(&q), NULL) && is(ap_queue_current(&q), "a"),
	      "and stays on the first one");
	ap_queue_clear(&q);
}

static void test_adding(void) {
	struct ap_queue q = make(0, 0);
	char name[16] = "";
	int good = 1;

	printf("adding\n");
	for (int i = 0; i < 1000; i++) {
		snprintf(name, sizeof(name), "%d", i);
		good &= !ap_queue_add(&q, name);
	}
	/* all of them were written into the same buffer */
	for (int i = 0; i < 1000; i++) {
		snprintf(name, sizeof(name), "%d", i);
		good &= is(q.paths[i], name);
	}
	CHECK(good && q.count == 1000, "1000 songs, each with its own copy");
	ap_queue_clear(&q);
	CHECK(is(ap_queue_current(&q), NULL), "all gone after clearing");
	ap_queue_add(&q, "a");
	CHECK(is(ap_queue_current(&q), "a"), "and it can be used again");
	ap_queue_clear(&q);
}

static void test_removing(void) {
	static const struct {
		int n, current, remove;
		const char *want, *next, *what;
	} t[] = {
		{ 3, 1, 0, "b", "c", "before the current song" },
		{ 3, 1, 2, "b", NULL, "after it" },
		{ 3, 1, 1, "c", NULL, "the current song: the next one takes over" },
		{ 3, 0, 0, "b", "c", "the same at the start" },
		{ 3, 2, 2, "b", NULL, "the same at the end: the one before" },
		{ 1, 0, 0, NULL, NULL, "the only song" },
		{ 3, 1, 3, "b", "c", "a song that does not exist" },
	};

	printf("removing\n");
	for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		struct ap_queue q = make(t[i].n, t[i].current);

		ap_queue_remove(&q, t[i].remove);
		CHECK(is(ap_queue_current(&q), t[i].want) &&
		      is(ap_queue_peek(&q), t[i].next), "%s", t[i].what);
		ap_queue_clear(&q);
	}
}

int main(void) {
	test_empty();
	test_moving();
	test_adding();
	test_removing();
	printf("%s: %d failed\n", failures ? "FAIL" : "PASS", failures);
	return failures != 0;
}
