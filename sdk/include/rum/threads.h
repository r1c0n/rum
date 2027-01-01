#ifndef RUM_THREADS_H
#define RUM_THREADS_H

#include <rum/abi/thread.h>
#include <rum/abi/tls.h>

static inline struct rum_tcb *rum_current_tcb(void)
{
    struct rum_tcb *block;
    __asm__ volatile ("movl %%gs:0, %0" : "=r"(block) : : "memory");
    return block;
}

typedef rum_result_t (*rum_thread_fn)(void *);
rum_result_t rum_thread_create(rum_thread_fn entry, void *argument, rum_object_handle_t *handle);
rum_tid_t rum_thread_self(void);
rum_result_t rum_thread_resources(struct rum_thread_resources *output);
rum_result_t rum_thread_exit(rum_result_t status); /* Only returns on error. */
rum_result_t rum_thread_join(rum_object_handle_t handle, uint32_t timeout_ms, rum_result_t *status);
rum_result_t rum_thread_query(rum_object_handle_t handle, struct rum_thread_request *output);

rum_result_t rum_sync_create(uint32_t type, uint32_t flags, uint32_t initial, uint32_t maximum,
                             rum_object_handle_t *handle);
rum_result_t rum_sync_wait(rum_object_handle_t handle, uint32_t type, uint32_t timeout_ms);
/* count is the permit count for a semaphore, zero for events and mutexes. */
rum_result_t rum_sync_signal(rum_object_handle_t handle, uint32_t type, uint32_t count);
rum_result_t rum_event_reset(rum_object_handle_t handle);
rum_result_t rum_sync_query(rum_object_handle_t handle, uint32_t type, struct rum_sync_request *output);
#endif
