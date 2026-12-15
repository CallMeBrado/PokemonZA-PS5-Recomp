// SPDX-License-Identifier: GPL-3.0-or-later
/* Shader linking runs under the graphics lock. Only enqueue owned copies
 * here. The single consumer serializes all append and manifest operations. */
#ifndef ZA_SHADER_IO_H
#define ZA_SHADER_IO_H

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct ZaShaderRecord {
    struct ZaShaderRecord *next;
    char hash[17];
    unsigned stage;
    uint32_t code_bytes, control_bytes, program_bytes, constants_offset, constants_bytes;
    uint8_t data[];
} ZaShaderRecord;

static void write_shader_record(const ZaShaderRecord *item);
static pthread_mutex_t shader_io_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t shader_io_ready = PTHREAD_COND_INITIALIZER;
static ZaShaderRecord *shader_io_head, *shader_io_tail;
static size_t shader_io_bytes;
enum { SHADER_IO_BUDGET = 16 * 1024 * 1024 };

static void *shader_io_worker(void *unused)
{
    (void)unused;
    for (;;) {
        pthread_mutex_lock(&shader_io_lock);
        while (!shader_io_head)
            pthread_cond_wait(&shader_io_ready, &shader_io_lock);
        ZaShaderRecord *item = shader_io_head;
        shader_io_head = item->next;
        if (!shader_io_head)
            shader_io_tail = NULL;
        pthread_mutex_unlock(&shader_io_lock);

        const size_t bytes = sizeof *item + (size_t)item->code_bytes + item->control_bytes;
        write_shader_record(item);
        free(item);
        pthread_mutex_lock(&shader_io_lock);
        shader_io_bytes -= bytes;
        pthread_mutex_unlock(&shader_io_lock);
    }
    return NULL;
}

static bool queue_shader_record(const ZaShaderRecord *record, const char *hash,
                                const void *code, const void *control)
{
    /* These are diagnostics. Skip a capture under memory or disk pressure
     * rather than blocking the game. A later link can retry a missing shader. */
    static bool running;
    const size_t bytes = sizeof *record + (size_t)record->code_bytes + record->control_bytes;
    if (bytes > SHADER_IO_BUDGET)
        return false;
    pthread_mutex_lock(&shader_io_lock);
    if (!running) {
        pthread_t thread;
        running = pthread_create(&thread, NULL, shader_io_worker, NULL) == 0;
        if (running)
            pthread_detach(thread);
    }
    if (!running || bytes > SHADER_IO_BUDGET - shader_io_bytes) {
        pthread_mutex_unlock(&shader_io_lock);
        return false;
    }
    shader_io_bytes += bytes;
    pthread_mutex_unlock(&shader_io_lock);

    ZaShaderRecord *item = malloc(bytes);
    if (!item) {
        pthread_mutex_lock(&shader_io_lock);
        shader_io_bytes -= bytes;
        pthread_mutex_unlock(&shader_io_lock);
        return false;
    }
    *item = *record;
    item->next = NULL;
    memcpy(item->hash, hash, sizeof item->hash);
    if (item->code_bytes)
        memcpy(item->data, code, item->code_bytes);
    if (item->control_bytes)
        memcpy(item->data + item->code_bytes, control, item->control_bytes);
    pthread_mutex_lock(&shader_io_lock);
    if (shader_io_tail)
        shader_io_tail->next = item;
    else
        shader_io_head = item;
    shader_io_tail = item;
    pthread_cond_signal(&shader_io_ready);
    pthread_mutex_unlock(&shader_io_lock);
    return true;
}

#endif
