/*******************************************************************************
 * Copyright (C) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

/*
 * A process that starts while the work queues are busy must still offload.
 *
 * Where the kernel does not let the process map a work queue's portal, DTO
 * tests at initialization whether the driver takes descriptors through
 * write(), with a no-op. When other work keeps the queue busy the no-op
 * completes late; DTO used to read that as "write() does not work" and the
 * process ran without offload for its whole life.
 *
 * The parent keeps large copies in flight on every work queue and starts
 * this program again as a child, which initializes DTO under that load and
 * checks that a copy of its own is submitted. With a mapped portal there is
 * no such test at initialization and the child passes trivially.
 *
 * Exit status 0 also when there is no usable work queue (nothing to test).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "../dto.h"

extern char **environ;

#define N_OPS 32
#define OP_BYTES (32ul << 20)
#define CHILD_BYTES (64ul << 10)
/* how long the child may take with the queues busy */
#define CHILD_WAIT_S 30

static double now_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static char small_src[CHILD_BYTES], small_dst[CHILD_BYTES];

/* One small copy through the explicit API. Returns 1 if it was submitted
 * to a device and is right, 0 if DTO does not offload, -1 if it is wrong.
 * The buffers are filled and compared byte by byte so that this is the only
 * operation the caller gives DTO. */
static int small_copy(void)
{
	dto_async_op op;
	int rc;

	for (size_t i = 0; i < CHILD_BYTES; i++) {
		small_src[i] = (char)(i * 7 + 1);
		small_dst[i] = 0;
	}
	rc = dto_submit_memcpy(&op, small_dst, small_src, CHILD_BYTES, DTO_SUBMIT_BOF);
	if (rc != DTO_ASYNC_SUBMITTED)
		return 0;
	dto_async_wait(&op);
	while ((rc = dto_async_poll(&op)) == DTO_ASYNC_PENDING)
		;
	if (rc != DTO_ASYNC_DONE)
		return 0;
	for (size_t i = 0; i < CHILD_BYTES; i++)
		if (small_dst[i] != small_src[i])
			return -1;
	return 1;
}

static int child(void)
{
	int rc = small_copy();

	if (rc == 0)
		fprintf(stderr, "FAIL: started with busy work queues, DTO does not offload\n");
	else if (rc < 0)
		fprintf(stderr, "FAIL: the child's copy is wrong\n");
	return rc == 1 ? 0 : 1;
}

int main(int argc, char **argv)
{
	static dto_async_op ops[N_OPS];
	char in_flight[N_OPS] = {0};
	char *src, *dst;
	int status = 0, submitted = 0, reaped = 0;
	double start;
	pid_t pid;

	if (argc > 1 && strcmp(argv[1], "child") == 0)
		return child();

	/* nothing to test where this process does not offload either */
	if (small_copy() != 1) {
		printf("SKIP: no usable DSA work queue\n");
		return 0;
	}

	src = mmap(NULL, OP_BYTES, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
	dst = mmap(NULL, N_OPS * OP_BYTES, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
	if (src == MAP_FAILED || dst == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	for (size_t i = 0; i < OP_BYTES; i += 4096)
		src[i] = 1;
	for (size_t i = 0; i < N_OPS * OP_BYTES; i += 4096)
		dst[i] = 2;

	/* What matters is that the engines stay busy. Every operation has a
	 * destination of its own: operations that write the same memory at
	 * the same time run orders of magnitude slower on the device. */
	for (int i = 0; i < N_OPS; i++) {
		if (dto_submit_memcpy(&ops[i], dst + i * OP_BYTES, src, OP_BYTES,
				      DTO_SUBMIT_BOF) == DTO_ASYNC_SUBMITTED) {
			in_flight[i] = 1;
			submitted++;
		}
	}

	/* posix_spawn, not fork: fork would make this process's pages
	 * copy-on-write while the device is writing to them. */
	{
		char *child_argv[] = { argv[0], "child", NULL };
		int err = posix_spawn(&pid, "/proc/self/exe", NULL, NULL,
				      child_argv, environ);

		if (err != 0) {
			fprintf(stderr, "posix_spawn: %s\n", strerror(err));
			pid = -1;
		}
	}

	/* resubmit what completes until the child is done */
	start = now_s();
	while (pid > 0 && !reaped && now_s() - start < CHILD_WAIT_S) {
		reaped = waitpid(pid, &status, WNOHANG) != 0;
		for (int i = 0; i < N_OPS && !reaped; i++) {
			if (in_flight[i] && dto_async_poll(&ops[i]) == DTO_ASYNC_PENDING)
				continue;
			in_flight[i] = dto_submit_memcpy(&ops[i], dst + i * OP_BYTES, src,
							 OP_BYTES, DTO_SUBMIT_BOF) ==
				       DTO_ASYNC_SUBMITTED;
		}
	}
	/* Nothing may be in flight when this process goes away: wait for
	 * every copy, whatever happened to the child. */
	for (int i = 0; i < N_OPS; i++) {
		if (!in_flight[i])
			continue;
		dto_async_wait(&ops[i]);
		while (dto_async_poll(&ops[i]) == DTO_ASYNC_PENDING)
			;
	}

	if (pid < 0)
		return 1;
	if (!reaped) {
		/* the queues are idle now; a child that still does not finish is stuck */
		for (int i = 0; i < 50 && !reaped; i++) {
			usleep(100000);
			reaped = waitpid(pid, &status, WNOHANG) != 0;
		}
		printf("FAIL: the child did not finish within %d s of busy work queues%s\n",
		       CHILD_WAIT_S, reaped ? " (it did once they were idle)" : "");
		if (!reaped) {
			kill(pid, SIGKILL);
			waitpid(pid, &status, 0);
		}
		return 1;
	}
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		printf("FAIL: child status 0x%x\n", status);
		return 1;
	}
	printf("PASS: a process started with busy work queues offloads (%d copies in flight)\n",
	       submitted);
	return 0;
}
