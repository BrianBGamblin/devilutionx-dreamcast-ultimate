/**
 * @file posix_stubs.c
 * @brief POSIX function stubs for KOS/Dreamcast
 *
 * KOS's newlib is missing some POSIX functions that external libraries expect.
 * This file provides stub implementations.
 */

#ifdef __DREAMCAST__

#include <stdio.h>
#include <unistd.h>

// POSIX Thread Safety Stubs
// KOS doesn't implement these, but libfmt uses them.
// Since we are effectively single-threaded for I/O, empty stubs are safe.

/**
 * @brief Lock a stdio stream (stub - KOS is single-threaded by default)
 */
void flockfile(FILE *file)
{
	(void)file;
}

/**
 * @brief Unlock a stdio stream (stub - KOS is single-threaded by default)
 */
void funlockfile(FILE *file)
{
	(void)file;
}

/**
 * @brief Out-of-line mutex_lock for the C++ runtime
 *
 * GCC's libstdc++/libgcc for KOS call mutex_lock() as a function. Newer KOS made it a static
 * inline in <kos/mutex.h>, so the only definition left to link is a weak stub in libgcc
 * (fake-kos.o) that fails every lock - the runtime then throws from inside its own throw path
 * and recurses until the stack is gone. <kos/mutex.h> is deliberately not included here.
 */
struct kos_mutex;
int mutex_lock_timed(struct kos_mutex *m, unsigned int timeout);

__attribute__((used)) int mutex_lock(struct kos_mutex *m)
{
	return mutex_lock_timed(m, 0);
}

#endif /* __DREAMCAST__ */
