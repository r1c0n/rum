/* Standalone SDK example. Creates or replaces /THREADS.TXT on a test volume. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <rum/threads.h>
#include <rum/user.h>

enum { WORKERS = 3, ROUNDS = 8, PAYLOAD = 600 };
static rum_object_handle_t ready, start, mutex;
static FILE *logfile;
static unsigned completed;
struct worker {
    unsigned number;
    rum_tid_t tid;
    rum_address_t tls;
};

static rum_result_t write_records(void *argument)
{
    struct worker *worker = argument;
    worker->tid = rum_thread_self();
    worker->tls = rum_current_tcb()->self;
    if (!worker->tid || errno) return 1;
    errno = 100 + (int)worker->number;
    if (rum_sync_signal(ready, RUM_OBJECT_SEMAPHORE, 1) ||
        rum_sync_wait(start, RUM_OBJECT_EVENT, RUM_WAIT_FOREVER)) return 2;
    if (errno != 100 + (int)worker->number || worker->tls != rum_current_tcb()->self) return 3;

    for (unsigned i = 0; i < ROUNDS; ++i) {
        char *line = calloc(PAYLOAD + 1, 1);
        if (!line) return 4;
        memset(line, 'A' + worker->number, PAYLOAD);
        /* A rejected resize leaves the original block live. */
        if (realloc(line, SIZE_MAX) || errno != ENOMEM) return 5;
        char *grown = realloc(line, PAYLOAD + 64);
        if (!grown) return 6;
        /* A single call spans multiple formatter buffers and disk writes. */
        int written = fprintf(logfile, "%u:%s:%02u\n", worker->number, grown, i);
        free(grown);
        if (written != PAYLOAD + 6) return 7;
        if (rum_sync_wait(mutex, RUM_OBJECT_MUTEX, RUM_WAIT_FOREVER)) return 8;
        ++completed;
        if (rum_sync_signal(mutex, RUM_OBJECT_MUTEX, 0) || rum_yield()) return 9;
    }
    return 0;
}

int main(void)
{
    struct worker workers[WORKERS] = {0};
    rum_object_handle_t handles[WORKERS];
    logfile = fopen("/THREADS.TXT", "w");
    if (!logfile || rum_sync_create(RUM_OBJECT_EVENT, RUM_EVENT_MANUAL, 0, 0, &start) ||
        rum_sync_create(RUM_OBJECT_SEMAPHORE, 0, 0, WORKERS, &ready) ||
        rum_sync_create(RUM_OBJECT_MUTEX, 0, 0, 0, &mutex)) return 10;
    errno = EINVAL;
    for (unsigned i = 0; i < WORKERS; ++i) {
        workers[i].number = i;
        if (rum_thread_create(write_records, &workers[i], &handles[i])) return 11;
    }
    for (unsigned i = 0; i < WORKERS; ++i)
        if (rum_sync_wait(ready, RUM_OBJECT_SEMAPHORE, 5000)) return 12;
    for (unsigned i = 0; i < WORKERS; ++i) {
        struct rum_thread_request info;
        if (rum_thread_query(handles[i], &info) || info.finished || info.tid != workers[i].tid ||
            workers[i].tls == rum_current_tcb()->self) return 13;
        for (unsigned j = 0; j < i; ++j)
            if (workers[j].tls == workers[i].tls || workers[j].tid == workers[i].tid) return 14;
    }
    if (rum_sync_signal(start, RUM_OBJECT_EVENT, 0)) return 15;
    for (unsigned i = 0; i < WORKERS; ++i) {
        rum_result_t status;
        if (rum_thread_join(handles[i], RUM_WAIT_FOREVER, &status) || status ||
            rum_object_close(handles[i])) return 16;
    }
    if (errno != EINVAL || completed != WORKERS * ROUNDS || fclose(logfile)) return 17;
    struct rum_sync_request event;
    if (rum_event_reset(start) || rum_sync_query(start, RUM_OBJECT_EVENT, &event) || event.value ||
        rum_object_close(start) || rum_object_close(ready) || rum_object_close(mutex)) return 18;
    puts("Threaded SDK example passed.");
    return 0;
}
