/*******************************************************************************
 * Copyright (C) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

/*
 * DTO_BULK_WQ_LIST: spread batches and split copies use the work queues it
 * names, everything else the other ones.
 *
 * The parent takes two work queues, A and B (the first two of DTO_WQ_LIST, or
 * two usable ones it finds), and starts this program again as a child once
 * per case, with the two lists set for the case. The child reads the two
 * sets from DTO's log (DTO_LOG_LEVEL=2) and checks that a single copy and a
 * split copy are both done by a device.
 *
 * Which work queue an operation went to shows only where A and B differ in
 * max_transfer_size: an operation between the two limits is then taken by
 * one and not by the other, and the child checks that as well. To see it,
 * give one work queue a smaller limit (accel-config config-wq
 * --max-transfer-size) and name the two in DTO_WQ_LIST.
 *
 * Exit status 0 also without two usable work queues (nothing to test).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../dto.h"

extern char **environ;

#define NAME_LEN 32
#define MAX_FOUND 64
/* DTO copies each list into a buffer of 256 bytes */
#define LIST_LEN 256
/* a name that parses as a work queue and is none */
#define NO_SUCH_WQ "wq9999.0"
/* child exit status: DTO does not offload with the lists it was given */
#define NOT_OFFLOADING 2

static int failures;

#define CHECK(cond, ...)                                 \
	do {                                             \
		if (!(cond)) {                           \
			failures++;                      \
			fprintf(stderr, "  FAIL: ");     \
			fprintf(stderr, __VA_ARGS__);    \
			fprintf(stderr, "\n");           \
		}                                        \
	} while (0)

/* ---- child: what DTO does with the lists in its environment ---- */

/* Faulted-in pages. The buffers are filled and compared byte by byte, so
 * that the operations below are the only ones this program gives DTO. */
static uint8_t *pages(size_t n)
{
	uint8_t *p = mmap(NULL, n, PROT_READ | PROT_WRITE,
			  MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);

	if (p == MAP_FAILED) {
		perror("mmap");
		exit(1);
	}
	return p;
}

static void fill(uint8_t *src, uint8_t *dst, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		src[i] = (uint8_t)(i * 31 + (i >> 12) + 5);
		dst[i] = (uint8_t)~src[i];
	}
}

static int same(const uint8_t *a, const uint8_t *b, size_t n)
{
	for (size_t i = 0; i < n; i++)
		if (a[i] != b[i])
			return 0;
	return 1;
}

/* The work queues in DTO's configuration trace: lines "[0] wq_path:
 * /dev/dsa/wq0.0, ..." for the set everything uses and "bulk[0] wq_path:
 * ..." for the set of spread batches. Returns the whole log. */
static char *read_log(char dflt[][NAME_LEN], int *n_dflt,
		      char bulk[][NAME_LEN], int *n_bulk)
{
	static char text[65536];
	char path[PATH_MAX];
	const char *prefix = getenv("DTO_LOG_FILE");
	size_t len = 0;
	FILE *f;

	*n_dflt = *n_bulk = 0;
	text[0] = '\0';
	if (prefix == NULL)
		return text;
	snprintf(path, sizeof(path), "%s.%s.%d", prefix,
		 program_invocation_short_name, getpid());
	f = fopen(path, "r");
	if (f == NULL)
		return text;
	len = fread(text, 1, sizeof(text) - 1, f);
	text[len] = '\0';
	fclose(f);
	unlink(path);

	for (const char *line = text; line != NULL && *line != '\0';
	     line = strchr(line, '\n') ? strchr(line, '\n') + 1 : NULL) {
		const int is_bulk = strncmp(line, "bulk[", 5) == 0;
		char (*set)[NAME_LEN] = is_bulk ? bulk : dflt;
		int *n = is_bulk ? n_bulk : n_dflt;
		int index;
		char name[NAME_LEN];

		if (sscanf(line, is_bulk ? "bulk[%d] wq_path: /dev/dsa/%31[^,\n]" :
					   "[%d] wq_path: /dev/dsa/%31[^,\n]",
			   &index, name) == 2 && *n < MAX_FOUND)
			strcpy(set[(*n)++], name);
	}
	return text;
}

/* Whether the n names are exactly the ';'-separated list, in its order. */
static int names_are(char names[][NAME_LEN], int n, const char *list)
{
	char copy[LIST_LEN];
	int i = 0;

	snprintf(copy, sizeof(copy), "%s", list);
	for (char *name = strtok(copy, ";"); name != NULL;
	     name = strtok(NULL, ";"), i++) {
		if (i >= n || strcmp(names[i], name) != 0)
			return 0;
	}
	return i == n;
}

