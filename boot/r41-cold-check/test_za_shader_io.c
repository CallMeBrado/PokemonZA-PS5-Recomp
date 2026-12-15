// SPDX-License-Identifier: GPL-3.0-or-later
/* cc -std=c11 -O2 -pthread test_za_shader_io.c */
#include "za_shader_io.h"
#include <assert.h>
#include <stdio.h>

static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t done = PTHREAD_COND_INITIALIZER;
static unsigned written;

static void write_shader_record(const ZaShaderRecord *item)
{
    pthread_mutex_lock(&gate);
    if (!written) {
        assert(!strcmp(item->hash, "1234567890abcdef"));
        assert(item->code_bytes == 3 && item->control_bytes == 4);
        assert(!memcmp(item->data, "abcdefg", 7));
        assert(item->stage == 5 && item->constants_offset == 42);
    } else {
        assert(!item->code_bytes && !item->control_bytes);
        assert(item->stage == written);
    }
    ++written;
    pthread_cond_signal(&done);
    pthread_mutex_unlock(&gate);
}

int main(void)
{
    /* The file writer cannot advance until we have reused the guest buffers. */
    pthread_mutex_lock(&gate);
    char hash[] = "1234567890abcdef";
    char code[] = "abc", control[] = "defg";
    ZaShaderRecord record = {.code_bytes = 3, .control_bytes = 4, .stage = 5, .constants_offset = 42};
    assert(queue_shader_record(&record, hash, code, control));
    code[0] = control[0] = hash[0] = 0;
    assert(!queue_shader_record(&(ZaShaderRecord){.code_bytes = SHADER_IO_BUDGET}, hash, NULL, NULL));
    for (unsigned i = 1; i <= 8192; ++i)
        assert(queue_shader_record(&(ZaShaderRecord){.stage = i}, "0123456789abcdef", NULL, NULL));
    while (written != 8193)
        pthread_cond_wait(&done, &gate);
    pthread_mutex_unlock(&gate);
    puts("Shader capture copies, size limit and queued write order passed");
}
