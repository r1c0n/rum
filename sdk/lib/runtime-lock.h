#ifndef RUM_RUNTIME_LOCK_H
#define RUM_RUNTIME_LOCK_H

#include <rum/user.h>

/* Zero-initialized, nonrecursive. No lazy allocation or handle required.
   Contention gives the owner a scheduling turn outside the kernel. */
typedef unsigned char runtime_lock;
static inline int runtime_try_lock(runtime_lock *lock)
{
    return !__atomic_test_and_set(lock, __ATOMIC_ACQUIRE);
}
static inline void runtime_acquire(runtime_lock *lock)
{
    while (!runtime_try_lock(lock)) (void)rum_yield();
}
static inline void runtime_release(runtime_lock *lock)
{
    __atomic_clear(lock, __ATOMIC_RELEASE);
}
#endif
