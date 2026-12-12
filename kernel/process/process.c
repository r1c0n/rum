#include <stddef.h>
#include <rum/elf.h>
#include <rum/cpu.h>
#include <rum/abi/error.h>
#include <rum/handles.h>
#include <rum/memory.h>
#include <rum/paging.h>
#include <rum/process.h>
#include <rum/process_limits.h>

static rum_result_t executable_read(void *context, uint32_t offset, void *out, uint32_t bytes)
{
    if (task_current_cancelled()) return -RUM_EINTR;
    struct fs_io_result io = fs_read(*(const fs_reference *)context, offset, out, bytes);
    if (io.error != FS_OK) return process_fs_error(io.error);
    return io.transferred <= bytes ? (rum_result_t)io.transferred : -RUM_EIO;
}

static rum_result_t load_and_publish(struct fs_context *directory, const char *program, const struct rum_arguments *arguments,
                                  bool foreground, bool shell, struct process_handles *handles,
                                  struct object_handles *objects, task_id *child)
{
    if (!child || !program || !elf_arguments_valid(arguments)) return -RUM_EINVAL;
    *child = 0;
    if (shell && task_current_is_process()) return -RUM_EACCES;
    rum_result_t status = task_process_creation_status(foreground);
    if (status) return status;
    if (!process_filesystem_context()) return -RUM_EBUSY;
    char path[FS_PATH_CAPACITY]; size_t length = 0;
    while (length < sizeof path && program[length]) ++length;
    if (!length || length == sizeof path) return -RUM_ENAMETOOLONG;
    memcpy(path, program, length + 1);
    fs_reference file = 0;
    enum fs_error error = fs_open(directory->directory ? directory : NULL, path, FS_READ, &file);
    bool has_extension = false;
    for (size_t i = 0; i < length; ++i) {
        if (path[i] == '/') has_extension = false;
        else if (path[i] == '.') has_extension = true;
    }
    if (error == FS_NOT_FOUND && !has_extension) {
        if (length + 5 > sizeof path) return -RUM_ENAMETOOLONG;
        memcpy(path + length, ".elf", 5);
        error = fs_open(directory->directory ? directory : NULL, path, FS_READ, &file);
    }
    if (error != FS_OK) return process_fs_error(error);
    struct fs_information info = {0};
    error = fs_stat(file, &info);
    rum_result_t result = process_fs_error(error);
    if (!result && (info.kind != FS_FILE || !info.size || info.size > RUM_ELF_IMAGE_LIMIT)) result = -RUM_ENOEXEC;
    struct task_process process = {0};
    const struct elf_source source = { .bytes = info.size, .context = &file, .read = executable_read };
    if (!result) result = elf_load_process_from_source(&source, arguments, &process);
    enum fs_error closed = fs_close(file);
    if (!result) result = process_fs_error(closed);
    if (result) {
        if (process.space && !paging_space_destroy(process.space)) cpu_halt();
        return result;
    }
    if (task_current_cancelled()) {
        (void)paging_space_destroy(process.space);
        return -RUM_EINTR;
    }
    process.initial_handles = handles;
    process.initial_directory = directory;
    process.initial_objects = objects;
    const char *name = path;
    for (unsigned i = 0; path[i]; ++i) if (path[i] == '/') name = path + i + 1;
    for (unsigned i = 0; i < sizeof process.name - 1 && name[i]; ++i)
        process.name[i] = (unsigned char)name[i] >= 32 && (unsigned char)name[i] <= 126 ? name[i] : '?';
    *child = shell ? task_create_shell_process(&process) :
        foreground ? task_create_foreground_process(&process) : task_create_process(&process);
    if (!*child) {
        if (!paging_space_destroy(process.space)) cpu_halt();
        return task_current_cancelled() ? -RUM_EINTR : -RUM_ENOMEM;
    }
    return 0;
}

