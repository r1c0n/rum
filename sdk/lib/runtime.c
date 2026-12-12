#include <errno.h>
#include <stdlib.h>
#include <stdio.h>
#include <rum/user.h>
#include <rum/threads.h>
#include "stream.h"

int *rum_errno_location(void)
{
#ifdef RUM_RUNTIME_HOST
    static _Thread_local int error;
    return &error;
#else
    return &rum_current_tcb()->error;
#endif
}
_Noreturn void exit(int status) { rum_flush_on_exit(); rum_exit(status); }
_Noreturn void abort(void) { rum_exit(EXIT_FAILURE); }
