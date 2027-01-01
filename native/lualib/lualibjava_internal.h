#include "../compat/lj_pthread.h"
// native/lualib/lualibjava_internal.h — 内部共享声明
#ifndef LUALIBJAVA_INTERNAL_H
#define LUALIBJAVA_INTERNAL_H

#include <jni.h>
#include "lua.h"

// ========== Promise 注册表 ==========
typedef struct PromiseEntry {
    int id;
    lua_State* co;          // 协程 await 用（可选保留）
    lua_State* owner;       // 创建/注册回调所属的 Lua 状态
    int callbackRef;        // 回调闭包在 owner 注册表中的引用，LUA_NOREF 表示无
    int done;
    int expandArrays;       // java.promise(true)：Object[] 结果展开为多值
    char* result;
    struct PromiseEntry* next;   // 注册表链表（清理遍历用）
    struct PromiseEntry* hnext;  // 哈希桶链（O(1) 查找用）
} PromiseEntry;

extern PromiseEntry* promise_registry;
extern pthread_mutex_t promise_mutex;   // lualib_async.c 定义，保护 Promise 注册表

typedef struct {
    jobject obj;
    jclass cls;
    int isClass;
    char* clsName;   // 惰性缓存的类名（成员访问缓存键用），NULL 表示尚未解析
} JavaUserdata;

// ========== lualib_async.c 导出的函数 ==========
extern int java_runAsync(lua_State* L);
extern int java_runAsyncObj(lua_State* L);
extern int java_checkPromise(lua_State* L);
extern int java_getObject(lua_State* L);
extern void java_promise_cleanup_state(lua_State* L);   // 状态关闭时清理其回调引用
extern void dispatch_callback(lua_State* owner, int cbRef, const char* result); // 派发回调闭包
extern int java_push_parsed_result(lua_State* L, const char* r); // 解析结果串并按需压栈

// ========== lualibjava.c 导出的函数 ==========
extern int luaopen_java(lua_State* L);
extern int new_java_object_ud(lua_State* L, jobject obj);
extern jobject java_get_obj(lua_State* L, int idx);
extern jobject java_ud_to_object(lua_State* L, int idx);   // Java userdata → 新局部引用（调用方删除），否则 NULL
extern int java_table_dispatch(lua_State* L, jobject obj);   // Map/List → JavaTable，其余 → Java userdata
extern PromiseEntry* promise_find(int id);   // 调用方须持有 promise_mutex
extern void promise_remove(PromiseEntry* e); // 调用方须持有 promise_mutex

// ========== lualib_calc.c 导出的函数 ==========
extern int luaopen_calc(lua_State* L);

// ========== lua_custom_init.c 导出的函数 ==========
extern void lua_open_custom_libs(lua_State* L);

// ========== luajava.c (JNI) 导出的函数/变量 ==========
extern JavaVM* g_jvm;
extern pthread_mutex_t lua_mutex;
extern JNIEnv* getEnv(void);
extern void throwLuaError(JNIEnv* env, lua_State* L, int errCode);
extern void push_java_arg(lua_State* L, JNIEnv* env, jobject arg);
// selfIdx > 0 时，若 arg 正是栈上该位置接收者 userdata 的对象，则复用它（Java return this）；
// reused 上报是否真的复用（可传 NULL）
extern void push_java_arg_ex(lua_State* L, JNIEnv* env, jobject arg, int selfIdx, int* reused);
extern jobject lua_to_java_object(lua_State* L, JNIEnv* env, int idx);
extern void lua_state_add_ref(lua_State* L);    // lua_State 引用计数 +1
extern int  lua_state_release_ref(lua_State* L); // lua_State 引用计数 -1；返回 1 表示应 lua_close

#endif