static void finish_batch(dto_batch *b)
{
	int rc;

	dto_batch_wait(b);
	while ((rc = dto_batch_poll(b)) == DTO_ASYNC_PENDING)
		;
	CHECK(rc == DTO_ASYNC_DONE, "batch poll returned %d", rc);
}

/* One descriptor of n bytes. Returns what the submit returned; the copy is
 * finished and checked when it was submitted. */
static int single_copy(size_t n)
{
	static dto_async_op op;
	uint8_t *src = pages(n), *dst = pages(n);
	int rc, submit;

	fill(src, dst, n);
	submit = dto_submit_memcpy(&op, dst, src, n, 0);
	if (submit == DTO_ASYNC_SUBMITTED) {
		dto_async_wait(&op);
		while ((rc = dto_async_poll(&op)) == DTO_ASYNC_PENDING)
			;
		CHECK(rc == DTO_ASYNC_DONE, "single copy: poll returned %d", rc);
		CHECK(same(dst, src, n), "single copy: data differs");
	}
	munmap(src, n);
	munmap(dst, n);
	return submit;
}

/* A spread batch of count copies of part bytes each. Returns what the submit
 * returned and, when it was submitted, how many copies a device did. */
static int spread_copies(int count, size_t part, int *by_device)
{
	const size_t n = (size_t)count * part;
	uint8_t *src = pages(n), *dst = pages(n);
	dto_batch *b = dto_batch_create(count);
	int submit;

	*by_device = 0;
	fill(src, dst, n);
	for (int i = 0; i < count; i++)
		CHECK(dto_batch_add_memmove(b, dst + (size_t)i * part,
					    src + (size_t)i * part, part, 0) == i,
		      "spread: add %d", i);
	submit = dto_batch_submit_spread(b);
	if (submit == DTO_ASYNC_SUBMITTED) {
		finish_batch(b);
		for (int i = 0; i < count; i++)
			*by_device += dto_batch_status(b, i) == 1;
		CHECK(same(dst, src, n), "spread: data differs");
	} else {
		/* nothing may be in flight */
		CHECK(dto_batch_poll(b) == DTO_ASYNC_FAILED,
		      "spread: poll after a submit that returned %d", submit);
	}
	dto_batch_destroy(b);
	munmap(src, n);
	munmap(dst, n);
	return submit;
}

/* argv: child <default set> <bulk set> <default limit> <bulk limit> <route>
 * <log text>. A set is a ';'-separated list of the work queues expected in
 * it, "-" for no check (default set) or for no separate set (bulk), or
 * "!wq" for a set that must not hold wq. A limit is the smallest
 * max_transfer_size of the set, 0 when it is not known. route says whether
 * every work queue of a set has that limit, so that the limits show where an
 * operation went. */
