#ifndef RUM_ABI_TLS_H
#define RUM_ABI_TLS_H

#include <rum/abi/types.h>

#define RUM_TCB_VERSION 1

#ifndef __ASSEMBLER__
#include <stddef.h>
/* GS:0 is the linear address of this userspace-owned block. */
struct rum_tcb {
    rum_address_t self;
    uint32_t version;
    int error;
    uint32_t reserved;
};
_Static_assert(sizeof(int) == 4 && sizeof(struct rum_tcb) == 16 && offsetof(struct rum_tcb, error) == 8,
               "i386 thread control block v1");
#endif
#endif
