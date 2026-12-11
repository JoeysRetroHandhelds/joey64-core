// Joey64 DEV N64_THREAD_NAMES=1 (thread items, 2026-12-11): the core's threads named "j64-..." so the app's
// per-thread stats line and its ADPF hint can tell them apart; unset, they keep the process name as before.
#pragma once
#include <pthread.h>
#include <stdlib.h>
static inline void joey_name_thread(const char *name)
{
	const char *e = getenv("N64_THREAD_NAMES");
	if (e && *e == '1')
		pthread_setname_np(pthread_self(), name);
}