static int child(char **argv)
{
	static char dflt[MAX_FOUND][NAME_LEN], bulk[MAX_FOUND][NAME_LEN];
	const char *want_dflt = argv[2], *want_bulk = argv[3];
	const size_t dflt_limit = strtoull(argv[4], NULL, 0);
	const size_t bulk_limit = strtoull(argv[5], NULL, 0);
	const int route = atoi(argv[6]);
	const char *want_log = argv[7];
	const size_t max = dto_max_transfer_size();
	int n_dflt, n_bulk, by_device, rc;
	const char *log = read_log(dflt, &n_dflt, bulk, &n_bulk);
	size_t part;

	if (max == 0)
		return NOT_OFFLOADING;

	/* the two sets */
	if (want_dflt[0] == '!') {
		CHECK(n_dflt > 0, "no work queue besides the bulk ones");
		for (int i = 0; i < n_dflt; i++)
			CHECK(strcmp(dflt[i], want_dflt + 1) != 0,
			      "%s is among the work queues for everything else",
			      dflt[i]);
	} else if (strcmp(want_dflt, "-") != 0) {
		CHECK(names_are(dflt, n_dflt, want_dflt),
		      "the %d work queues for everything else are not %s", n_dflt,
		      want_dflt);
	}
	if (strcmp(want_bulk, "-") == 0)
		CHECK(n_bulk == 0, "%d bulk work queues, expected none", n_bulk);
	else
		CHECK(names_are(bulk, n_bulk, want_bulk),
		      "the %d bulk work queues are not %s", n_bulk, want_bulk);
	if (strcmp(want_log, "-") != 0)
		CHECK(strstr(log, want_log) != NULL, "the log lacks \"%s\"",
		      want_log);
	if (bulk_limit != 0)
		CHECK(max == bulk_limit,
		      "dto_max_transfer_size() is %zu, expected %zu", max,
		      bulk_limit);

	/* both kinds of operation are done by a device */
	part = dflt_limit != 0 && dflt_limit < 65536 ? dflt_limit : 65536;
	CHECK(single_copy(part) == DTO_ASYNC_SUBMITTED,
	      "a single copy of %zu bytes was not submitted", part);
	part = max < (1u << 20) ? max : 1u << 20;
	{
		uint8_t *src = pages(8 * part), *dst = pages(8 * part);
		dto_batch *b = dto_batch_create(16);

		fill(src, dst, 8 * part);
		rc = dto_submit_memcpy_split(b, dst, src, 8 * part, part, 0);
		CHECK(rc == DTO_ASYNC_SUBMITTED, "split copy returned %d", rc);
		if (rc == DTO_ASYNC_SUBMITTED) {
			by_device = 0;
			finish_batch(b);
			for (int i = 0; i < dto_batch_count(b); i++)
				by_device += dto_batch_status(b, i) == 1;
			CHECK(dto_batch_count(b) == 8 && by_device == 8,
			      "split copy: %d of %d parts done by a device, expected 8 of 8",
			      by_device, dto_batch_count(b));
			CHECK(same(dst, src, 8 * part), "split copy: data differs");
		}
		dto_batch_destroy(b);
		munmap(src, 8 * part);
		munmap(dst, 8 * part);
	}

	/* An operation between the two limits is taken only by the set with
	 * the larger one. */
	if (route && dflt_limit != 0 && bulk_limit != 0 && dflt_limit != bulk_limit) {
		const size_t lo = dflt_limit < bulk_limit ? dflt_limit : bulk_limit;
		const size_t hi = dflt_limit < bulk_limit ? bulk_limit : dflt_limit;
		const size_t between = lo + 4096;

		if (between <= hi && dflt_limit < bulk_limit) {
			CHECK(single_copy(between) == DTO_ASYNC_FALLBACK,
			      "a single copy of %zu bytes was submitted: not on a queue with limit %zu",
			      between, dflt_limit);
			rc = spread_copies(2, between, &by_device);
			CHECK(rc == DTO_ASYNC_SUBMITTED && by_device == 2,
			      "spread copies of %zu bytes: submit %d, %d of 2 by a device: not on a queue with limit %zu",
			      between, rc, by_device, bulk_limit);
		} else if (between <= hi) {
			CHECK(single_copy(between) == DTO_ASYNC_SUBMITTED,
			      "a single copy of %zu bytes was not submitted: not on a queue with limit %zu",
			      between, dflt_limit);
			rc = spread_copies(2, between, &by_device);
			CHECK(rc == DTO_ASYNC_FALLBACK,
			      "spread copies of %zu bytes: submit %d, %d of 2 by a device: not on a queue with limit %zu",
			      between, rc, by_device, bulk_limit);
		}
		if (between <= hi)
			printf("  the limits show the routing (%zu and %zu bytes)\n",
			       dflt_limit, bulk_limit);
	}
	return failures ? 1 : 0;
}

/* ---- parent: pick the work queues and run the cases ---- */

static int wq_attr(const char *wq, const char *attr, char *out, int len)
{
	char path[PATH_MAX];
	FILE *f;

	snprintf(path, sizeof(path), "/sys/bus/dsa/devices/%s/%s", wq, attr);
	f = fopen(path, "r");
	if (f == NULL)
		return -1;
	if (fgets(out, len, f) == NULL) {
		fclose(f);
		return -1;
	}
	fclose(f);
	out[strcspn(out, "\n")] = '\0';
	return 0;
}

static size_t wq_limit(const char *wq)
{
	char value[32];

	return wq_attr(wq, "max_transfer_size", value, sizeof(value)) ? 0 :
	       strtoull(value, NULL, 0);
}

/* An enabled shared work queue for user space that this process may open:
 * what DTO finds by itself. */
static int wq_usable(const char *wq)
{
	char value[32], dev[PATH_MAX];

	if (wq_attr(wq, "state", value, sizeof(value)) || strcmp(value, "enabled"))
		return 0;
	if (wq_attr(wq, "mode", value, sizeof(value)) || strcmp(value, "shared"))
		return 0;
	if (wq_attr(wq, "type", value, sizeof(value)) || strcmp(value, "user"))
		return 0;
	snprintf(dev, sizeof(dev), "/dev/dsa/%s", wq);
	return access(dev, R_OK | W_OK) == 0;
}

