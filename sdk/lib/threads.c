#include <rum/threads.h>
#include <rum/user.h>
#include <stdlib.h>
#include <errno.h>

struct startup { rum_thread_fn entry; void *argument; };
extern void rum_worker_entry(void);
_Noreturn void rum_worker_main(struct startup *record);

rum_result_t rum_thread_resources(struct rum_thread_resources *output)
{
    if (!output) return -RUM_EINVAL;
    *output = (struct rum_thread_resources){ .version = RUM_THREAD_RESOURCES_VERSION, .size = sizeof *output };
    return rum_syscall3(RUM_SYS_THREAD_RESOURCES, (uintptr_t)output, 0, 0);
}

static rum_result_t thread_call(struct rum_thread_request *r)
{
    r->version = RUM_THREAD_ABI_VERSION;
    r->size = sizeof *r;
    return rum_syscall3(RUM_SYS_THREAD, (uintptr_t)r, 0, 0);
}

rum_result_t rum_thread_create(rum_thread_fn entry, void *argument, rum_object_handle_t *handle)
{
    if (!entry || !handle) return -RUM_EINVAL;
    int saved = errno;
    struct startup *record = malloc(sizeof *record);
    errno = saved;
    if (!record) return -RUM_ENOMEM;
    *record = (struct startup){ entry, argument };
    struct rum_thread_request r = { .operation = RUM_THREAD_CREATE,
        .start = (uintptr_t)rum_worker_entry, .argument = (uintptr_t)record };
    rum_result_t result = thread_call(&r);
    if (result) free(record);
    else *handle = r.result_handle; /* Only the worker owns record after publication. */
    return result;
}

_Noreturn void rum_worker_main(struct startup *record)
{
    struct startup start = *record;
    free(record);
    rum_result_t status = start.entry(start.argument);
    rum_exit(rum_thread_exit(status)); /* A rejected worker exit cannot return to the stub. */
}

rum_tid_t rum_thread_self(void)
{
    struct rum_thread_request r = { .operation = RUM_THREAD_SELF };
    return thread_call(&r) ? 0 : r.tid;
}

rum_result_t rum_thread_exit(rum_result_t status)
{
    struct rum_thread_request r = { .operation = RUM_THREAD_EXIT, .status = status };
    return thread_call(&r);
}

rum_result_t rum_thread_join(rum_object_handle_t handle, uint32_t timeout_ms, rum_result_t *status)
{
    struct rum_thread_request r = { .operation = RUM_THREAD_JOIN, .handle = handle, .timeout_ms = timeout_ms };
    rum_result_t result = thread_call(&r);
    if (!result && status) *status = r.status;
    return result;
}

rum_result_t rum_thread_query(rum_object_handle_t handle, struct rum_thread_request *output)
{
    if (!output) return -RUM_EINVAL;
    struct rum_thread_request r = { .operation = RUM_THREAD_QUERY, .handle = handle };
    rum_result_t result = thread_call(&r);
    if (!result) *output = r;
    return result;
}

static rum_result_t sync_call(struct rum_sync_request *r)
{
    r->version = RUM_SYNC_ABI_VERSION;
    r->size = sizeof *r;
    return rum_syscall3(RUM_SYS_SYNC, (uintptr_t)r, 0, 0);
}

rum_result_t rum_sync_create(uint32_t type, uint32_t flags, uint32_t initial, uint32_t maximum,
                             rum_object_handle_t *handle)
{
    if (!handle) return -RUM_EINVAL;
    struct rum_sync_request r = { .operation = RUM_SYNC_CREATE, .type = type, .flags = flags,
        .value = initial, .maximum = maximum };
    rum_result_t result = sync_call(&r);
    if (!result) *handle = r.result_handle;
    return result;
}

rum_result_t rum_sync_wait(rum_object_handle_t handle, uint32_t type, uint32_t timeout_ms)
{
    struct rum_sync_request r = { .operation = RUM_SYNC_WAIT, .type = type, .handle = handle,
        .timeout_ms = timeout_ms };
    return sync_call(&r);
}

rum_result_t rum_sync_signal(rum_object_handle_t handle, uint32_t type, uint32_t count)
{
    struct rum_sync_request r = { .operation = RUM_SYNC_SIGNAL, .type = type, .handle = handle, .value = count };
    return sync_call(&r);
}

rum_result_t rum_event_reset(rum_object_handle_t handle)
{
    struct rum_sync_request r = { .operation = RUM_SYNC_RESET, .type = RUM_OBJECT_EVENT, .handle = handle };
    return sync_call(&r);
}

rum_result_t rum_sync_query(rum_object_handle_t handle, uint32_t type, struct rum_sync_request *output)
{
    if (!output) return -RUM_EINVAL;
    struct rum_sync_request r = { .operation = RUM_SYNC_QUERY, .type = type, .handle = handle };
    rum_result_t result = sync_call(&r);
    if (!result) *output = r;
    return result;
}
