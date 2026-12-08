/*******************************************************************************
 * Copyright (C) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 *
 * test_deferred_init.c - libdto_explicit_deferred initializes on
 * dto_initialize(), not when it is loaded.
 *
 * The test names a log file through DTO_LOG_FILE after the library is loaded.
 * A library that had initialized at load time would not know of it; this one
 * opens it exactly when dto_initialize() runs.
 *
 * Environment: DTO_USESTDC_CALLS=1 makes the test independent of DSA
 * hardware (dto_initialize() must then report that DTO cannot offload).
 * DTO_TEST_EXPECT_DSA requires offload to be available.
 ******************************************************************************/

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "dto_test_utils.h"
#include "../dto.h"
#include "../dto_deferred_init.h"
#include <errno.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

#define THREADS 8

static char log_path[512];	/* the file DTO opens: prefix.program.pid */

static int log_exists(void)
{
	struct stat st;

	return stat(log_path, &st) == 0;
}

static void *initializer(void *arg)
{
	*(int *)arg = dto_initialize();
	return NULL;
}

static int test_nothing_before_initialize(void)
{
	static uint8_t src[8192], dst[8192];
	dto_async_op op;

	memset(src, 0x42, sizeof(src));
	memset(dst, 0, sizeof(dst));
	/* not initialized: nothing is offloaded and nothing was opened */
	ASSERT_EQ(dto_submit_memcpy(&op, dst, src, sizeof(src), 0),
		  DTO_ASYNC_FALLBACK);
	ASSERT_TRUE(!log_exists());
	return 0;
}

static int test_initialize_once(void)
{
	pthread_t threads[THREADS];
	int results[THREADS];
	const int cpu_only = getenv("DTO_USESTDC_CALLS") != NULL &&
			     atoi(getenv("DTO_USESTDC_CALLS")) != 0;
	const int expect_dsa = getenv("DTO_TEST_EXPECT_DSA") != NULL;
	static uint8_t src[8192], dst[8192];
	dto_async_op op;
	int rc;

	for (int i = 0; i < THREADS; i++)
		ASSERT_EQ(pthread_create(&threads[i], NULL, initializer,
					 &results[i]), 0);
	for (int i = 0; i < THREADS; i++)
		pthread_join(threads[i], NULL);

	/* initialization ran, in this process, after main() named the file */
	ASSERT_TRUE(log_exists());
	/* every caller got the same answer, and asking again changes nothing */
	for (int i = 1; i < THREADS; i++)
		ASSERT_EQ(results[i], results[0]);
	ASSERT_EQ(dto_initialize(), results[0]);
	if (cpu_only)
		ASSERT_EQ(results[0], 0);
	if (expect_dsa && !cpu_only)
		ASSERT_TRUE(results[0] != 0);

	memset(src, 0x42, sizeof(src));
	memset(dst, 0, sizeof(dst));
	rc = dto_submit_memcpy(&op, dst, src, sizeof(src), 0);
	if (results[0] == 0) {
		ASSERT_EQ(rc, DTO_ASYNC_FALLBACK);
	} else {
		ASSERT_EQ(rc, DTO_ASYNC_SUBMITTED);
		dto_async_wait(&op);
		ASSERT_EQ(dto_async_poll(&op), DTO_ASYNC_DONE);
		ASSERT_EQ(memcmp(dst, src, sizeof(src)), 0);
	}
	return 0;
}

int main(void)
{
	char prefix[256];
	int failed;

	snprintf(prefix, sizeof(prefix), "/tmp/dto-deferred-init-test-%d",
		 (int)getpid());
	snprintf(log_path, sizeof(log_path), "%s.%s.%d", prefix,
		 program_invocation_short_name, (int)getpid());
	unlink(log_path);
	setenv("DTO_LOG_FILE", prefix, 1);

	printf("DTO Deferred Initialization Tests\n");
	printf("=================================\n\n");

	struct dto_test tests[] = {
		TEST_ENTRY(test_nothing_before_initialize),
		TEST_ENTRY(test_initialize_once),
		{NULL, NULL}
	};

	failed = run_tests(tests);
	unlink(log_path);
	return failed;
}
