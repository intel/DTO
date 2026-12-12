/*******************************************************************************
 * Copyright (C) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 *
 * dto_deferred_init.h - Initialize libdto when the program asks for it.
 *
 * libdto and libdto_explicit initialize themselves when they are loaded,
 * before main(): they read the DTO_* environment variables, find the work
 * queues and open them. libdto_explicit_deferred (built with DTO_DEFER_INIT)
 * does none of that at load time. It initializes on the first call of
 * dto_initialize(), so a program decides whether and when DTO touches the
 * devices: after it has set up the environment or the work queues, or not at
 * all when it turns out that nothing is to be offloaded. Until then every
 * submit returns DTO_ASYNC_FALLBACK and nothing is opened.
 *
 * The explicit API (dto.h) is otherwise the same. Deferred initialization
 * needs the library without the libc interposers: an interposed memcpy can
 * run before any call the program makes.
 ******************************************************************************/

#ifndef DTO_DEFERRED_INIT_H
#define DTO_DEFERRED_INIT_H

#ifdef __cplusplus
extern "C" {
#endif

/* Initialize DTO if it is not initialized yet. Returns nonzero when DTO can
 * offload (a usable work queue was found and DTO_USESTDC_CALLS does not turn
 * offload off) and 0 when it cannot, in which case every submit keeps
 * returning DTO_ASYNC_FALLBACK.
 *
 * The first call does the work, once: callers that arrive while it runs wait
 * for it, and later calls return the same answer without looking for devices
 * again. Safe to call from any thread.
 *
 * In the libraries that initialize at load time the call only reports whether
 * DTO can offload, so a program can call it whichever of them it links. */
int dto_initialize(void);

#ifdef __cplusplus
}
#endif

#endif /* DTO_DEFERRED_INIT_H */
