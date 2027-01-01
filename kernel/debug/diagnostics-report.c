#include <rum/diagnostics.h>
#include <rum/serial.h>
#include <rum/terminal.h>

static void console(const char *text)
{
    terminal_writestring(text);
    serial_writestring(text);
}

static void decimal(diagnostics_writer write, size_t value)
{
    char text[3 * sizeof value + 1];
    size_t length = 0;
    do { text[length++] = (char)('0' + value % 10); value /= 10; } while (value);
    text[length] = '\0';
    for (size_t i = 0; i < length / 2; ++i) {
        char c = text[i]; text[i] = text[length - i - 1]; text[length - i - 1] = c;
    }
    write(text);
}

static void hex(diagnostics_writer write, uint32_t value)
{
    static const char digits[] = "0123456789abcdef";
    char text[11] = "0x00000000";
    for (unsigned i = 0; i < 8; ++i) text[2 + i] = digits[(value >> (28 - i * 4)) & 15];
    write(text);
}

static void field(diagnostics_writer write, const char *name, uint32_t value)
{
    write(" "); write(name); write("="); hex(write, value);
}

static const struct task_information *current(const struct kernel_diagnostics *snapshot)
{
    for (uint32_t i = 0; i < snapshot->tasks.count; ++i)
        if (snapshot->tasks.tasks[i].id == snapshot->tasks.current) return &snapshot->tasks.tasks[i];
    return NULL;
}

