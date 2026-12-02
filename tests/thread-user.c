#include <stdbool.h>
#include <rum/user.h>
#include <rum/abi/layout.h>
#include <rum/abi/thread.h>

void thread_probe_entry(void);
void thread_probe_worker(unsigned index, uint32_t top);
void thread_checks(void);
void thread_oom_check(void);
void thread_group_probe(unsigned mode);

static volatile unsigned counters[2], armed, running, release_first, joining;
static rum_tid_t tids[3];
static rum_object_handle_t handles[3];
static rum_pid_t parent_pid;
static unsigned group_mode;

static void check(bool ok, int code)
{
    if (!ok) rum_exit(code);
}
static struct rum_thread_request packet(unsigned op)
{
    return (struct rum_thread_request){ .version = RUM_THREAD_ABI_VERSION,
        .size = sizeof(struct rum_thread_request), .operation = op };
}
static rum_result_t control(struct rum_thread_request *r)
{
    return rum_syscall3(RUM_SYS_THREAD, (uintptr_t)r, 0, 0);
}
static struct rum_thread_request create(unsigned index, rum_result_t expected)
{
    struct rum_thread_request r = packet(RUM_THREAD_CREATE);
    r.start = (uintptr_t)thread_probe_entry;
    r.argument = index;
    check(control(&r) == expected, 151);
    check(expected ? !r.result_handle && !r.tid : r.result_handle && r.tid, 152);
    return r;
}
static void join_handle(rum_object_handle_t handle, rum_tid_t tid, int status)
{
    struct rum_thread_request r = packet(RUM_THREAD_JOIN);
    r.handle = handle;
    r.timeout_ms = RUM_WAIT_FOREVER;
    check(!control(&r) && r.tid == tid && r.finished && r.status == status, 153);
}
void thread_probe_worker(unsigned index, uint32_t top)
{
    check(!(top & 15) && top < RUM_ABI_STACK_TOP, 154);
    if (group_mode == 1) rum_exit(73);
    if (group_mode == 2) *(volatile unsigned *)(uintptr_t)(top - RUM_ABI_STACK_SIZE - 4) = 0;
    if (group_mode == 3) for (;;) {}
    while (!armed) {}
    check(index < 3 && (rum_pid_t)rum_getpid() == parent_pid, 155);
    struct rum_thread_request r = packet(RUM_THREAD_SELF);
    check(!control(&r) && r.tid == tids[index], 156);
    if (index == 0) {
        r = packet(RUM_THREAD_JOIN); r.handle = handles[0];
        check(control(&r) == -RUM_EINVAL, 157);
        while (!release_first) ++counters[0];
    } else if (index == 1) {
        while (!running) ++counters[1];
        check(!rum_sleep(120), 158);
        release_first = 1;
    } else {
        joining = 1;
        join_handle(handles[0], tids[0], -17);
    }
    r = packet(RUM_THREAD_EXIT);
    r.status = (int)index - 17;
    (void)control(&r);
    rum_exit(159);
}

void thread_group_probe(unsigned mode)
{
    group_mode = mode;
    struct rum_thread_request r = create(0, 0);
    check(!rum_object_close(r.result_handle), 160);
    if (mode == 3) return; /* main ends with a detached, runnable sibling. */
    for (;;) {}
}
void thread_oom_check(void)
{
    (void)create(0, -RUM_ENOMEM);
}
void thread_checks(void)
{
    struct rum_thread_request r = packet(RUM_THREAD_CREATE);
    r.start = 1;
    check(control(&r) == -RUM_EFAULT && !r.result_handle, 161);
    r = packet(RUM_THREAD_SELF); r.reserved = 1;
    check(control(&r) == -RUM_EINVAL, 162);
    r = packet(RUM_THREAD_EXIT);
    check(control(&r) == -RUM_EINVAL, 163);
    r = packet(RUM_THREAD_SELF);
    check(!control(&r) && r.tid, 164);
    unsigned initial = r.tid;
    parent_pid = (rum_pid_t)rum_getpid();
    for (unsigned i = 0; i < 3; ++i) {
        r = create(i, 0);
        check(r.tid != initial && (!i || r.tid > tids[i - 1]), 165);
        handles[i] = r.result_handle; tids[i] = r.tid;
    }
    (void)create(0, -RUM_ENOMEM);
    armed = 1;
    while (!counters[0] || !counters[1] || !joining) {}
    r = packet(RUM_THREAD_QUERY); r.handle = handles[0];
    check(!control(&r) && !r.finished && !r.status && r.tid == tids[0], 166);
    r = packet(RUM_THREAD_JOIN); r.handle = handles[0];
    check(control(&r) == -RUM_ETIMEDOUT, 167);
    r.timeout_ms = 10;
    check(control(&r) == -RUM_ETIMEDOUT, 168);
    rum_object_handle_t alias;
    check(rum_object_duplicate(handles[0], RUM_OBJECT_THREAD, RUM_RIGHT_QUERY, RUM_OBJECT_INHERIT, &alias) == -RUM_EACCES &&
          !rum_object_duplicate(handles[0], RUM_OBJECT_THREAD, RUM_RIGHT_QUERY, 0, &alias), 169);
    r = packet(RUM_THREAD_JOIN); r.handle = alias;
    check(control(&r) == -RUM_EACCES, 170);
    running = 1;
    for (unsigned i = 0; i < 3; ++i) {
        join_handle(handles[i], tids[i], (int)i - 17);
        join_handle(handles[i], tids[i], (int)i - 17);
        check(!rum_object_close(handles[i]), 171);
    }
    r = packet(RUM_THREAD_QUERY); r.handle = alias;
    check(!control(&r) && r.finished && r.status == -17 && !rum_object_close(alias), 172);
    rum_object_handle_t stale = handles[0];
    armed = 0;
    r = create(1, 0); /* Reuse a stack and handle slot with fresh identities. */
    check(r.tid > tids[2] && r.result_handle != stale, 173);
    tids[1] = r.tid; handles[1] = r.result_handle;
    armed = 1;
    struct rum_thread_request query = packet(RUM_THREAD_QUERY);
    query.handle = stale; check(control(&query) == -RUM_EBADF, 174);
    join_handle(r.result_handle, r.tid, -16);
    check(!rum_object_close(r.result_handle), 175);
}