static int by_name(const void *a, const void *b)
{
	return strcmp(a, b);
}

/* The usable work queues, sorted by name. */
static int find_wqs(char found[][NAME_LEN])
{
	DIR *dir = opendir("/sys/bus/dsa/devices");
	struct dirent *e;
	int n = 0;

	if (dir == NULL)
		return 0;
	while ((e = readdir(dir)) != NULL && n < MAX_FOUND) {
		if (strncmp(e->d_name, "wq", 2) == 0 &&
		    strlen(e->d_name) < NAME_LEN && wq_usable(e->d_name))
			strcpy(found[n++], e->d_name);
	}
	closedir(dir);
	qsort(found, (size_t)n, NAME_LEN, by_name);
	return n;
}

/* A and B: the first two of DTO_WQ_LIST when it is set, otherwise two of
 * the work queues found, with different limits if there are such. */
static int pick_wqs(char found[][NAME_LEN], int n_found, char *a, char *b)
{
	const char *list = getenv("DTO_WQ_LIST");

	if (list != NULL) {
		char copy[LIST_LEN];
		char *first, *second;

		snprintf(copy, sizeof(copy), "%s", list);
		first = strtok(copy, ";");
		second = strtok(NULL, ";");
		if (first == NULL || second == NULL || strlen(first) >= NAME_LEN ||
		    strlen(second) >= NAME_LEN || strcmp(first, second) == 0 ||
		    !wq_usable(first) || !wq_usable(second))
			return 0;
		strcpy(a, first);
		strcpy(b, second);
		return 1;
	}
	if (n_found < 2)
		return 0;
	strcpy(a, found[0]);
	strcpy(b, found[1]);
	for (int i = 1; i < n_found; i++) {
		if (wq_limit(found[i]) != wq_limit(a)) {
			strcpy(b, found[i]);
			break;
		}
	}
	return 1;
}

static char log_prefix[PATH_MAX + 8];

/* Start this program again as a child with DTO_WQ_LIST and DTO_BULK_WQ_LIST
 * set as given (NULL: not set) and DTO's trace in a file. The other
 * arguments are the child's (see child()). Returns its exit status. */
static int run_case(const char *wq_list, const char *bulk_list,
		    const char *want_dflt, const char *want_bulk,
		    size_t dflt_limit, size_t bulk_limit, int route,
		    const char *want_log)
{
	static const char * const replaced[] = { "DTO_WQ_LIST=", "DTO_BULK_WQ_LIST=",
						 "DTO_LOG_FILE=", "DTO_LOG_LEVEL=" };
	char wq_var[LIST_LEN + 32], bulk_var[LIST_LEN + 32], log_var[PATH_MAX + 32];
	char dflt_arg[32], bulk_arg[32], route_arg[8];
	char *child_argv[] = { program_invocation_name, "child", (char *)want_dflt,
			       (char *)want_bulk, dflt_arg, bulk_arg, route_arg,
			       (char *)want_log, NULL };
	char **env;
	int n = 0, count = 0, status = 0, err;
	pid_t pid;

	while (environ[count] != NULL)
		count++;
	env = calloc((size_t)count + 5, sizeof(*env));
	if (env == NULL)
		return 1;
	for (int i = 0; i < count; i++) {
		int keep = 1;

		for (size_t j = 0; j < sizeof(replaced) / sizeof(replaced[0]); j++)
			keep = keep && strncmp(environ[i], replaced[j],
					       strlen(replaced[j])) != 0;
		if (keep)
			env[n++] = environ[i];
	}
	if (wq_list != NULL) {
		snprintf(wq_var, sizeof(wq_var), "DTO_WQ_LIST=%s", wq_list);
		env[n++] = wq_var;
	}
	if (bulk_list != NULL) {
		snprintf(bulk_var, sizeof(bulk_var), "DTO_BULK_WQ_LIST=%s", bulk_list);
		env[n++] = bulk_var;
	}
	snprintf(log_var, sizeof(log_var), "DTO_LOG_FILE=%s", log_prefix);
	env[n++] = log_var;
	env[n++] = "DTO_LOG_LEVEL=2";
	env[n] = NULL;
	snprintf(dflt_arg, sizeof(dflt_arg), "%zu", dflt_limit);
	snprintf(bulk_arg, sizeof(bulk_arg), "%zu", bulk_limit);
	snprintf(route_arg, sizeof(route_arg), "%d", route);

	err = posix_spawn(&pid, "/proc/self/exe", NULL, NULL, child_argv, env);
	free(env);
	if (err != 0) {
		fprintf(stderr, "posix_spawn: %s\n", strerror(err));
		return 1;
	}
	if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status))
		return 1;
	return WEXITSTATUS(status);
}