void diagnostics_render(const struct kernel_diagnostics *snapshot, diagnostics_writer write)
{
    if (!snapshot || !write) return;
    const struct task_information *task = current(snapshot);
    write("Task: "); decimal(write, snapshot->tasks.current);
    write(snapshot->tasks_ready ? " | CR3: " : " (scheduler uninitialized) | CR3: ");
    hex(write, snapshot->cr3); write(" | TSS.ESP0: "); hex(write, snapshot->esp0);
    write("\nKernel ESP: "); hex(write, snapshot->kernel_esp);
    write(" | CR0: "); hex(write, snapshot->cr0); write("\n");
    if (task) {
        write("Current stack: "); hex(write, task->stack_base); write(".."); hex(write, task->stack_top);
        write(" | record CR3: "); hex(write, task->directory); write("\n");
    }
    write("Paging: "); decimal(write, snapshot->paging.directory_pages); write(" directories, ");
    decimal(write, snapshot->paging.shared_table_pages); write(" shared tables, ");
    decimal(write, snapshot->paging.private_table_pages); write(" private tables\n");
    write("User pages: "); decimal(write, snapshot->paging.user_pages); write(" | active: ");
    hex(write, snapshot->paging.active_directory); write("\n");
    write("Paging metadata: "); decimal(write, snapshot->paging.metadata_bytes); write(" bytes\n");
    write("Memory regions: "); decimal(write, snapshot->paging.regions); write(" | dynamic: ");
    decimal(write, snapshot->paging.dynamic_regions); write(" | buffer leases: ");
    decimal(write, snapshot->paging.buffer_users); write("\n");
    write("Physical: "); decimal(write, snapshot->physical.free_pages); write(" free / ");
    decimal(write, snapshot->physical.managed_pages); write(" managed pages\n");
    write("Tasks: "); decimal(write, snapshot->tasks.count); write(" live, ");
    decimal(write, snapshot->tasks.stack_pages); write(" owned stack pages, ");
    decimal(write, snapshot->tasks.emergency_stack_pages); write(" emergency stack pages, ");
    decimal(write, snapshot->tasks.directory_pages); write(" owned directories\n");
    write("Processes: "); decimal(write, snapshot->tasks.processes); write(" | ");
    decimal(write, snapshot->tasks.user_table_pages); write(" user tables, ");
    decimal(write, snapshot->tasks.user_pages); write(" user pages\n");
    write("User threads: "); decimal(write, snapshot->tasks.live_user_threads); write(" live, ");
    decimal(write, snapshot->tasks.blocked_user_threads); write(" blocked, ");
    decimal(write, snapshot->paging.tls_pages); write(" TLS pages\n");
    write("Waits: "); decimal(write, snapshot->tasks.event_waiters); write(" queued, ");
    decimal(write, snapshot->tasks.deadline_waiters); write(" timed\n");
    write("Thread objects: "); decimal(write, snapshot->objects.kinds[OBJECT_THREAD].objects);
    write(" | "); decimal(write, snapshot->objects.kinds[OBJECT_EVENT].objects); write(" events, ");
    decimal(write, snapshot->objects.kinds[OBJECT_MUTEX].objects); write(" mutexes, ");
    decimal(write, snapshot->objects.kinds[OBJECT_SEMAPHORE].objects); write(" semaphores\n");
    write("Lifecycle: "); decimal(write, snapshot->tasks.created); write(" created, ");
    decimal(write, snapshot->tasks.exited); write(" exited, "); decimal(write, snapshot->tasks.reaped);
    write(" reaped, "); decimal(write, snapshot->tasks.switches); write(" switches\n");
    write("Sessions: "); decimal(write, snapshot->tasks.console.sessions - snapshot->tasks.console.closing); write(" live, ");
    decimal(write, snapshot->tasks.console.closing); write(" closing, ");
    decimal(write, snapshot->tasks.console.members); write(" members | ");
    decimal(write, snapshot->tasks.console.session_references); write(" session refs, ");
    decimal(write, snapshot->tasks.console.process_references); write(" process refs\n");
    write("Heap: "); decimal(write, snapshot->heap.used_bytes); write(" / ");
    decimal(write, snapshot->heap.mapped_bytes); write(" bytes, ");
    decimal(write, snapshot->heap.allocations); write(" allocations\nFilesystem: ");
    decimal(write, snapshot->filesystem.mounts); write(" mounted, ");
    decimal(write, snapshot->filesystem.references); write(" open references\n");
    write("Handles: "); decimal(write, snapshot->handles.descriptors); write(" descriptors, ");
    decimal(write, snapshot->handles.descriptions); write(" open descriptions, ");
    decimal(write, snapshot->handles.aliases); write(" aliases\n");
    write("Objects: "); decimal(write, snapshot->objects.total.objects); write(" allocated | ");
    decimal(write, snapshot->objects.total.published); write(" published, ");
    decimal(write, snapshot->objects.total.constructing); write(" constructing, ");
    decimal(write, snapshot->objects.total.destroying); write(" destroying\n");
    write("Object refs: "); decimal(write, snapshot->objects.total.references[OBJECT_OWNER]); write(" owners, ");
    decimal(write, snapshot->objects.total.references[OBJECT_TABLE]); write(" table entries, ");
    decimal(write, snapshot->objects.total.references[OBJECT_OPERATION]); write(" operations\n");
    write("Jobs: "); decimal(write, snapshot->jobs.jobs); write(" live, ");
    decimal(write, snapshot->jobs.running); write(" running, ");
    decimal(write, snapshot->jobs.completed); write(" completed, ");
    decimal(write, snapshot->jobs.operations); write(" active waits\n");
    if (snapshot->terminal_owner) { write("Terminal: interactive, task "); decimal(write, snapshot->terminal_owner); write("\n"); }
    else write("Terminal: normal\n");
    write("Pipes: "); decimal(write, snapshot->pipes.pipes); write(" live, ");
    decimal(write, snapshot->pipes.buffered_bytes); write(" buffered bytes | ");
    decimal(write, snapshot->pipes.readers); write(" read ends, ");
    decimal(write, snapshot->pipes.writers); write(" write ends, ");
    decimal(write, snapshot->pipes.operations); write(" active operations, ");
    decimal(write, snapshot->pipes.read_waiters + snapshot->pipes.write_waiters); write(" waiters\n");
    static const char *const states[] = {"unused", "runnable", "running", "blocked", "exited"};
    for (uint32_t i = 0; i < snapshot->tasks.count; ++i) {
        const struct task_information *item = &snapshot->tasks.tasks[i];
        write("  #"); decimal(write, item->id); write(" ");
        if (item->kind == TASK_PROCESS) {
            write("process pid="); decimal(write, item->process_id);
            write(" parent=#"); decimal(write, item->parent); write(" ");
        } else write("kernel ");
        write(item->state <= TASK_EXITED ? states[item->state] : "unknown");
        write(" stack="); hex(write, item->stack_base); write(".."); hex(write, item->stack_top);
        write(item->owns_stack ? " owned" : " borrowed");
        if (item->state == TASK_EXITED && item->termination == TASK_TERMINATION_FAULT) {
            write(" fault vector="); decimal(write, item->fault.vector);
            write(" error="); hex(write, item->fault.error);
            write(" eip="); hex(write, item->fault.instruction);
        } else if (item->state == TASK_EXITED && item->termination == TASK_TERMINATION_EXIT) {
            write(" status="); hex(write, (uint32_t)item->exit_status);
        } else if (item->state == TASK_EXITED &&
                   item->termination == TASK_TERMINATION_CANCELLED) {
            write(" cancelled");
        } else if (item->cancellation_requested) {
            write(" cancelling");
        }
        write("\n");
        write("     CR3="); hex(write, item->directory);
        write(item->owns_space ? " owned\n" : " borrowed\n");
    }
}

void diagnostics_print(void)
{
    struct kernel_diagnostics snapshot;
    if (diagnostics_capture(&snapshot)) diagnostics_render(&snapshot, console);
}