static rum_result_t start_prepared_process(const char *program, const struct rum_arguments *arguments,
                                  bool foreground, bool shell, struct process_handles *handles,
                                  struct object_handles *objects, task_id *child)
{
    struct fs_context directory = {0};
    const struct fs_context *cwd = task_current_filesystem();
    if (!child) return -RUM_EINVAL;
    *child = 0;
    enum fs_error error = cwd ? fs_context_clone(cwd, &directory) : fs_context_initialize(&directory);
    if (!cwd && error == FS_UNAVAILABLE) error = FS_OK;
    if (error != FS_OK) return process_fs_error(error);
    rum_result_t result = load_and_publish(&directory, program, arguments, foreground, shell, handles, objects, child);
    if (fs_context_destroy(&directory) != FS_OK) cpu_halt();
    return result;
}

static rum_result_t start_process(const char *program, const struct rum_arguments *arguments,
                                  bool foreground, bool shell, struct process_handles *handles,
                                  struct object_handles *objects, task_id *child)
{
    if (objects) return start_prepared_process(program, arguments, foreground, shell, handles, objects, child);
    if (!child || !program || !elf_arguments_valid(arguments)) return -RUM_EINVAL;
    *child = 0;
    if (!process_filesystem_context()) return -RUM_EBUSY;
    struct object_handles inherited = {0};
    const struct object_handles *source = task_current_objects();
    rum_result_t result = source ? object_handles_inherit(&inherited, source, RUM_RIGHT_MASK) : 0;
    if (!result) result = start_prepared_process(program, arguments, foreground, shell, handles, &inherited, child);
    rum_result_t closed = object_handles_destroy(&inherited);
    return result ? result : closed;
}

rum_result_t process_start_foreground(const char *path, const struct rum_arguments *arguments, task_id *child)
{
    return start_process(path, arguments, true, false, NULL, NULL, child);
}

rum_result_t process_start_shell(const char *path, const struct rum_arguments *arguments, task_id *child)
{
    return start_process(path, arguments, true, true, NULL, NULL, child);
}

rum_result_t process_spawn(const char *path, const struct rum_arguments *arguments, task_id *child)
{
    return start_process(path, arguments, false, false, NULL, NULL, child);
}

static rum_result_t spawn_resources(const char *path, const struct rum_arguments *arguments,
                                       const struct rum_handle_mapping *mappings, unsigned count,
                                       unsigned flags, const struct rum_object_inheritance *grants,
                                       unsigned grant_count, bool explicit_objects, task_id *child)
{
    if (!child || !path || !elf_arguments_valid(arguments)) return -RUM_EINVAL;
    *child = 0;
    if ((flags & ~(RUM_SPAWN_NO_DEFAULT_STREAMS | RUM_SPAWN_PIPELINE | RUM_SPAWN_JOB)) ||
        ((flags & RUM_SPAWN_JOB) && (flags & RUM_SPAWN_PIPELINE))) return -RUM_EINVAL;
    if (flags & RUM_SPAWN_JOB) {
        rum_result_t status = task_job_spawn_status();
        if (status) return status;
    }
    if (flags & RUM_SPAWN_PIPELINE) {
        rum_result_t status = task_pipeline_status();
        if (status) return status;
    }
    struct process_handles prepared = {0};
    struct object_handles objects = {0};
    rum_result_t error = explicit_objects ?
        object_handles_prepare_spawn(&objects, task_current_objects(), grants, grant_count) :
        task_current_objects() ? object_handles_inherit(&objects, task_current_objects(), RUM_RIGHT_MASK) : 0;
    if (!error) error = process_handles_prepare_spawn(&prepared, task_current_handles(), mappings, count,
        flags & RUM_SPAWN_NO_DEFAULT_STREAMS);
    if (!error) error = start_prepared_process(path, arguments, false, false, &prepared, &objects, child);
    if (!error && (flags & RUM_SPAWN_PIPELINE) && !task_join_pipeline(*child)) cpu_halt();
    if (!error && (flags & RUM_SPAWN_JOB) && !task_join_job(*child)) cpu_halt();
    /* Successful publication moves the complete table, leaving this empty.
       Failure at any loader/constructor stage still belongs to the caller. */
    rum_result_t closed = process_handles_destroy(&prepared);
    rum_result_t object_error = object_handles_destroy(&objects);
    if (!closed) closed = object_error;
    return error ? error : closed;
}