/* Print the result of a case. A case that needs something this build or
 * machine does not have (may_skip) is not a failure. */
static void report(const char *name, int rc, int may_skip)
{
	if (rc == NOT_OFFLOADING && may_skip) {
		printf("skipped: %s (DTO does not offload with these lists)\n", name);
		return;
	}
	if (rc == NOT_OFFLOADING)
		fprintf(stderr, "  FAIL: DTO does not offload with these lists\n");
	if (rc != 0)
		failures++;
	printf("%s: %s\n", rc == 0 ? "PASS" : "FAIL", name);
}

int main(int argc, char **argv)
{
	static char found[MAX_FOUND][NAME_LEN];
	char a[NAME_LEN], b[NAME_LEN], list[LIST_LEN], all[LIST_LEN] = "";
	const char *tmp = getenv("TMPDIR");
	char tmp_dir[PATH_MAX];
	size_t limit_a, limit_b, smaller;
	int n_found, rc;

	if (argc == 8 && strcmp(argv[1], "child") == 0)
		return child(argv);

	n_found = find_wqs(found);
	if (!pick_wqs(found, n_found, a, b)) {
		printf("SKIP: needs two usable DSA work queues\n");
		return 0;
	}
	limit_a = wq_limit(a);
	limit_b = wq_limit(b);
	smaller = limit_a < limit_b ? limit_a : limit_b;

	snprintf(tmp_dir, sizeof(tmp_dir), "%s/dto-bulk-wq-XXXXXX", tmp ? tmp : "/tmp");
	if (mkdtemp(tmp_dir) == NULL) {
		perror("mkdtemp");
		return 1;
	}
	snprintf(log_prefix, sizeof(log_prefix), "%s/log", tmp_dir);

	/* nothing to test where DTO does not offload on the two */
	snprintf(list, sizeof(list), "%s;%s", a, b);
	rc = run_case(list, NULL, list, "-", smaller, smaller, 0, "-");
	if (rc == NOT_OFFLOADING) {
		printf("SKIP: DTO does not offload on %s and %s\n", a, b);
		rmdir(tmp_dir);
		return 0;
	}
	printf("work queues %s (max_transfer_size %zu) and %s (%zu)\n", a, limit_a,
	       b, limit_b);
	report("no bulk list: one set for everything", rc, 0);

	report("a work queue each", run_case(a, b, a, b, limit_a, limit_b, 1, "-"), 0);
	report("a work queue each, the other way round",
	       run_case(b, a, b, a, limit_b, limit_a, 1, "-"), 0);

	rc = run_case(list, b, list, b, smaller, limit_b, 0, "-");
	report("a work queue in both lists", rc, 0);

	rc = run_case(a, NO_SUCH_WQ, a, "-", limit_a, limit_a, 0,
		      "DTO_BULK_WQ_LIST names no usable work queue");
	report("no usable work queue in the bulk list: one set", rc, 0);

	snprintf(list, sizeof(list), "bogus;%s;%s", NO_SUCH_WQ, b);
	rc = run_case(a, list, a, b, limit_a, limit_b, 1,
		      "DTO_BULK_WQ_LIST: cannot use " NO_SUCH_WQ);
	report("unusable names in the bulk list are left out", rc, 0);

	/* DTO_WQ_LIST not set: needs accel-config support in DTO */
	snprintf(list, sizeof(list), "!%s", b);
	rc = run_case(NULL, b, list, b, 0, limit_b, 0, "-");
	report("DTO finds the other work queues itself, without the bulk one", rc, 1);

	for (int i = 0; i < n_found; i++) {
		if (strlen(all) + strlen(found[i]) + 2 > sizeof(all)) {
			all[0] = '\0';
			break;
		}
		if (i > 0)
			strcat(all, ";");
		strcat(all, found[i]);
	}
	/* DTO opens 32 work queues at most */
	if (all[0] != '\0' && n_found <= 32) {
		rc = run_case(NULL, all, "-", all, 0, 0, 0,
			      "Every work queue found is in DTO_BULK_WQ_LIST");
		report("every work queue DTO finds is in the bulk list: used for everything",
		       rc, 1);
	}

	rmdir(tmp_dir);
	printf("%s: %d failed case%s\n", failures ? "FAILED" : "PASSED", failures,
	       failures == 1 ? "" : "s");
	return failures ? 1 : 0;
}
