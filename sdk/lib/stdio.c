#include <stdio.h>
#include <errno.h>
#include <string.h>
#include <stdint.h>
#include <limits.h>
#include <rum/user.h>
#include "runtime-lock.h"
#include "stream.h"

/* A slot is free, reserved for fopen, or published with its access bits.
   The lock belongs to the slot for its entire lifetime, including reuse. */
#define OPENING UINT_MAX
struct rum_c_file { rum_handle_t handle; unsigned access, eof, error, disk; runtime_lock lock; };
static FILE files[FOPEN_MAX] = {
    { .handle = RUM_STDIN, .access = RUM_OPEN_READ },
    { .handle = RUM_STDOUT, .access = RUM_OPEN_WRITE },
    { .handle = RUM_STDERR, .access = RUM_OPEN_WRITE }
};
FILE *const stdin = &files[0];
FILE *const stdout = &files[1];
FILE *const stderr = &files[2];

static unsigned mode_of(FILE *file)
{
    unsigned mode = __atomic_load_n(&file->access, __ATOMIC_ACQUIRE);
    return mode == OPENING ? 0 : mode;
}
void rum_stream_unlock(FILE *file) { runtime_release(&file->lock); }
int rum_stream_lock(FILE *file)
{
    uintptr_t address = (uintptr_t)file, start = (uintptr_t)files;
    if (address < start || address - start >= sizeof files ||
        (address - start) % sizeof *file) { errno = EBADF; return 0; }
    runtime_acquire(&file->lock);
    if (!mode_of(file)) { rum_stream_unlock(file); errno = EBADF; return 0; }
    return 1;
}
static int failure(FILE *file, rum_result_t error)
{
    file->error = 1; errno = (int)-error; return EOF;
}
FILE *fopen(const char *restrict path, const char *restrict mode)
{
    if (!path || !mode || (*mode != 'r' && *mode != 'w' && *mode != 'a')) { errno = EINVAL; return NULL; }
    unsigned access = *mode == 'r' ? RUM_OPEN_READ : RUM_OPEN_WRITE;
    uint32_t flags = *mode == 'r' ? 0 : RUM_OPEN_CREATE |
                     (*mode == 'w' ? RUM_OPEN_TRUNCATE : RUM_OPEN_APPEND);
    unsigned binary = 0, update = 0;
    for (const char *suffix = mode + 1; *suffix; ++suffix) {
        if (*suffix == 'b' && !binary) binary = 1;
        else if (*suffix == '+' && !update) { update = 1; access = RUM_OPEN_READ | RUM_OPEN_WRITE; }
        else { errno = EINVAL; return NULL; }
    }
    unsigned i;
    for (i = 3; i < FOPEN_MAX; ++i) {
        unsigned empty = 0;
        if (__atomic_compare_exchange_n(&files[i].access, &empty, OPENING, 0,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) break;
    }
    if (i == FOPEN_MAX) { errno = EMFILE; return NULL; }
    FILE *file = &files[i];
    rum_result_t handle = rum_open(path, access, flags);
    if (handle < 0) {
        __atomic_store_n(&file->access, 0, __ATOMIC_RELEASE);
        errno = (int)-handle;
        return NULL;
    }
    file->handle = (rum_handle_t)handle;
    file->eof = file->error = 0;
    file->disk = 1;
    __atomic_store_n(&file->access, access, __ATOMIC_RELEASE);
    return file;
}
static int flush_locked(FILE *file)
{
    if (!(mode_of(file) & RUM_OPEN_WRITE)) return 0;
    /* There is no userspace output buffer. Flush regular-file backends;
       consoles and pipes have already received all successful writes. */
    struct rum_file_information info;
    if (!file->disk && rum_fstat(file->handle, &info) < 0) return 0;
    rum_result_t result = rum_flush(file->handle);
    return result < 0 ? failure(file, result) : 0;
}
static int flush_all(int exiting)
{
    int result = 0;
    for (unsigned i = 0; i < FOPEN_MAX; ++i) {
        FILE *file = &files[i];
        if (!(mode_of(file) & RUM_OPEN_WRITE)) continue;
        if (exiting) {
            /* A sibling may be blocked on a full pipe until process exit. */
            if (!runtime_try_lock(&file->lock)) continue;
        } else runtime_acquire(&file->lock);
        if (flush_locked(file) == EOF) result = EOF;
        rum_stream_unlock(file);
    }
    return result;
}
void rum_flush_on_exit(void) { (void)flush_all(1); }
int fflush(FILE *file)
{
    if (!file) return flush_all(0);
    if (!rum_stream_lock(file)) return EOF;
    int result = flush_locked(file);
    rum_stream_unlock(file);
    return result;
}
int fclose(FILE *file)
{
    if (!rum_stream_lock(file)) return EOF;
    int result = flush_locked(file);
    rum_result_t closed = rum_close(file->handle);
    if (closed < 0) { errno = (int)-closed; result = EOF; }
    __atomic_store_n(&file->access, 0, __ATOMIC_RELEASE);
    rum_stream_unlock(file);
    return result;
}
static size_t transfer_locked(FILE *file, void *buffer, size_t size, size_t count, int writing)
{
    if (!size || !count) return 0;
    if (!(mode_of(file) & (writing ? RUM_OPEN_WRITE : RUM_OPEN_READ))) { failure(file, -RUM_EBADF); return 0; }
    if (count > SIZE_MAX / size) { failure(file, -RUM_EOVERFLOW); return 0; }
    if (!writing && file->eof) return 0;
    size_t total = size * count, done = 0;
    while (done < total) {
        uint32_t chunk = total - done > 65536u ? 65536u : (uint32_t)(total - done);
        unsigned char *cursor = (unsigned char *)buffer + done;
        rum_result_t result = writing ? rum_write(file->handle, cursor, chunk) : rum_read(file->handle, cursor, chunk);
        if (result < 0) { failure(file, result); break; }
        if (!result) { if (writing) failure(file, -RUM_EIO); else file->eof = 1; break; }
        done += (size_t)result;
    }
    return done / size;
}
size_t rum_write_locked(FILE *file, const void *buffer, size_t size, size_t count)
{
    return transfer_locked(file, (void *)buffer, size, count, 1);
}
size_t fread(void *restrict out, size_t size, size_t count, FILE *restrict file)
{
    if (!size || !count || !rum_stream_lock(file)) return 0;
    size_t result = transfer_locked(file, out, size, count, 0);
    rum_stream_unlock(file);
    return result;
}
size_t fwrite(const void *restrict in, size_t size, size_t count, FILE *restrict file)
{
    if (!size || !count || !rum_stream_lock(file)) return 0;
    size_t result = rum_write_locked(file, in, size, count);
    rum_stream_unlock(file);
    return result;
}
static int seek_locked(FILE *file, long offset, int whence)
{
    if (whence < SEEK_SET || whence > SEEK_END) return failure(file, -RUM_EINVAL);
    uint64_t position;
    rum_result_t result = rum_seek(file->handle, offset, (uint32_t)whence, &position);
    if (result < 0) return failure(file, result);
    file->eof = 0; return 0;
}
int fseek(FILE *file, long offset, int whence)
{
    if (!rum_stream_lock(file)) return -1;
    int result = seek_locked(file, offset, whence);
    rum_stream_unlock(file);
    return result;
}
static long tell_locked(FILE *file)
{
    uint64_t position;
    rum_result_t result = rum_seek(file->handle, 0, RUM_SEEK_CUR, &position);
    if (result < 0) return failure(file, result);
    if (position > LONG_MAX) { errno = EOVERFLOW; return -1; }
    return (long)position;
}
long ftell(FILE *file)
{
    if (!rum_stream_lock(file)) return -1;
    long result = tell_locked(file);
    rum_stream_unlock(file);
    return result;
}
void rewind(FILE *file)
{
    if (!rum_stream_lock(file)) return;
    (void)seek_locked(file, 0, SEEK_SET);
    file->eof = file->error = 0;
    rum_stream_unlock(file);
}
int feof(FILE *file)
{
    if (!rum_stream_lock(file)) return 0;
    int result = file->eof;
    rum_stream_unlock(file);
    return result;
}
int ferror(FILE *file)
{
    if (!rum_stream_lock(file)) return 1;
    int result = file->error;
    rum_stream_unlock(file);
    return result;
}
void clearerr(FILE *file)
{
    if (!rum_stream_lock(file)) return;
    file->eof = file->error = 0;
    rum_stream_unlock(file);
}
int fgetc(FILE *file) { unsigned char byte; return fread(&byte, 1, 1, file) == 1 ? byte : EOF; }
int getchar(void) { return fgetc(stdin); }
int fputc(int value, FILE *file) { unsigned char byte = (unsigned char)value; return fwrite(&byte, 1, 1, file) == 1 ? byte : EOF; }
int putchar(int value) { return fputc(value, stdout); }
char *fgets(char *restrict out, int capacity, FILE *restrict file)
{
    if (capacity <= 0) { errno = EINVAL; return NULL; }
    if (!rum_stream_lock(file)) return NULL;
    int used = 0;
    while (used < capacity - 1) {
        unsigned char value;
        if (!transfer_locked(file, &value, 1, 1, 0)) {
            if (!used || file->error) { rum_stream_unlock(file); return NULL; }
            break;
        }
        out[used++] = (char)value; if (value == '\n') break;
    }
    out[used] = 0;
    rum_stream_unlock(file);
    return out;
}
int fputs(const char *restrict text, FILE *restrict file) { size_t n = strlen(text); return fwrite(text, 1, n, file) == n ? 0 : EOF; }
int puts(const char *text)
{
    if (!rum_stream_lock(stdout)) return EOF;
    size_t n = strlen(text);
    int success = rum_write_locked(stdout, text, 1, n) == n && rum_write_locked(stdout, "\n", 1, 1);
    rum_stream_unlock(stdout);
    return success ? '\n' : EOF;
}
int remove(const char *path) { rum_result_t r = rum_remove(path); if (r < 0) { errno = (int)-r; return -1; } return 0; }
int rename(const char *source, const char *target) { rum_result_t r = rum_rename(source, target, RUM_RENAME_REPLACE); if (r < 0) { errno = (int)-r; return -1; } return 0; }
