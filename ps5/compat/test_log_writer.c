/* Host test for log_writer.c:
 *   clang -std=gnu11 -D_GNU_SOURCE -fsanitize=address,undefined ps5/compat/test_log_writer.c ps5/compat/log_writer.c -lpthread */
#include "log_writer.h"

#include <assert.h>
#include <pthread.h>
#include <string.h>
#include <time.h>
#undef fflush

static FILE *boot, *other;
static char boot_path[] = "/tmp/log-writer-boot.txt", other_path[] = "/tmp/log-writer-other.txt";

static long size_of(const char *path)
{
    FILE *file = fopen(path, "rb");
    assert(file && !fseek(file, 0, SEEK_END));
    const long bytes = ftell(file);
    fclose(file);
    return bytes;
}

static void *lines(void *thread)
{
    for (int i = 0; i < 2000; ++i) {
        fprintf(boot, "t%ld line %d\n", (long)thread, i);
        pokopia_log_flush(boot);
    }
    return NULL;
}

int main(void)
{
    boot = fopen(boot_path, "w");
    other = fopen(other_path, "w");
    assert(boot && other);
    pokopia_log_start(boot);

    /* A flush of the boot log does not write; its thread does, soon after. */
    fputs("one\n", boot);
    pokopia_log_flush(boot);
    assert(size_of(boot_path) == 0);
    nanosleep(&(struct timespec){.tv_nsec = 200000000}, NULL);
    assert(size_of(boot_path) == 4);
    /* Other files are written at once. */
    fputs("x\n", other);
    pokopia_log_flush(other);
    assert(size_of(other_path) == 2);

    /* Every line of four threads arrives, each thread's in order, and stopping writes the last one. */
    pthread_t threads[4];
    for (long i = 0; i < 4; ++i)
        assert(!pthread_create(&threads[i], NULL, lines, (void *)i));
    for (int i = 0; i < 4; ++i)
        pthread_join(threads[i], NULL);
    fputs("end\n", boot);
    pokopia_log_stop_delay();
    FILE *file = fopen(boot_path, "r");
    char line[64];
    int count = 0, next[4] = {0}, thread, number;
    while (fgets(line, sizeof line, file)) {
        if (sscanf(line, "t%d line %d", &thread, &number) == 2)
            assert(next[thread]++ == number);
        ++count;
    }
    assert(count == 8002 && !strcmp(line, "end\n"));
    fclose(file);

    /* After a stop each flush is a direct write again. */
    const long before = size_of(boot_path);
    fputs("after\n", boot);
    pokopia_log_flush(boot);
    assert(size_of(boot_path) == before + 6);
    puts("log writer ok");
    return 0;
}
