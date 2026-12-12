#ifndef RUM_RUNTIME_STREAM_H
#define RUM_RUNTIME_STREAM_H

#include <stdio.h>

/* Private to stdio and the formatter. Never hold more than one stream. */
int rum_stream_lock(FILE *file);
void rum_stream_unlock(FILE *file);
size_t rum_write_locked(FILE *file, const void *buffer, size_t size, size_t count);
void rum_flush_on_exit(void);
#endif
