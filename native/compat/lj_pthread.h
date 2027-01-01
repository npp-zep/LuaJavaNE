// native/compat/lj_pthread.h
// 互斥锁的可移植封装：POSIX 直接用 pthread，Windows（MSVC/MinGW）用 Win32
// CRITICAL_SECTION 模拟。CRITICAL_SECTION 本身是递归锁，与 JNI_OnLoad 里请求的
// PTHREAD_MUTEX_RECURSIVE 语义一致（java.yield 会在持锁期间解锁、重锁）。
//
// 用法：把 `#include <pthread.h>` 换成 `#include "lj_pthread.h"` 即可，
// 调用点的 pthread_mutex_* 名字保持不变。
#ifndef LJ_PTHREAD_H
#define LJ_PTHREAD_H

#if defined(_WIN32)
    #include <windows.h>

    typedef CRITICAL_SECTION pthread_mutex_t;
    typedef int              pthread_mutexattr_t;

    #define PTHREAD_MUTEX_RECURSIVE 1

    // CRITICAL_SECTION 不能静态初始化（必须先 InitializeCriticalSection），
    // 因此用 LJ_MUTEX_STATIC 声明的锁必须由 JNI_OnLoad 补一次 init。
    #define LJ_MUTEX_STATIC {0}
    #define LJ_MUTEX_NEEDS_INIT 1

    #define pthread_mutex_init(m, a)        (InitializeCriticalSection(m), 0)
    #define pthread_mutex_destroy(m)        (DeleteCriticalSection(m), 0)
    #define pthread_mutex_lock(m)           (EnterCriticalSection(m), 0)
    #define pthread_mutex_unlock(m)         (LeaveCriticalSection(m), 0)
    #define pthread_mutexattr_init(a)       (*(a) = 0, 0)
    #define pthread_mutexattr_settype(a, t) (*(a) = (t), 0)
    #define pthread_mutexattr_destroy(a)    ((void)(a), 0)
#else
    #include <pthread.h>

    #define LJ_MUTEX_STATIC PTHREAD_MUTEX_INITIALIZER
    #define LJ_MUTEX_NEEDS_INIT 0
#endif

#endif // LJ_PTHREAD_H
