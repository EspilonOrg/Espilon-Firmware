/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Host stub: a portMUX critical section is modelled by a pthread mutex. Both
 * give mutual exclusion inside one section and nothing more: on the dual-core
 * chips the spinlock excludes the other core, on the single-core chips the
 * section masks interrupts, and in both cases another task can run BETWEEN
 * two sections (other core, or preemption once the section exits). That gap
 * is exactly what the test exercises.
 */
#pragma once
#include <pthread.h>
typedef pthread_mutex_t portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED PTHREAD_MUTEX_INITIALIZER
#define portENTER_CRITICAL(m) pthread_mutex_lock(m)
#define portEXIT_CRITICAL(m)  pthread_mutex_unlock(m)