void diagnostics_panic(void)
{
    struct kernel_diagnostics snapshot;
    if (!diagnostics_capture(&snapshot)) return;
    const struct task_information *task = current(&snapshot);
    console("\n  Task: "); decimal(console, snapshot.tasks.current);
    console("  CR3: "); hex(console, snapshot.cr3); console("  ESP0: "); hex(console, snapshot.esp0);
    console("\n  Kernel stack: "); hex(console, task ? task->stack_base : 0);
    console(".."); hex(console, task ? task->stack_top : 0);
    /* Serial retains the complete resource ledger without scrolling the fault
       registers off VGA. Prefix fields to keep them distinct from the frame. */
    serial_writestring("\nrum_diag_cpu");
    field(serial_writestring, "diag_task", snapshot.tasks.current);
    field(serial_writestring, "diag_pid", task ? task->process_id : 0);
    field(serial_writestring, "diag_parent", task ? task->parent : 0);
    field(serial_writestring, "diag_kind", task ? task->kind : 0);
    field(serial_writestring, "diag_state", task ? task->state : 0);
    field(serial_writestring, "diag_termination", task ? task->termination : 0);
    field(serial_writestring, "diag_cancel", task ? task->cancellation_requested : 0);
    field(serial_writestring, "diag_status", task ? (uint32_t)task->exit_status : 0);
    field(serial_writestring, "diag_cr3", snapshot.cr3);
    field(serial_writestring, "diag_recordcr3", task ? task->directory : 0);
    field(serial_writestring, "diag_activecr3", snapshot.paging.active_directory);
    field(serial_writestring, "diag_kernelcr3", snapshot.paging.kernel_directory);
    field(serial_writestring, "diag_kesp", snapshot.kernel_esp);
    field(serial_writestring, "diag_esp0", snapshot.esp0);
    field(serial_writestring, "diag_base", task ? task->stack_base : 0);
    field(serial_writestring, "diag_top", task ? task->stack_top : 0);
    field(serial_writestring, "diag_ownsspace", task ? task->owns_space : 0);
    field(serial_writestring, "diag_ownsstack", task ? task->owns_stack : 0);
    field(serial_writestring, "diag_ownerstackpages",
          task ? task->resources.kernel_stack_pages : 0);
    field(serial_writestring, "diag_ownerdirectorypages",
          task ? task->resources.directory_pages : 0);
    field(serial_writestring, "diag_ownerusertables",
          task ? task->resources.user_table_pages : 0);
    field(serial_writestring, "diag_owneruserpages", task ? task->resources.user_pages : 0);
    serial_writestring("\nrum_diag_resources");
    field(serial_writestring, "diag_live", snapshot.tasks.count);
    field(serial_writestring, "diag_processes", snapshot.tasks.processes);
    field(serial_writestring, "diag_stacks", snapshot.tasks.stack_pages);
    field(serial_writestring, "diag_emergencystacks", snapshot.tasks.emergency_stack_pages);
    field(serial_writestring, "diag_owneddirs", snapshot.tasks.directory_pages);
    field(serial_writestring, "diag_taskusertables", snapshot.tasks.user_table_pages);
    field(serial_writestring, "diag_taskuserpages", snapshot.tasks.user_pages);
    field(serial_writestring, "diag_dirs", snapshot.paging.directory_pages);
    field(serial_writestring, "diag_tables", snapshot.paging.shared_table_pages);
    field(serial_writestring, "diag_usertables", snapshot.paging.private_table_pages);
    field(serial_writestring, "diag_userpages", snapshot.paging.user_pages);
    field(serial_writestring, "diag_pagingmetadata", snapshot.paging.metadata_bytes);
    field(serial_writestring, "diag_regions", snapshot.paging.regions);
    field(serial_writestring, "diag_dynamicregions", snapshot.paging.dynamic_regions);
    field(serial_writestring, "diag_bufferleases", snapshot.paging.buffer_users);
    field(serial_writestring, "diag_free", snapshot.physical.free_pages);
    field(serial_writestring, "diag_managed", snapshot.physical.managed_pages);
    field(serial_writestring, "diag_created", snapshot.tasks.created);
    field(serial_writestring, "diag_exited", snapshot.tasks.exited);
    field(serial_writestring, "diag_reaped", snapshot.tasks.reaped);
    field(serial_writestring, "diag_switches", snapshot.tasks.switches);
    field(serial_writestring, "diag_heapalloc", snapshot.heap.allocations);
    field(serial_writestring, "diag_heapused", snapshot.heap.used_bytes);
    field(serial_writestring, "diag_mounts", snapshot.filesystem.mounts);
    field(serial_writestring, "diag_fsrefs", snapshot.filesystem.references);
    field(serial_writestring, "diag_descriptions", snapshot.handles.descriptions);
    field(serial_writestring, "diag_descriptors", snapshot.handles.descriptors);
    field(serial_writestring, "diag_aliases", snapshot.handles.aliases);
    field(serial_writestring, "diag_pipes", snapshot.pipes.pipes);
    field(serial_writestring, "diag_pipeops", snapshot.pipes.operations);
    field(serial_writestring, "diag_pipewaiters", snapshot.pipes.read_waiters + snapshot.pipes.write_waiters);
    serial_writestring("\n");
}