rum_result_t process_spawn_with_handles(const char *path, const struct rum_arguments *arguments,
                                       const struct rum_handle_mapping *mappings, unsigned count,
                                       unsigned flags, task_id *child)
{
    return spawn_resources(path, arguments, mappings, count, flags, NULL, 0, false, child);
}
rum_result_t process_spawn_with_objects(const char *path, const struct rum_arguments *arguments,
                                       const struct rum_handle_mapping *mappings, unsigned count, unsigned flags,
                                       const struct rum_object_inheritance *grants, unsigned grant_count, task_id *child)
{
    return spawn_resources(path, arguments, mappings, count, flags, grants, grant_count, true, child);
}

static rum_result_t run_foreground(const char *path, const struct rum_arguments *arguments,
                                   const char *command_text, bool command, struct process_result *result)
{
    if (!result) return -RUM_EINVAL;
    if (command && !task_current_is_shell()) return -RUM_EACCES;
    *result = (struct process_result){0};
    task_id child;
    rum_result_t error = process_start_foreground(path, arguments, &child);
    if (error) return error;
    if (command && !task_mark_shell_command(child, command_text)) cpu_halt();
    struct task_information info;
    if (!task_query(child, &info)) cpu_halt();
    error = task_claim_child(info.process_id, false, &info);
    if (error != 1) return error < 0 ? error : -RUM_EIO;
    *result = (struct process_result){ info.process_id, info.termination, info.exit_status, info.fault };
    if (!task_collect_child(child)) cpu_halt();
    return 0;
}

rum_result_t process_run_foreground(const char *path, const struct rum_arguments *arguments, struct process_result *result)
{
    return run_foreground(path, arguments, NULL, false, result);
}

rum_result_t process_run_command(const char *path, const struct rum_arguments *arguments,
                                const char *text, struct process_result *result)
{
    if (!text) return -RUM_EINVAL;
    return run_foreground(path, arguments, text, true, result);
}
rum_result_t process_run_argv_command(const char *path, const struct rum_arguments *arguments, struct process_result *result)
{
    return run_foreground(path, arguments, NULL, true, result);
}

static bool add_argument(struct rum_arguments *packet, const char *text, size_t bytes)
{
    if (!bytes || packet->argc >= RUM_PROCESS_ARGUMENT_LIMIT ||
        bytes >= RUM_PROCESS_ARGUMENT_BYTES - packet->string_bytes) return false;
    uint32_t offset = packet->string_bytes;
    packet->offsets[packet->argc++] = offset;
    memcpy(packet->strings + offset, text, bytes);
    packet->strings[offset + bytes] = '\0';
    packet->string_bytes += (uint32_t)bytes + 1;
    return true;
}

static bool build_arguments(const char *program, const char *text,
                            struct rum_arguments *packet)
{
    if (!program || !*program || !text || !packet) return false;
    *packet = (struct rum_arguments){0};
    size_t bytes = 0;
    while (program[bytes]) ++bytes;
    if (!add_argument(packet, program, bytes)) return false;

    while (*text) {
        while (*text == ' ' || *text == '\t') ++text;
        if (!*text) break;
        const char *word = text;
        while (*text && *text != ' ' && *text != '\t') ++text;
        if (!add_argument(packet, word, (size_t)(text - word))) return false;
    }
    return true;
}

enum process_launch_error process_launch_foreground(const char *program,
                                                     const char *arguments,
                                                     struct process_result *result)
{
    if (!result) return PROCESS_LAUNCH_INTERNAL;
    *result = (struct process_result){0};
    struct rum_arguments packet;
    if (!build_arguments(program, arguments, &packet))
        return PROCESS_LAUNCH_INVALID_ARGUMENTS;

    char path[FS_PATH_CAPACITY];
    size_t length = 0; bool slash = false;
    while (program[length]) { if (program[length] == '/') slash = true; ++length; }
    unsigned prefix = slash ? 0 : 5;
    if (length + prefix >= sizeof path) return PROCESS_LAUNCH_INVALID_ARGUMENTS;
    if (prefix) memcpy(path, "/rum/", prefix);
    memcpy(path + prefix, program, length + 1);
    rum_result_t error = process_run_foreground(path, &packet, result);
    return !error ? PROCESS_LAUNCH_OK : error == -RUM_ENOMEM ? PROCESS_LAUNCH_RESOURCES :
           error == -RUM_EIO ? PROCESS_LAUNCH_INTERNAL : PROCESS_LAUNCH_EXECUTABLE;
}
