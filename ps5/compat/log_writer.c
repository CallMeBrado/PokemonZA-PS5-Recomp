/* The boot log, written to disk by its own thread.
 *
 * A flush of the log is a disk write, which takes about a millisecond on the PS5. The runtime flushes after
 * nearly every line so that a crash keeps the log's end, and it did so on the threads that draw and run the
 * game: a new attack in battle builds a dozen pipelines in one frame, two flushes each, and the frame took
 * 20-50 ms. The PS5 build compiles fflush as pokopia_log_flush (winbuild.py, env.sh). For the boot log it
 * leaves the write to the thread below, at most LOG_DELAY_MS later; other files flush as before. */
#undef fflush
#include "log_writer.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <time.h>

enum { LOG_DELAY_MS = 50 };
static _Atomic(FILE *) boot_log;
static atomic_bool waiting, immediate;

static void pause_ms(long ms)
{
    const struct timespec pause = {.tv_sec = 0, .tv_nsec = ms * 1000000L};
    nanosleep(&pause, NULL);
}

int pokopia_log_flush(FILE *stream)
{
    if (stream && stream == atomic_load_explicit(&boot_log, memory_order_acquire) &&
        !atomic_load_explicit(&immediate, memory_order_relaxed)) {
        atomic_store_explicit(&waiting, true, memory_order_release);
        return 0;
    }
    return fflush(stream);
}

static void *writer_main(void *log)
{
    for (;;) {
        pause_ms(LOG_DELAY_MS);
        if (atomic_exchange_explicit(&waiting, false, memory_order_acquire))
            fflush(log);
    }
    return NULL;
}

void pokopia_log_start(FILE *log)
{
    pthread_t thread;
    if (!log || atomic_load(&boot_log) || pthread_create(&thread, NULL, writer_main, log))
        return; /* no thread: every flush stays a direct write */
    pthread_detach(thread);
    atomic_store_explicit(&boot_log, log, memory_order_release);
}

void pokopia_log_stop_delay(void)
{
    FILE *log = atomic_load(&boot_log);
    atomic_store(&immediate, true);
    if (log)
        fflush(log);
}

void pokopia_log_settle(void)
{
    /* From a signal handler, where taking the stream's lock could deadlock: the writer does it. */
    if (!atomic_load(&boot_log))
        return;
    atomic_store(&waiting, true);
    pause_ms(2 * LOG_DELAY_MS);
}
