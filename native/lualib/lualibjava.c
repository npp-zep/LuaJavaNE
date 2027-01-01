#include "lualibjava_internal.h"
// Lua5.4.8/lualibjava.c
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include "utf8_utils.h"
#include "../compat/lj_pthread.h"
#include <jni.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>
#include <errno.h>


extern JNIEnv* getEnv();
extern int java_runAsync(lua_State* L);
extern int java_getObject(lua_State* L);
extern int java_runAsyncObj(lua_State* L);
extern int java_checkPromise(lua_State* L);
extern void dispatch_callback(lua_State* owner, int cbRef, const char* result);



typedef struct {
    jobject   obj;
    char*     methodName;
    int       isStatic;
    char*     clsName;      // 目标类名（缓存键用，可 NULL 表示调用时再解析）
} MethodLookup;

typedef struct {
    jobject arrayObj;
    jclass  elementClass;
    char    elementType;
    int     length;
} JavaArray;

typedef struct {
    lua_State* L;
    int        tableRef;
} ProxyHandler;

#define JAVACLASS_META    "Java.Class"
#define JAVAOBJECT_META   "Java.Object"
#define METHODLOOKUP_META "Java.MethodLookup"
#define JAVAARRAY_META    "Java.Array"
#define JAVATABLE_META    "Java.Table"

// ========== 前向声明 ==========
static int method_lookup_call(lua_State* L);
static int method_lookup_gc(lua_State* L);
//static int java_object_tostring(lua_State* L);
static int java_object_index(lua_State* L);
static int java_object_newindex(lua_State* L);
static int java_object_gc(lua_State* L);
static int java_object_call(lua_State* L);
static int java_class_call(lua_State* L);
static int java_class_index(lua_State* L);
static int java_class_newindex(lua_State* L);
static int java_class_tostring(lua_State* L);
static int push_boxed_object(lua_State* L, JNIEnv* env, jobject val);

// ========== 获取类名 ==========
static char* get_class_name_from_classobj(JNIEnv* env, jclass cls) {
    jclass classClass = (*env)->GetObjectClass(env, cls);
    if (!classClass || (*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        return strdup("unknown");
    }
    jmethodID getName = (*env)->GetMethodID(env, classClass, "getName", "()Ljava/lang/String;");
    if (!getName || (*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        (*env)->DeleteLocalRef(env, classClass);
        return strdup("unknown");
    }
    jstring name = (jstring)(*env)->CallObjectMethod(env, cls, getName);
    if (!name || (*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        (*env)->DeleteLocalRef(env, classClass);
        return strdup("unknown");
    }
    const char* cname = (*env)->GetStringUTFChars(env, name, NULL);
    char* result = strdup(cname ? cname : "unknown");
    (*env)->ReleaseStringUTFChars(env, name, cname);
    (*env)->DeleteLocalRef(env, name);
    (*env)->DeleteLocalRef(env, classClass);
    return result;
}

static jstring lua_check_jstring(JNIEnv* env, lua_State* L, int idx) {
    size_t len;
    const char* str = luaL_checklstring(L, idx, &len);
    return (*env)->NewStringUTF(env, str);
}

static char get_java_type_char(lua_State* L, int idx) {
    int t = lua_type(L, idx);
    switch (t) {
        case LUA_TNUMBER:
            if (lua_isinteger(L, idx)) {
                lua_Integer n = lua_tointeger(L, idx);
                if (n > 2147483647 || n < -2147483648) return 'J';
                return 'I';
            }
            return 'D';
        case LUA_TSTRING: return 'S';
        case LUA_TBOOLEAN: return 'Z';
        case LUA_TUSERDATA: {
            if (lua_getmetatable(L, idx)) {
                luaL_getmetatable(L, JAVAARRAY_META);
                int isArray = lua_rawequal(L, -1, -2);
                lua_pop(L, 2);
                if (isArray) return 'A';
            }
            return 'O';
        }
        default: return 'O';
    }
}

// ========== 创建 userdata ==========
static int new_java_class_ud(lua_State* L, jclass cls) {
    JNIEnv* env = getEnv();
    JavaUserdata* ud = (JavaUserdata*)lua_newuserdatauv(L, sizeof(JavaUserdata), 0);
    ud->obj = (*env)->NewGlobalRef(env, cls);
    ud->cls = (jclass)(*env)->NewWeakGlobalRef(env, cls);
    ud->isClass = 1;
    ud->clsName = NULL;
    luaL_getmetatable(L, JAVACLASS_META);
    lua_setmetatable(L, -2);
    return 1;
}

// 取 userdata 所代表的类名（String 字段、静态方法等用的是该名字）。
// 首次访问时才走 JNI 查询并缓存，后续成员访问直接复用，避免每次属性访问
// 都做 GetObjectClass + Class.getName + GetStringUTFChars 一串 JNI 调用。
static const char* ud_class_name(JavaUserdata* ud) {
    if (ud->clsName) return ud->clsName;
    JNIEnv* env = getEnv();
    jclass cls = ud->cls ? (jclass)(*env)->NewLocalRef(env, ud->cls) : NULL;
    if (!cls) cls = (*env)->GetObjectClass(env, ud->obj);
    ud->clsName = get_class_name_from_classobj(env, cls);
    (*env)->DeleteLocalRef(env, cls);
    return ud->clsName;
}

// ========== Java 数组包装 ==========

// 由数组的组件类型 Class 解析元素类型代码：
//   I/J/B/S = int/long/byte/short，D/F = double/float，Z = boolean，C = char，
//   T = String，A = 嵌套数组（多维），O = 其他对象
static char array_element_type_from_class(JNIEnv* env, jclass compCls) {
    if (!compCls) return 'O';
    jclass cCls = (*env)->GetObjectClass(env, compCls);
    jmethodID getName = (*env)->GetMethodID(env, cCls, "getName", "()Ljava/lang/String;");
    jstring jname = (jstring)(*env)->CallObjectMethod(env, compCls, getName);
    const char* name = (*env)->GetStringUTFChars(env, jname, NULL);
    char t = 'O';
    if      (!strcmp(name, "int"))     t = 'I';
    else if (!strcmp(name, "long"))    t = 'J';
    else if (!strcmp(name, "byte"))    t = 'B';
    else if (!strcmp(name, "short"))   t = 'S';
    else if (!strcmp(name, "double"))  t = 'D';
    else if (!strcmp(name, "float"))   t = 'F';
    else if (!strcmp(name, "boolean")) t = 'Z';
    else if (!strcmp(name, "char"))    t = 'C';
    else if (!strcmp(name, "java.lang.String")) t = 'S';
    else if (name[0] == '[')           t = 'A';
    (*env)->ReleaseStringUTFChars(env, jname, name);
    (*env)->DeleteLocalRef(env, jname);
    (*env)->DeleteLocalRef(env, cCls);
    return t;
}

// 将已有 Java 数组对象包装为 Java.Array userdata（与 java.newArray 相同的元表与元素语义）。
// arrCls 可传 NULL（内部自行获取）；传入非 NULL 时由本函数负责释放该局部引用。
static JavaArray* new_java_array_ud(lua_State* L, JNIEnv* env, jobject arrayObj, jclass arrCls) {
    jclass cls = arrCls ? arrCls : (*env)->GetObjectClass(env, arrayObj);
    jclass cCls = (*env)->GetObjectClass(env, cls);
    jmethodID getComp = (*env)->GetMethodID(env, cCls, "getComponentType", "()Ljava/lang/Class;");
    jclass compCls = (jclass)(*env)->CallObjectMethod(env, cls, getComp);
    char etype = array_element_type_from_class(env, compCls);

    JavaArray* arr = (JavaArray*)lua_newuserdatauv(L, sizeof(JavaArray), 0);
    arr->arrayObj     = (*env)->NewGlobalRef(env, arrayObj);
    arr->elementClass = compCls ? (jclass)(*env)->NewWeakGlobalRef(env, compCls) : NULL;
    arr->elementType  = etype;
    arr->length       = (*env)->GetArrayLength(env, arrayObj);

    luaL_getmetatable(L, JAVAARRAY_META);
    lua_setmetatable(L, -2);

    (*env)->DeleteLocalRef(env, compCls);
    (*env)->DeleteLocalRef(env, cCls);
    (*env)->DeleteLocalRef(env, cls);
    return arr;
}

int new_java_object_ud(lua_State* L, jobject obj) {
    if (!obj) { lua_pushnil(L); return 1; }
    JNIEnv* env = getEnv();

    jclass objCls = (*env)->GetObjectClass(env, obj);

    // 检查是否是数组
    jclass classClass = (*env)->GetObjectClass(env, objCls);
    jmethodID getName = (*env)->GetMethodID(env, classClass, "getName", "()Ljava/lang/String;");
    jstring className = (jstring)(*env)->CallObjectMethod(env, objCls, getName);
    const char* cname = (*env)->GetStringUTFChars(env, className, NULL);
    int isArray = (cname[0] == '[');
    (*env)->ReleaseStringUTFChars(env, className, cname);
    (*env)->DeleteLocalRef(env, className);
    (*env)->DeleteLocalRef(env, classClass);

    if (isArray) {
        // 统一包装为 Java.Array userdata，与 java.newArray 完全一致
        // （new_java_array_ud 内部会释放传入的 objCls 局部引用）
        new_java_array_ud(L, env, obj, objCls);
        return 1;
    }

    (*env)->DeleteLocalRef(env, objCls);

    JavaUserdata* ud = (JavaUserdata*)lua_newuserdatauv(L, sizeof(JavaUserdata), 0);

    ud->obj = (*env)->NewGlobalRef(env, obj);

    jclass objCls2 = (*env)->GetObjectClass(env, obj);
    ud->cls = (jclass)(*env)->NewWeakGlobalRef(env, objCls2);
    (*env)->DeleteLocalRef(env, objCls2);

    ud->isClass = 0;
    ud->clsName = NULL;

    luaL_getmetatable(L, JAVAOBJECT_META);
    lua_setmetatable(L, -2);
    return 1;
}

// ========== JavaTable 惰性容器 userdata ==========
// 把 Java Map/List 包装成 Lua table 惰性代理：读取/写入都实时走反射，不复制数据。
typedef struct {
    jobject  obj;
    jboolean isList;
} JavaTable;

static JavaTable* check_java_table(lua_State* L, int idx) {
    return (JavaTable*)luaL_checkudata(L, idx, JAVATABLE_META);
}

static int java_table_gc(lua_State* L) {
    JavaTable* t = check_java_table(L, 1);
    JNIEnv* env = getEnv();
    if (t && t->obj) (*env)->DeleteGlobalRef(env, t->obj);
    return 0;
}

static jint java_table_size(JNIEnv* env, jobject obj) {
    jclass cls = (*env)->GetObjectClass(env, obj);
    jmethodID mid = (*env)->GetMethodID(env, cls, "size", "()I");
    jint n = (*env)->CallIntMethod(env, obj, mid);
    (*env)->DeleteLocalRef(env, cls);
    return n;
}

// 该函数由 push_java 值转换链路调用：Map/List → JavaTable，其余 → 原 Java userdata。
// selfIdx > 0 表示这是某个方法调用的返回值，且该位置是接收者 userdata：
// 若返回的就是接收者本身（Java 里的 return this），直接复用已有 userdata，
// 既省掉 new_java_object_ud 的一串 JNI 调用与一个 global ref，也保住同一性
// （`sb:append(x) == sb` 为真，链式调用不会堆积包装对象）。
int java_table_dispatch_ex(lua_State* L, jobject obj, int selfIdx, int* reused) {
    if (reused) *reused = 0;
    if (!obj) { lua_pushnil(L); return 1; }
    JNIEnv* env = getEnv();
    jclass mapCls  = (*env)->FindClass(env, "java/util/Map");
    jclass listCls = (*env)->FindClass(env, "java/util/List");
    jboolean isList = JNI_FALSE;
    int isContainer = 0;
    if ((*env)->IsInstanceOf(env, obj, mapCls)) isContainer = 1;
    else if ((*env)->IsInstanceOf(env, obj, listCls)) { isContainer = 1; isList = JNI_TRUE; }
    (*env)->DeleteLocalRef(env, mapCls);
    (*env)->DeleteLocalRef(env, listCls);
    if (isContainer) {
        JavaTable* t = (JavaTable*)lua_newuserdatauv(L, sizeof(JavaTable), 0);
        t->obj    = (*env)->NewGlobalRef(env, obj);
        t->isList = isList;
        luaL_getmetatable(L, JAVATABLE_META);
        lua_setmetatable(L, -2);
        return 1;
    }
    if (selfIdx > 0) {
        JavaUserdata* self = (JavaUserdata*)luaL_testudata(L, selfIdx, JAVAOBJECT_META);
        if (self && self->obj && (*env)->IsSameObject(env, self->obj, obj)) {
            lua_pushvalue(L, selfIdx);
            if (reused) *reused = 1;
            return 1;
        }
    }
    return new_java_object_ud(L, obj);
}

int java_table_dispatch(lua_State* L, jobject obj) {
    return java_table_dispatch_ex(L, obj, -1, NULL);
}

// __index：只读取目标，值经 push_boxed_object 递归转换（嵌套容器自动再包成 JavaTable）
static int java_table_index(lua_State* L) {
    JavaTable* t = check_java_table(L, 1);
    JNIEnv* env = getEnv();
    if (!t || !t->obj) { lua_pushnil(L); return 1; }
    jobject result = NULL;
    if (t->isList) {
        // 非整数键（如 l.foo）不当作下标，避免 lua_tointeger 把任意值折成 0 后误读第 0 个元素
        if (!lua_isinteger(L, 2)) { lua_pushnil(L); return 1; }
        lua_Integer i = lua_tointeger(L, 2);
        // 下标 1 基（Lua 习惯，与 Java.Array 一致）：有效范围 1 .. #t。
        // 越界返回 nil：Lua 的 ipairs/pairs 终止条件依赖它。
        jint len = java_table_size(env, t->obj);
        if (i < 1 || i > len) { lua_pushnil(L); return 1; }
        jclass cls = (*env)->GetObjectClass(env, t->obj);
        jmethodID get = (*env)->GetMethodID(env, cls, "get", "(I)Ljava/lang/Object;");
        result = (*env)->CallObjectMethod(env, t->obj, get, (jint)(i - 1));
        (*env)->DeleteLocalRef(env, cls);
    } else {
        jobject key = lua_to_java_object(L, env, 2);
        jclass cls = (*env)->GetObjectClass(env, t->obj);
        jmethodID get = (*env)->GetMethodID(env, cls, "get", "(Ljava/lang/Object;)Ljava/lang/Object;");
        result = (*env)->CallObjectMethod(env, t->obj, get, key);
        (*env)->DeleteLocalRef(env, key);
        (*env)->DeleteLocalRef(env, cls);
    }
    push_boxed_object(L, env, result);
    if (result) (*env)->DeleteLocalRef(env, result);
    return 1;
}

// __newindex：写回 Java 容器（List 须为整数下标）
static int java_table_newindex(lua_State* L) {
    JavaTable* t = check_java_table(L, 1);
    JNIEnv* env = getEnv();
    if (!t || !t->obj) return luaL_error(L, "JavaTable: nil container");
    if (t->isList) {
        if (!lua_isinteger(L, 2)) return luaL_error(L, "list index must be an integer");
        lua_Integer i = lua_tointeger(L, 2);
        // List 下标 1 基：1 .. #t 覆盖（set），i == #t+1 追加（等价 Java 的 add(size, v)）
        jint len = java_table_size(env, t->obj);
        if (i < 1 || i > len + 1) {
            return luaL_error(L, "list index out of bounds: %d (size %d)", (int)i, (int)len);
        }
        jobject val = lua_to_java_object(L, env, 3);
        jclass cls = (*env)->GetObjectClass(env, t->obj);
        if (i == len + 1) {
            // 追加：l[#l+1] = v（table.insert 走的也是这条）
            jmethodID add = (*env)->GetMethodID(env, cls, "add", "(ILjava/lang/Object;)V");
            (*env)->CallVoidMethod(env, t->obj, add, (jint)len, val);
        } else {
            jmethodID set = (*env)->GetMethodID(env, cls, "set", "(ILjava/lang/Object;)Ljava/lang/Object;");
            (*env)->CallObjectMethod(env, t->obj, set, (jint)(i - 1), val);
        }
        (*env)->DeleteLocalRef(env, cls);
        if (val) (*env)->DeleteLocalRef(env, val);
        return 0;
    }
    jobject key = lua_to_java_object(L, env, 2);
    jobject val = lua_to_java_object(L, env, 3);
    jclass cls = (*env)->GetObjectClass(env, t->obj);
    jmethodID put = (*env)->GetMethodID(env, cls, "put", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;");
    (*env)->CallObjectMethod(env, t->obj, put, key, val);
    (*env)->DeleteLocalRef(env, cls);
    if (key) (*env)->DeleteLocalRef(env, key);
    if (val) (*env)->DeleteLocalRef(env, val);
    return 0;
}

// __len：map.size() / list.size()
static int java_table_len(lua_State* L) {
    JavaTable* t = check_java_table(L, 1);
    JNIEnv* env = getEnv();
    lua_pushinteger(L, (t && t->obj) ? java_table_size(env, t->obj) : 0);
    return 1;
}

// __pairs 的 next 闭包：用 upvalue 维护序号游标递推键值，避免长期持有 Java 引用。
// 泛型 for 第二次起会把上一个键（可能是任意类型）作为 control 传入，故不依赖 control，
// 而在闭包 upvalue 中保存当前序号。闭包实例在一个 for 循环内复用，可安全增量。
static int java_table_pairs_next(lua_State* L) {
    JNIEnv* env = getEnv();
    int numkeys = (int)lua_tointeger(L, lua_upvalueindex(2));
    int isList  = (int)lua_tointeger(L, lua_upvalueindex(3));
    int cur = (int)lua_tointeger(L, lua_upvalueindex(1)); // 1-based 序号游标
    if (cur > numkeys) return 0;

    // 递增游标（写入 upvalue，跨调用持久）
    lua_pushinteger(L, cur + 1);
    lua_copy(L, -1, lua_upvalueindex(1));
    lua_pop(L, 1);

    JavaTable* t = check_java_table(L, 1);
    if (!t || !t->obj) return luaL_error(L, "JavaTable: nil container");
    if (isList) {
        // 键 1 基，与下标一致（第 cur 个元素的键就是 cur）
        lua_pushinteger(L, cur);
        jclass cls = (*env)->GetObjectClass(env, t->obj);
        jmethodID get = (*env)->GetMethodID(env, cls, "get", "(I)Ljava/lang/Object;");
        jobject v = (*env)->CallObjectMethod(env, t->obj, get, (jint)(cur - 1));
        (*env)->DeleteLocalRef(env, cls);
        push_boxed_object(L, env, v);
        if (v) (*env)->DeleteLocalRef(env, v);
        return 2;
    }
    // Map：现取 keySet 数组的第 cur 个键
    jclass mapCls = (*env)->GetObjectClass(env, t->obj);
    jmethodID keySet = (*env)->GetMethodID(env, mapCls, "keySet", "()Ljava/util/Set;");
    jobject set = (*env)->CallObjectMethod(env, t->obj, keySet);
    jclass collCls = (*env)->FindClass(env, "java/util/Collection");
    jmethodID toArray = (*env)->GetMethodID(env, collCls, "toArray", "()[Ljava/lang/Object;");
    jobjectArray keys = (jobjectArray)(*env)->CallObjectMethod(env, set, toArray);
    (*env)->DeleteLocalRef(env, set);
    (*env)->DeleteLocalRef(env, collCls);
    jobject k = (*env)->GetObjectArrayElement(env, keys, (jsize)(cur - 1));
    jmethodID get = (*env)->GetMethodID(env, mapCls, "get", "(Ljava/lang/Object;)Ljava/lang/Object;");
    jobject v = (*env)->CallObjectMethod(env, t->obj, get, k);
    push_boxed_object(L, env, k);       // key
    push_boxed_object(L, env, v);       // value
    (*env)->DeleteLocalRef(env, k);
    if (v) (*env)->DeleteLocalRef(env, v);
    (*env)->DeleteLocalRef(env, keys);
    (*env)->DeleteLocalRef(env, mapCls);
    return 2;
}

// __pairs：返回 (next, t, 0)，next 闭包含 3 个 upvalue（序号游标、键数、是否 List）
static int java_table_pairs(lua_State* L) {
    JavaTable* t = check_java_table(L, 1);
    JNIEnv* env = getEnv();
    int numkeys = (t && t->obj) ? java_table_size(env, t->obj) : 0;
    lua_pushinteger(L, 1);    // upvalue[1]: 序号游标（1-based）
    lua_pushinteger(L, numkeys);
    lua_pushinteger(L, t && t->isList ? 1 : 0);
    lua_pushcclosure(L, java_table_pairs_next, 3);
    lua_pushvalue(L, 1);        // state = t
    lua_pushinteger(L, 0);      // 起点 control（初值，next 内部已改用 upvalue）
    return 3;
}

// clsName：目标类名（调用方通常已有缓存，避免调用时再查一遍），可为 NULL
static int new_method_lookup(lua_State* L, jobject obj, const char* name, int isStatic,
                             const char* clsName) {
    JNIEnv* env = getEnv();
    MethodLookup* ml = (MethodLookup*)lua_newuserdatauv(L, sizeof(MethodLookup), 0);
    ml->obj        = (*env)->NewGlobalRef(env, obj);
    ml->methodName = strdup(name);
    ml->isStatic   = isStatic;
    ml->clsName    = clsName ? strdup(clsName) : NULL;
    luaL_getmetatable(L, METHODLOOKUP_META);
    lua_setmetatable(L, -2);
    return 1;
}

// ================== JNI 元数据缓存 ==================
// 缓存 jmethodID、反射重载解析结果、jfieldID 以及“类是否含某方法”的判断，
// 避免每次属性访问/方法调用都走反射扫描（getMethods/getFields）或重复 Get*ID。
// 键为字符串（类名|成员名|参数形状），不持有 jclass 局部引用；方法缓存额外保存
// 目标类的 global ref，静态调用需要它。缓存是进程级、只增不减，超过上限整体清空。

#define META_CACHE_BUCKETS 1024
#define META_CACHE_LIMIT   8192

enum { MC_METHOD = 1, MC_REFLECT, MC_FIELD, MC_HASMETHOD };

typedef struct MetaCacheEntry {
    struct MetaCacheEntry* next;
    unsigned long hash;
    int   kind;
    char* key;
    // MC_METHOD
    jmethodID mid;
    jobject   ownerRef;
    int       isStatic;
    int       nparams;
    char      ret;
    char      params[16];
    // MC_REFLECT
    jobject   execRef;
    jsize     execCount;
    // MC_FIELD / MC_HASMETHOD
    int     found;
    jfieldID fid;
    char    fsig[96];
    // MC_METHOD / MC_REFLECT：返回值是否为接收者本身（Java 的 return this）
    //   0 = 尚未观测到，1 = 上次确实复用了接收者 userdata，-1 = 上次不是
    // 由实际调用结果反推（只有真的走了复用分支才记 1），因此 1 一定意味着
    // 该返回值不会被转成 String/数字/布尔/容器，可以安全地跳过整条转换链。
    int     retThis;
} MetaCacheEntry;

static MetaCacheEntry* meta_buckets[META_CACHE_BUCKETS];
static int             meta_count;
static pthread_mutex_t meta_mutex = PTHREAD_MUTEX_INITIALIZER;

static unsigned long meta_hash(const char* s) {
    unsigned long h = 1469598103934665603UL;
    for (; *s; s++) { h ^= (unsigned char)*s; h *= 1099511628211UL; }
    return h;
}

static void meta_release(JNIEnv* env, MetaCacheEntry* e) {
    if (e->ownerRef) (*env)->DeleteGlobalRef(env, e->ownerRef);
    if (e->execRef)  (*env)->DeleteGlobalRef(env, e->execRef);
    free(e->key);
    free(e);
}

static void meta_clear_locked(JNIEnv* env) {
    for (int i = 0; i < META_CACHE_BUCKETS; i++) {
        MetaCacheEntry* e = meta_buckets[i];
        while (e) {
            MetaCacheEntry* next = e->next;
            meta_release(env, e);
            e = next;
        }
        meta_buckets[i] = NULL;
    }
    meta_count = 0;
}

static MetaCacheEntry* meta_find_locked(int kind, const char* key, unsigned long h) {
    for (MetaCacheEntry* e = meta_buckets[h % META_CACHE_BUCKETS]; e; e = e->next) {
        if (e->kind == kind && e->hash == h && strcmp(e->key, key) == 0) return e;
    }
    return NULL;
}

static MetaCacheEntry* meta_insert_locked(JNIEnv* env, int kind, const char* key, unsigned long h) {
    if (meta_count >= META_CACHE_LIMIT) meta_clear_locked(env);
    MetaCacheEntry* e = (MetaCacheEntry*)calloc(1, sizeof(MetaCacheEntry));
    if (!e) return NULL;
    e->key = strdup(key);
    if (!e->key) { free(e); return NULL; }
    e->kind = kind;
    e->hash = h;
    int b = (int)(h % META_CACHE_BUCKETS);
    e->next = meta_buckets[b];
    meta_buckets[b] = e;
    meta_count++;
    return e;
}

// 快速拼接缓存键：parts 依次拷贝，末尾追加一个整数（无意义时传 0）。
// 成员访问/调用每次都会执行，因此不用 snprintf（其格式解析开销在热路径上可测）。
static int meta_key(char* buf, size_t cap, const char* const* parts, int nparts, int num) {
    size_t k = 0;
    for (int i = 0; i < nparts; i++) {
        size_t l = strlen(parts[i]);
        if (k + l + 1 > cap) return 0;
        memcpy(buf + k, parts[i], l);
        k += l;
    }
    char tmp[12];
    int n = 0;
    unsigned u = (num < 0) ? (unsigned)(-(long)num) : (unsigned)num;
    do { tmp[n++] = (char)('0' + u % 10); u /= 10; } while (u);
    if (num < 0) tmp[n++] = '-';
    if (k + (size_t)n + 1 > cap) return 0;
    while (n) buf[k++] = tmp[--n];
    buf[k] = 0;
    return 1;
}

// 方法缓存：命中返回 1。owner 非 NULL 时写回静态调用目标类的新局部引用（调用方释放）；
// 实例调用不需要目标类，传 NULL 可省掉一次 NewLocalRef/DeleteLocalRef。
// retThis 写回该条目“返回值是否为接收者本身”的观测结果（0 未知 / 1 是 / -1 否）。
static int meta_get_method(JNIEnv* env, const char* key, jmethodID* mid, jobject* owner,
                           int* isStatic, char* ret, char* params, int* nparams,
                           int* retThis) {
    unsigned long h = meta_hash(key);
    int hit = 0;
    pthread_mutex_lock(&meta_mutex);
    MetaCacheEntry* e = meta_find_locked(MC_METHOD, key, h);
    if (e) {
        *mid = e->mid;
        *isStatic = e->isStatic;
        *ret = e->ret;
        *nparams = e->nparams;
        if (params) memcpy(params, e->params, sizeof(e->params));
        if (owner) *owner = e->ownerRef ? (*env)->NewLocalRef(env, e->ownerRef) : NULL;
        if (retThis) *retThis = e->retThis;
        hit = 1;
    }
    pthread_mutex_unlock(&meta_mutex);
    return hit;
}

// 记录“该方法返回的就是接收者本身”的观测结论。只写已存在的条目（由 put 建立），
// 找不到条目时静默忽略：这说明本次调用没有缓存（如参数过多），标志也就没有意义。
static void meta_set_ret_this(const char* key, int kind, int v) {
    unsigned long h = meta_hash(key);
    pthread_mutex_lock(&meta_mutex);
    MetaCacheEntry* e = meta_find_locked(kind, key, h);
    if (e) e->retThis = v;
    pthread_mutex_unlock(&meta_mutex);
}

static void meta_put_method(JNIEnv* env, const char* key, jmethodID mid, jclass owner,
                            int isStatic, char ret, const char* params, int nparams) {
    unsigned long h = meta_hash(key);
    pthread_mutex_lock(&meta_mutex);
    MetaCacheEntry* e = meta_find_locked(MC_METHOD, key, h);
    if (!e) {
        e = meta_insert_locked(env, MC_METHOD, key, h);
        if (e) {
            e->mid = mid;
            e->isStatic = isStatic;
            e->ret = ret;
            e->nparams = nparams;
            if (params && nparams > 0)
                memcpy(e->params, params, (size_t)(nparams < 16 ? nparams : 16));
            e->ownerRef = owner ? (*env)->NewGlobalRef(env, owner) : NULL;
        }
    }
    pthread_mutex_unlock(&meta_mutex);
}

// 负条目：确认该“类名+方法名+参数形状+分派模式”在快速路径下没有匹配（只能走反射）。
// 混合形状需要隐式提升时常常枚举完 4^nargs 个组合仍无解，若不记住这个结论，
// 每次调用都会重新枚举一遍（每次失败还带一次 Java 异常抛出与清除）。
static void meta_put_method_none(JNIEnv* env, const char* key) {
    unsigned long h = meta_hash(key);
    pthread_mutex_lock(&meta_mutex);
    MetaCacheEntry* e = meta_find_locked(MC_METHOD, key, h);
    if (!e) {
        e = meta_insert_locked(env, MC_METHOD, key, h);
        if (e) { e->mid = NULL; e->found = 0; }
    }
    pthread_mutex_unlock(&meta_mutex);
}

// 反射解析缓存：返回 Method/Constructor 的新 global 引用（调用方按原逻辑 DeleteGlobalRef）；
// retThis 同上（仅方法条目有意义，构造器恒为 0）
static jobject meta_get_reflect(JNIEnv* env, const char* key, jsize* count, int* retThis) {
    unsigned long h = meta_hash(key);
    jobject ref = NULL;
    pthread_mutex_lock(&meta_mutex);
    MetaCacheEntry* e = meta_find_locked(MC_REFLECT, key, h);
    if (e && e->execRef) {
        ref = (*env)->NewGlobalRef(env, e->execRef);
        *count = e->execCount;
        if (retThis) *retThis = e->retThis;
    }
    pthread_mutex_unlock(&meta_mutex);
    return ref;
}

static void meta_put_reflect(JNIEnv* env, const char* key, jobject exec, jsize count) {
    unsigned long h = meta_hash(key);
    pthread_mutex_lock(&meta_mutex);
    MetaCacheEntry* e = meta_find_locked(MC_REFLECT, key, h);
    if (!e) {
        e = meta_insert_locked(env, MC_REFLECT, key, h);
        if (e) {
            e->execRef = (*env)->NewGlobalRef(env, exec);
            e->execCount = count;
        }
    }
    pthread_mutex_unlock(&meta_mutex);
}

// 字段缓存：命中返回 1；fid 为 NULL 表示“已确认不存在”，sig 写回命中签名
static int meta_get_field(JNIEnv* env, const char* key, jfieldID* fid, char* sig, size_t cap) {
    (void)env;
    unsigned long h = meta_hash(key);
    int hit = 0;
    pthread_mutex_lock(&meta_mutex);
    MetaCacheEntry* e = meta_find_locked(MC_FIELD, key, h);
    if (e) {
        *fid = e->fid;
        if (sig && cap > 0) {
            strncpy(sig, e->fsig, cap - 1);
            sig[cap - 1] = 0;
        }
        hit = 1;
    }
    pthread_mutex_unlock(&meta_mutex);
    return hit;
}

// 字段缓存：key 由调用方拼接。owner 为字段所属类，缓存持有它的 global ref：
// jfieldID 在类被卸载后失效，持有类引用可保证条目生命周期内 ID 一直有效。
static void meta_put_field(JNIEnv* env, const char* key, jclass owner, jfieldID fid, const char* sig) {
    unsigned long h = meta_hash(key);
    pthread_mutex_lock(&meta_mutex);
    MetaCacheEntry* e = meta_find_locked(MC_FIELD, key, h);
    if (!e) {
        e = meta_insert_locked(env, MC_FIELD, key, h);
        if (e) {
            e->fid = fid;
            e->found = fid ? 1 : 0;
            e->ownerRef = owner ? (*env)->NewGlobalRef(env, owner) : NULL;
            if (sig) {
                strncpy(e->fsig, sig, sizeof(e->fsig) - 1);
                e->fsig[sizeof(e->fsig) - 1] = 0;
            }
        }
    }
    pthread_mutex_unlock(&meta_mutex);
}

static int meta_get_hasmethod(JNIEnv* env, const char* key, int* found) {
    (void)env;
    unsigned long h = meta_hash(key);
    int hit = 0;
    pthread_mutex_lock(&meta_mutex);
    MetaCacheEntry* e = meta_find_locked(MC_HASMETHOD, key, h);
    if (e) { *found = e->found; hit = 1; }
    pthread_mutex_unlock(&meta_mutex);
    return hit;
}

static void meta_put_hasmethod(JNIEnv* env, const char* key, int found) {
    unsigned long h = meta_hash(key);
    pthread_mutex_lock(&meta_mutex);
    MetaCacheEntry* e = meta_find_locked(MC_HASMETHOD, key, h);
    if (!e) {
        e = meta_insert_locked(env, MC_HASMETHOD, key, h);
        if (e) e->found = found;
    }
    pthread_mutex_unlock(&meta_mutex);
}

// 快速路径参数形状：与 get_java_type_char 完全一致（整数区分 int/long），
// 因为重载组合只取决于这些字符，与具体值无关。
static void fast_shape(lua_State* L, int start, int nargs, char* out, size_t cap) {
    size_t k = 0;
    for (int i = 0; i < nargs && k + 1 < cap; i++) {
        int idx = start + i;
        char c;
        switch (lua_type(L, idx)) {
            case LUA_TNUMBER:
                if (!lua_isinteger(L, idx)) {
                    c = 'D';
                } else {
                    lua_Integer n = lua_tointeger(L, idx);
                    c = (n > 2147483647LL || n < -2147483648LL) ? 'J' : 'I';
                }
                break;
            case LUA_TSTRING:  c = 'S'; break;
            case LUA_TBOOLEAN: c = 'Z'; break;
            case LUA_TUSERDATA: {
                c = 'O';
                if (lua_getmetatable(L, idx)) {
                    luaL_getmetatable(L, JAVAARRAY_META);
                    if (lua_rawequal(L, -1, -2)) c = 'A';
                    lua_pop(L, 2);
                }
                break;
            }
            default: c = 'O'; break;
        }
        out[k++] = c;
    }
    out[k] = 0;
}

// 反射评分依赖取值范围与 userdata 运行时类，因此形状编码必须是“值类”：
// 整数用 4 位掩码（fits byte/short/int/char），userdata 带类名。
static void reflect_shape(JNIEnv* env, lua_State* L, int start, int nargs, char* out, size_t cap) {
    size_t k = 0;
    for (int i = 0; i < nargs && k + 2 < cap; i++) {
        int idx = start + i;
        switch (lua_type(L, idx)) {
            case LUA_TNIL:     out[k++] = 'n'; break;
            case LUA_TBOOLEAN: out[k++] = 'z'; break;
            case LUA_TSTRING:  out[k++] = 's'; break;
            case LUA_TTABLE:   out[k++] = 't'; break;
            case LUA_TNUMBER: {
                if (!lua_isinteger(L, idx)) { out[k++] = 'd'; break; }
                lua_Integer n = lua_tointeger(L, idx);
                int m = 0;
                if (n >= -128 && n <= 127) m |= 1;
                if (n >= -32768 && n <= 32767) m |= 2;
                if (n >= -2147483648LL && n <= 2147483647LL) m |= 4;
                if (n >= 0 && n <= 65535) m |= 8;
                out[k++] = (char)('a' + m);
                break;
            }
            case LUA_TUSERDATA: {
                jobject o = NULL;
                JavaUserdata* ud = (JavaUserdata*)luaL_testudata(L, idx, JAVAOBJECT_META);
                if (ud) o = ud->obj;
                else {
                    JavaArray* ar = (JavaArray*)luaL_testudata(L, idx, JAVAARRAY_META);
                    if (ar) o = ar->arrayObj;
                }
                out[k++] = 'o';
                if (o) {
                    jclass c = (*env)->GetObjectClass(env, o);
                    char* cn = get_class_name_from_classobj(env, c);
                    (*env)->DeleteLocalRef(env, c);
                    int l = snprintf(out + k, cap - k, "%u:%s", (unsigned)strlen(cn), cn);
                    free(cn);
                    if (l > 0 && (size_t)l < cap - k) k += (size_t)l;
                    else k = cap - 1;
                }
                break;
            }
            default: out[k++] = 'x'; break;
        }
    }
    out[k] = 0;
}

// ========== 反射工具：类型映射与装箱 ==========

// Java Class -> JNI 类型字符。约定：String 引用返回 'S'，short 基本类型返回 't'，
// byte 返回 'B'，char 返回 'C'，其余引用类型返回 'L'。
static char java_class_to_type_char(JNIEnv* env, jclass cls) {
    jclass classCls = (*env)->GetObjectClass(env, cls);
    jmethodID isPrim = (*env)->GetMethodID(env, classCls, "isPrimitive", "()Z");
    jmethodID getName = (*env)->GetMethodID(env, classCls, "getName", "()Ljava/lang/String;");
    if ((*env)->CallBooleanMethod(env, cls, isPrim)) {
        jstring nm = (jstring)(*env)->CallObjectMethod(env, cls, getName);
        const char* c = (*env)->GetStringUTFChars(env, nm, NULL);
        char r;
        switch (c[0]) {
            case 'v': r = 'V'; break;
            case 'i': r = 'I'; break;
            case 'l': r = 'J'; break;
            case 'd': r = 'D'; break;
            case 'f': r = 'F'; break;
            case 'b': r = (c[1] == 'o') ? 'Z' : 'B'; break;
            case 'c': r = 'C'; break;
            case 's': r = 't'; break; // short 与 String 区分
            default:  r = 'O';
        }
        (*env)->ReleaseStringUTFChars(env, nm, c);
        (*env)->DeleteLocalRef(env, nm);
        (*env)->DeleteLocalRef(env, classCls);
        return r;
    }
    jclass strCls = (*env)->FindClass(env, "java/lang/String");
    jboolean isStr = (*env)->IsInstanceOf(env, cls, strCls);
    (*env)->DeleteLocalRef(env, strCls);
    (*env)->DeleteLocalRef(env, classCls);
    return isStr ? 'S' : 'L';
}

// 重载解析打分：返回候选形参类 pc 与 Lua 值 idx 的匹配分值（越小越优），-1 表示不兼容。
// 区分精确基本类型、装箱、以及"引用形参能否承接 Lua 装箱值"：整数装箱为 Integer 时，
// 祖先/接口可承接（Object/Number），而 StringBuffer/StringBuilder 等无关引用类判为不兼容，
// 杜绝 append(5) 错配到 append(StringBuffer) 造成 JVM SIGSEGV。
static int lua_score_with_class(JNIEnv* env, lua_State* L, int idx, jclass pc) {
    char t = java_class_to_type_char(env, pc);
    int lt = lua_type(L, idx);
    switch (t) {
        case 'Z': return lt == LUA_TBOOLEAN ? 0 : -1;
        case 'S': return lt == LUA_TSTRING ? 0 : -1;
        case 'I': case 'J': case 't': case 'B': case 'F': case 'D': case 'C': {
            if (lt != LUA_TNUMBER) return -1;
            if (!lua_isinteger(L, idx)) {
                // 小数：double 精确，其次 float；int/long/short/byte/char 视为弱兼容
                return t == 'D' ? 0 : (t == 'F' ? 1 : 6);
            }
            lua_Integer n = lua_tointeger(L, idx);
            int fitsI   = (n >= -2147483648LL && n <= 2147483647LL);
            int fitsS   = (n >= -32768LL && n <= 32767LL);
            int fitsB   = (n >= -128LL && n <= 127LL);
            int fitsC   = (n >= 0LL && n <= 65535LL);
            switch (t) {
                case 'I': return fitsI ? 0 : -1;   // 不越界精确 int；越界则不可能匹配 append(int)
                case 'J': return fitsI ? 2 : 0;    // 大整数只能落到 long（0 最佳）
                case 't': return fitsS ? 3 : -1;
                case 'B': return fitsB ? 4 : -1;
                case 'F': return 5;
                case 'D': return 6;
                default:  return fitsC ? 7 : -1;    /* char */
            }
        }
        default: { // 'L' / '[' 引用类型
            if (lt == LUA_TUSERDATA) {
                JavaUserdata* ud = (JavaUserdata*)luaL_testudata(L, idx, JAVAOBJECT_META);
                if (ud && (*env)->IsInstanceOf(env, ud->obj, pc)) return 0;
                JavaArray* arr = (JavaArray*)luaL_testudata(L, idx, JAVAARRAY_META);
                if (arr && (*env)->IsInstanceOf(env, arr->arrayObj, pc)) return 0;
                return -1;
            }
            if (lt == LUA_TTABLE) {
                // Lua table 惰性桥：精配 LuaTable（0），其次 Object（4）
                jclass luatableCls = (*env)->FindClass(env, "com/luajava/LuaTable");
                jclass objCls = (*env)->FindClass(env, "java/lang/Object");
                jclass classCls = (*env)->FindClass(env, "java/lang/Class");
                jmethodID assignFrom = classCls
                    ? (*env)->GetMethodID(env, classCls, "isAssignableFrom", "(Ljava/lang/Class;)Z")
                    : NULL;
                jclass mapCls   = (*env)->FindClass(env, "java/util/Map");
                jclass collCls  = (*env)->FindClass(env, "java/util/Collection");
                int score = -1;
                if (assignFrom && (*env)->CallBooleanMethod(env, pc, assignFrom, luatableCls))
                    score = ((*env)->IsSameObject(env, pc, luatableCls)) ? 0
                          : ((*env)->IsSameObject(env, pc, objCls)) ? 4 : 2;
                else if (assignFrom &&
                         ( (*env)->CallBooleanMethod(env, pc, assignFrom, mapCls) ||
                           (*env)->CallBooleanMethod(env, pc, assignFrom, collCls) ) )
                    score = 5; // Map/List/Collection 可由惰性容器代理承接
                (*env)->DeleteLocalRef(env, luatableCls);
                (*env)->DeleteLocalRef(env, objCls);
                (*env)->DeleteLocalRef(env, mapCls);
                (*env)->DeleteLocalRef(env, collCls);
                if (classCls) (*env)->DeleteLocalRef(env, classCls);
                return score;
            }
            if (lt != LUA_TNUMBER && lt != LUA_TSTRING && lt != LUA_TBOOLEAN) return -1;
            jclass boxCls = NULL;
            if (lt == LUA_TNUMBER) {
                if (lua_isinteger(L, idx)) {
                    lua_Integer n = lua_tointeger(L, idx);
                    boxCls = (n >= -2147483648LL && n <= 2147483647LL)
                        ? (*env)->FindClass(env, "java/lang/Integer")
                        : (*env)->FindClass(env, "java/lang/Long");
                } else boxCls = (*env)->FindClass(env, "java/lang/Double");
            } else if (lt == LUA_TSTRING) boxCls = (*env)->FindClass(env, "java/lang/String");
            else boxCls = (*env)->FindClass(env, "java/lang/Boolean");
            if (!boxCls) return -1;

            jclass classCls = (*env)->FindClass(env, "java/lang/Class");
            jmethodID assignFrom = classCls
                ? (*env)->GetMethodID(env, classCls, "isAssignableFrom", "(Ljava/lang/Class;)Z")
                : NULL;
            int result = -1;
            if (assignFrom && (*env)->CallBooleanMethod(env, pc, assignFrom, boxCls)) {
                jclass objCls = (*env)->FindClass(env, "java/lang/Object");
                if ((*env)->IsSameObject(env, pc, boxCls)) result = 1;        // 精确包装类
                else if ((*env)->IsSameObject(env, pc, objCls)) result = 4;   // Object
                else result = 2;                                               // Number/接口等可承接
                (*env)->DeleteLocalRef(env, objCls);
            }
            if (classCls) (*env)->DeleteLocalRef(env, classCls);
            (*env)->DeleteLocalRef(env, boxCls);
            return result;
        }
    }
}

// 按 Lua 值的实际类型把其装箱成 Java 引用对象（目标形参为引用类型 Object/接口/包装类时使用）。
// 返回局部引用，调用方必须 DeleteLocalRef；无法装箱（如 nil）返回 NULL。
static jobject box_arg_object(JNIEnv* env, lua_State* L, int idx) {
    int lt = lua_type(L, idx);
    if (lt == LUA_TUSERDATA) {
        JavaUserdata* ud = (JavaUserdata*)luaL_testudata(L, idx, JAVAOBJECT_META);
        if (ud) return (*env)->NewLocalRef(env, ud->obj);
        JavaArray* arr = (JavaArray*)luaL_testudata(L, idx, JAVAARRAY_META);
        if (arr) return (*env)->NewLocalRef(env, arr->arrayObj);
        return NULL;
    }
    if (lt == LUA_TSTRING) {
        size_t len; const char* s = luaL_checklstring(L, idx, &len);
        return utf8_to_jstring(env, s, len);
    }
    if (lt == LUA_TNUMBER) {
        jclass boxCls; jmethodID valueOf;
        if (lua_isinteger(L, idx)) {
            lua_Integer n = lua_tointeger(L, idx);
            if (n >= -2147483648LL && n <= 2147483647LL) {
                boxCls = (*env)->FindClass(env, "java/lang/Integer");
                valueOf = (*env)->GetStaticMethodID(env, boxCls, "valueOf", "(I)Ljava/lang/Integer;");
                return (*env)->CallStaticObjectMethod(env, boxCls, valueOf, (jint)n);
            }
            boxCls = (*env)->FindClass(env, "java/lang/Long");
            valueOf = (*env)->GetStaticMethodID(env, boxCls, "valueOf", "(J)Ljava/lang/Long;");
            return (*env)->CallStaticObjectMethod(env, boxCls, valueOf, (jlong)n);
        }
        boxCls = (*env)->FindClass(env, "java/lang/Double");
        valueOf = (*env)->GetStaticMethodID(env, boxCls, "valueOf", "(D)Ljava/lang/Double;");
        return (*env)->CallStaticObjectMethod(env, boxCls, valueOf, (jdouble)lua_tonumber(L, idx));
    }
    if (lt == LUA_TBOOLEAN) {
        jclass boxCls = (*env)->FindClass(env, "java/lang/Boolean");
        jmethodID valueOf = (*env)->GetStaticMethodID(env, boxCls, "valueOf", "(Z)Ljava/lang/Boolean;");
        return (*env)->CallStaticObjectMethod(env, boxCls, valueOf, (jboolean)lua_toboolean(L, idx));
    }
    if (lt == LUA_TTABLE) {
        // 惰性活引用：不复制，仅保存注册表引用，构造 LuaTable Java 对象
        lua_pushvalue(L, idx);
        int ref = luaL_ref(L, LUA_REGISTRYINDEX);
        lua_state_add_ref(L); // 该 LuaTable 占用状态的一个引用
        lua_pushstring(L, "luajava_stateptr");
        lua_rawget(L, LUA_REGISTRYINDEX);
        jlong statePtr = (jlong)lua_tointeger(L, -1);
        lua_pop(L, 1);
        jclass cls = (*env)->FindClass(env, "com/luajava/LuaTable");
        jmethodID ctor = (*env)->GetMethodID(env, cls, "<init>", "(JI)V");
        jobject obj = (*env)->NewObject(env, cls, ctor, statePtr, (jint)ref);
        (*env)->DeleteLocalRef(env, cls);
        return obj;
    }
    return NULL;
}

// 按目标参数类型把 Lua 值装箱成 Java 对象，返回局部引用（调用方负责 DeleteLocalRef）
static jobject box_arg_for_class(JNIEnv* env, lua_State* L, int idx, jclass pcls) {
    char t = java_class_to_type_char(env, pcls);
    int lt = lua_type(L, idx);
    jclass boxCls; jmethodID valueOf;
    switch (t) {
        case 'I':
            boxCls = (*env)->FindClass(env, "java/lang/Integer");
            valueOf = (*env)->GetStaticMethodID(env, boxCls, "valueOf", "(I)Ljava/lang/Integer;");
            return (*env)->CallStaticObjectMethod(env, boxCls, valueOf, (jint)lua_tointeger(L, idx));
        case 'J':
            boxCls = (*env)->FindClass(env, "java/lang/Long");
            valueOf = (*env)->GetStaticMethodID(env, boxCls, "valueOf", "(J)Ljava/lang/Long;");
            return (*env)->CallStaticObjectMethod(env, boxCls, valueOf, (jlong)lua_tointeger(L, idx));
        case 'D':
            boxCls = (*env)->FindClass(env, "java/lang/Double");
            valueOf = (*env)->GetStaticMethodID(env, boxCls, "valueOf", "(D)Ljava/lang/Double;");
            return (*env)->CallStaticObjectMethod(env, boxCls, valueOf, (jdouble)lua_tonumber(L, idx));
        case 'F':
            boxCls = (*env)->FindClass(env, "java/lang/Float");
            valueOf = (*env)->GetStaticMethodID(env, boxCls, "valueOf", "(F)Ljava/lang/Float;");
            return (*env)->CallStaticObjectMethod(env, boxCls, valueOf, (jfloat)lua_tonumber(L, idx));
        case 'Z':
            boxCls = (*env)->FindClass(env, "java/lang/Boolean");
            valueOf = (*env)->GetStaticMethodID(env, boxCls, "valueOf", "(Z)Ljava/lang/Boolean;");
            return (*env)->CallStaticObjectMethod(env, boxCls, valueOf, (jboolean)lua_toboolean(L, idx));
        case 'B':
            boxCls = (*env)->FindClass(env, "java/lang/Byte");
            valueOf = (*env)->GetStaticMethodID(env, boxCls, "valueOf", "(B)Ljava/lang/Byte;");
            return (*env)->CallStaticObjectMethod(env, boxCls, valueOf, (jbyte)lua_tointeger(L, idx));
        case 't':
            boxCls = (*env)->FindClass(env, "java/lang/Short");
            valueOf = (*env)->GetStaticMethodID(env, boxCls, "valueOf", "(S)Ljava/lang/Short;");
            return (*env)->CallStaticObjectMethod(env, boxCls, valueOf, (jshort)lua_tointeger(L, idx));
        case 'C': {
            jchar ch = lua_to_java_char(L, idx);
            boxCls = (*env)->FindClass(env, "java/lang/Character");
            jmethodID ctor = (*env)->GetMethodID(env, boxCls, "<init>", "(C)V");
            return (*env)->NewObject(env, boxCls, ctor, ch);
        }
        case 'S': {
            size_t len; const char* s = luaL_checklstring(L, idx, &len);
            return utf8_to_jstring(env, s, len);
        }
        default: // 'L' 引用类型
            return box_arg_object(env, L, idx);
        }
    }

// 把 Java 对象（含装箱对象）转换为 Lua 值压栈，返回压入个数。
// selfIdx 语义同 push_java_arg_ex：仅在最终落到“普通对象 userdata”时才复用接收者，
// reused 上报是否真的复用了（供调用方回写“返回 this”标志）。
static int push_boxed_object_ex(lua_State* L, JNIEnv* env, jobject val, int selfIdx, int* reused) {
    if (reused) *reused = 0;
    if (!val) { lua_pushnil(L); return 1; }
    jclass ocls = (*env)->GetObjectClass(env, val);
    jclass strCls = (*env)->FindClass(env, "java/lang/String");
    if ((*env)->IsInstanceOf(env, val, strCls)) {
        lua_push_java_string(L, env, (jstring)val);
    } else if ((*env)->IsInstanceOf(env, val, (*env)->FindClass(env, "java/lang/Integer"))) {
        jmethodID m = (*env)->GetMethodID(env, ocls, "intValue", "()I");
        lua_pushinteger(L, (*env)->CallIntMethod(env, val, m));
    } else if ((*env)->IsInstanceOf(env, val, (*env)->FindClass(env, "java/lang/Long"))) {
        jmethodID m = (*env)->GetMethodID(env, ocls, "longValue", "()J");
        lua_pushinteger(L, (lua_Integer)(*env)->CallLongMethod(env, val, m));
    } else if ((*env)->IsInstanceOf(env, val, (*env)->FindClass(env, "java/lang/Double"))) {
        jmethodID m = (*env)->GetMethodID(env, ocls, "doubleValue", "()D");
        lua_pushnumber(L, (*env)->CallDoubleMethod(env, val, m));
    } else if ((*env)->IsInstanceOf(env, val, (*env)->FindClass(env, "java/lang/Float"))) {
        jmethodID m = (*env)->GetMethodID(env, ocls, "floatValue", "()F");
        lua_pushnumber(L, (*env)->CallFloatMethod(env, val, m));
    } else if ((*env)->IsInstanceOf(env, val, (*env)->FindClass(env, "java/lang/Boolean"))) {
        jmethodID m = (*env)->GetMethodID(env, ocls, "booleanValue", "()Z");
        lua_pushboolean(L, (*env)->CallBooleanMethod(env, val, m));
    } else if ((*env)->IsInstanceOf(env, val, (*env)->FindClass(env, "java/lang/Short"))) {
        jmethodID m = (*env)->GetMethodID(env, ocls, "shortValue", "()S");
        char buf[16]; snprintf(buf, sizeof(buf), "%d", (int)(*env)->CallShortMethod(env, val, m));
        lua_pushinteger(L, atoll(buf));
    } else if ((*env)->IsInstanceOf(env, val, (*env)->FindClass(env, "java/lang/Byte"))) {
        jmethodID m = (*env)->GetMethodID(env, ocls, "byteValue", "()B");
        lua_pushinteger(L, (jbyte)(*env)->CallByteMethod(env, val, m));
    } else if ((*env)->IsInstanceOf(env, val, (*env)->FindClass(env, "java/lang/Character"))) {
        jmethodID m = (*env)->GetMethodID(env, ocls, "charValue", "()C");
        jchar ch = (*env)->CallCharMethod(env, val, m);
        lua_push_java_char(L, ch);
    } else {
        // LuaFunctionObj -> 还原为原 Lua 函数（容器里存的 Lua 函数读回仍可直接调用）
        jclass fnCls = (*env)->FindClass(env, "com/luajava/LuaFunctionObj");
        if ((*env)->IsInstanceOf(env, val, fnCls)) {
            (*env)->DeleteLocalRef(env, fnCls);
            extern int push_luafunc_to_lua(lua_State*, JNIEnv*, jobject);
            push_luafunc_to_lua(L, env, val);
        } else {
            (*env)->DeleteLocalRef(env, fnCls);
            java_table_dispatch_ex(L, val, selfIdx, reused);
        }
    }
    (*env)->DeleteLocalRef(env, strCls);
    (*env)->DeleteLocalRef(env, ocls);
    return 1;
}

// 兼容旧调用点：不参与接收者复用
static int push_boxed_object(lua_State* L, JNIEnv* env, jobject val) {
    return push_boxed_object_ex(L, env, val, -1, NULL);
}

// 反射查找并调用方法（Method.invoke），支持任意返回类型与自动装箱。
// 逐个尝试匹配的重载；某个重载抛异常时继续尝试下一个。成功返回压入 Lua 栈的个数，
// 全部失败返回 -1。

// 由 Class 生成 JNI 类型签名（如 "I"、"Ljava/lang/String;"、"Ljava/lang/Object;"、
// "[I"、"[[Ljava/lang/String;" 等）。调用方保证 out 缓冲区足够大。
static void jni_sig_from_class(JNIEnv* env, jclass c, char* out, size_t sz) {
    jclass classCls = (*env)->GetObjectClass(env, c);
    jmethodID getName = (*env)->GetMethodID(env, classCls, "getName", "()Ljava/lang/String;");
    jstring nm = (jstring)(*env)->CallObjectMethod(env, c, getName);
    const char* n = (*env)->GetStringUTFChars(env, nm, NULL);
    if (n[0] == '[') {
        // 数组类型：getName 已形如 "[I" / "[Ljava.lang.String;"，只需把 '.' 换为 '/'
        size_t k = 0;
        for (const char* p = n; *p && k + 1 < sz; p++) out[k++] = (*p == '.') ? '/' : *p;
        out[k] = 0;
    } else {
        const char* map = NULL;
        if      (!strcmp(n, "int"))     map = "I";
        else if (!strcmp(n, "long"))    map = "J";
        else if (!strcmp(n, "short"))   map = "S";
        else if (!strcmp(n, "byte"))    map = "B";
        else if (!strcmp(n, "double"))  map = "D";
        else if (!strcmp(n, "float"))   map = "F";
        else if (!strcmp(n, "boolean")) map = "Z";
        else if (!strcmp(n, "char"))    map = "C";
        else if (!strcmp(n, "void"))    map = "V";
        if (map) {
            strncpy(out, map, sz);
        } else {
            // 引用类型：L<内部名>;
            size_t k = 1; out[0] = 'L';
            for (const char* p = n; *p && k + 2 < sz; p++) out[k++] = (*p == '.') ? '/' : *p;
            out[k++] = ';'; out[k] = 0;
        }
    }
    (*env)->ReleaseStringUTFChars(env, nm, n);
    (*env)->DeleteLocalRef(env, nm);
    (*env)->DeleteLocalRef(env, classCls);
}

// 由返回类型 Class 得到类型字符（用于选择 Call*MethodA）：
//   V/I/J/D/F/Z/C/B/L（L 代表任意引用类型；返回装箱对象后统一用 push_boxed_object）
static char return_type_char_from_class(JNIEnv* env, jclass c) {
    jclass classCls = (*env)->GetObjectClass(env, c);
    jmethodID getName = (*env)->GetMethodID(env, classCls, "getName", "()Ljava/lang/String;");
    jstring nm = (jstring)(*env)->CallObjectMethod(env, c, getName);
    const char* n = (*env)->GetStringUTFChars(env, nm, NULL);
    char r = 'L';
    if      (!strcmp(n, "void"))    r = 'V';
    else if (!strcmp(n, "int"))     r = 'I';
    else if (!strcmp(n, "long"))    r = 'J';
    else if (!strcmp(n, "double"))  r = 'D';
    else if (!strcmp(n, "float"))   r = 'F';
    else if (!strcmp(n, "short"))   r = 't';
    else if (!strcmp(n, "byte"))    r = 'B';
    else if (!strcmp(n, "boolean")) r = 'Z';
    else if (!strcmp(n, "char"))    r = 'C';
    (*env)->ReleaseStringUTFChars(env, nm, n);
    (*env)->DeleteLocalRef(env, nm);
    (*env)->DeleteLocalRef(env, classCls);
    return r;
}

// 提取并清除当前挂起的 Java 异常，返回 "类名: message" 的 UTF-8 字符串（调用方 free）。
static char* take_java_exception_message(JNIEnv* env) {
    jthrowable ex = (*env)->ExceptionOccurred(env);
    if (!ex) return NULL;
    (*env)->ExceptionClear(env);
    jclass cls = (*env)->GetObjectClass(env, ex);
    jmethodID ts = (*env)->GetMethodID(env, cls, "toString", "()Ljava/lang/String;");
    jstring js = ts ? (jstring)(*env)->CallObjectMethod(env, ex, ts) : NULL;
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    char* msg = js ? java_string_to_utf8(env, js, NULL) : NULL;
    if (js) (*env)->DeleteLocalRef(env, js);
    (*env)->DeleteLocalRef(env, cls);
    (*env)->DeleteLocalRef(env, ex);
    return msg ? msg : strdup("unknown java exception");
}

// 解析类名（支持 java.load 追加的 JAR/目录）：
// 先走 JNI FindClass（原有路径，零回归），失败后回退到 JarLoader.resolve，
// 因为 FindClass 只能看到声明 native 方法的类所在的应用类加载器。
// 返回局部引用，调用方负责 DeleteLocalRef；找不到返回 NULL（挂起异常已清除）。
static jclass resolve_class(JNIEnv* env, const char* className) {
    if (!className || !*className) return NULL;

    char* desc = strdup(className);
    for (char* p = desc; *p; p++) if (*p == '.') *p = '/';
    jclass cls = (*env)->FindClass(env, desc);
    free(desc);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    if (cls) return cls;

    jclass loaderCls = (*env)->FindClass(env, "com/luajava/JarLoader");
    if (!loaderCls || (*env)->ExceptionCheck(env)) {
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        if (loaderCls) (*env)->DeleteLocalRef(env, loaderCls);
        return NULL;
    }
    jmethodID mid = (*env)->GetStaticMethodID(env, loaderCls, "resolve",
                                             "(Ljava/lang/String;)Ljava/lang/Class;");
    if (!mid || (*env)->ExceptionCheck(env)) {
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        (*env)->DeleteLocalRef(env, loaderCls);
        return NULL;
    }
    jstring jname = utf8_to_jstring(env, className, strlen(className));
    jobject resolved = jname ? (*env)->CallStaticObjectMethod(env, loaderCls, mid, jname) : NULL;
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    if (jname) (*env)->DeleteLocalRef(env, jname);
    (*env)->DeleteLocalRef(env, loaderCls);
    return (jclass)resolved;
}

// 反射重载解析核心：在 public 方法（或构造器）中按 lua_score_with_class 打分选出
// 最匹配的一个，再装箱参数并调用。isCtor=1 时遍历 getConstructors()，name/wantStatic 忽略，
// 结果走 NewObjectA 包成 Java 对象；isCtor=0 时遍历 getMethods() 并支持静态/实例与返回类型。
// 成功返回 1（结果已压栈），找不到方法返回 -1，调用抛出异常返回 -2（错误信息已压栈）。
static int invoke_reflective_core(lua_State* L, JNIEnv* env, jclass cls, jobject obj,
                                  const char* name, int wantStatic, int isCtor,
                                  int startIdx, int nargs, int selfIdx,
                                  int retThisHint, int* reusedOut) {
    if (reusedOut) *reusedOut = 0;
    // ---- 反射解析缓存 ----
    // 键 = 类名|方法名|静态性|是否构造器|实参值形状。命中时跳过 getMethods()/getConstructors()
    // 全扫描与打分，直接复用上次选出的 Method/Constructor 对象（与本函数 Phase 2 语义一致）。
    char rshape[256];
    reflect_shape(env, L, startIdx, nargs, rshape, sizeof(rshape));
    char rkey[768];
    {
        char* cn = get_class_name_from_classobj(env, cls);
        const char* rparts[] = { "R|", cn, "|", isCtor ? "<init>" : name, "|", rshape, "|" };
        if (!meta_key(rkey, sizeof(rkey), rparts, 7, wantStatic * 2 + isCtor)) rkey[0] = 0;
        free(cn);
    }

    jclass execCls = isCtor
        ? (*env)->FindClass(env, "java/lang/reflect/Constructor")
        : (*env)->FindClass(env, "java/lang/reflect/Method");
    jmethodID getName      = isCtor ? NULL : (*env)->GetMethodID(env, execCls, "getName", "()Ljava/lang/String;");
    jmethodID getParams    = (*env)->GetMethodID(env, execCls, "getParameterTypes", "()[Ljava/lang/Class;");
    jmethodID getMods      = isCtor ? NULL : (*env)->GetMethodID(env, execCls, "getModifiers", "()I");
    jmethodID getDeclaring = (*env)->GetMethodID(env, execCls, "getDeclaringClass", "()Ljava/lang/Class;");
    jmethodID getReturnType = isCtor ? NULL : (*env)->GetMethodID(env, execCls, "getReturnType", "()Ljava/lang/Class;");
    jclass modCls = (*env)->FindClass(env, "java/lang/reflect/Modifier");
    jmethodID isStaticM = (*env)->GetStaticMethodID(env, modCls, "isStatic", "(I)Z");

    jobject best = NULL;          // 全局引用：方法/构造器对象
    jsize bestPcount = 0;
    // 该条目上次是否“返回了接收者本身”：1 时只需一次身份校验即可跳过值转换链。
    // 初值来自调用方（快路径负条目上镜像的同一结论），命中反射条目时以条目为准。
    int cachedRetThis = 0;
    int fromCache = rkey[0] && (best = meta_get_reflect(env, rkey, &bestPcount, &cachedRetThis)) != NULL;
    if (fromCache) retThisHint = cachedRetThis;

    // ---- Phase 1: 打分选最佳候选（缓存命中时跳过） ----
    if (!fromCache) {
        jclass classCls = (*env)->FindClass(env, "java/lang/Class");
        jmethodID getExecs = isCtor
            ? (*env)->GetMethodID(env, classCls, "getConstructors", "()[Ljava/lang/reflect/Constructor;")
            : (*env)->GetMethodID(env, classCls, "getMethods", "()[Ljava/lang/reflect/Method;");
        jobjectArray execs = (jobjectArray)(*env)->CallObjectMethod(env, cls, getExecs);
        if ((*env)->ExceptionCheck(env)) {
            (*env)->ExceptionClear(env);
            (*env)->DeleteLocalRef(env, classCls);
            (*env)->DeleteLocalRef(env, modCls);
            (*env)->DeleteLocalRef(env, execCls);
            return -1;
        }
        jsize count = (*env)->GetArrayLength(env, execs);
        int bestTotal = INT_MAX;
        for (jsize i = 0; i < count; i++) {
            jobject m = (*env)->GetObjectArrayElement(env, execs, i);
            int ok = 1;
            if (!isCtor) {
                jstring mn = (jstring)(*env)->CallObjectMethod(env, m, getName);
                const char* mnc = (*env)->GetStringUTFChars(env, mn, NULL);
                ok = (strcmp(mnc, name) == 0);
                (*env)->ReleaseStringUTFChars(env, mn, mnc);
                (*env)->DeleteLocalRef(env, mn);
                if (ok) {
                    jboolean mStatic = (*env)->CallStaticBooleanMethod(env, modCls, isStaticM,
                         (*env)->CallIntMethod(env, m, getMods));
                    if ((jboolean)wantStatic != mStatic) ok = 0;
                }
            }
            jobjectArray ptypes = (jobjectArray)(*env)->CallObjectMethod(env, m, getParams);
            jsize pcount = (*env)->GetArrayLength(env, ptypes);
            if (ok && pcount == (jsize)nargs) {
                int total = 0;
                for (jsize p = 0; p < pcount; p++) {
                    jclass pc = (jclass)(*env)->GetObjectArrayElement(env, ptypes, p);
                    int s = lua_score_with_class(env, L, startIdx + (int)p, pc);
                    (*env)->DeleteLocalRef(env, pc);
                    if (s < 0) { total = -1; break; }
                    total += s;
                }
                if (total >= 0 && total < bestTotal) {
                    bestTotal = total;
                    bestPcount = pcount;
                    if (best) (*env)->DeleteGlobalRef(env, best);
                    best = (*env)->NewGlobalRef(env, m);
                }
            }
            (*env)->DeleteLocalRef(env, ptypes);
            (*env)->DeleteLocalRef(env, m);
        }
        (*env)->DeleteLocalRef(env, execs);
        (*env)->DeleteLocalRef(env, classCls);

        if (!best) {
            (*env)->DeleteLocalRef(env, modCls);
            (*env)->DeleteLocalRef(env, execCls);
            return -1;
        }
    }

    // ---- Phase 2: 构造 JNI 签名、装箱参数并调用 ----
    jobjectArray ptypes = (jobjectArray)(*env)->CallObjectMethod(env, best, getParams);
    jclass* pcs = (jclass*)calloc(bestPcount > 0 ? (size_t)bestPcount : 1, sizeof(jclass));
    for (jsize p = 0; p < bestPcount; p++)
        pcs[p] = (jclass)(*env)->GetObjectArrayElement(env, ptypes, p);
    (*env)->DeleteLocalRef(env, ptypes);

    jclass declaringCls = isCtor ? (*env)->NewLocalRef(env, cls)
        : (jclass)(*env)->CallObjectMethod(env, best, getDeclaring);
    jclass retCls = isCtor ? NULL
        : (jclass)(*env)->CallObjectMethod(env, best, getReturnType);

    char sig[512] = "("; size_t sigLen = 1;
    int tooBig = 0;
    for (jsize k = 0; k < bestPcount; k++) {
        char ps[256]; jni_sig_from_class(env, pcs[k], ps, sizeof(ps));
        size_t pl = strlen(ps);
        if (sigLen + pl + 8 >= sizeof(sig)) { tooBig = 1; break; }
        strcpy(sig + sigLen, ps); sigLen += pl;
    }
    if (isCtor) {
        strcpy(sig + sigLen, ")V"); sigLen += 3;
    } else {
        char rs[256]; jni_sig_from_class(env, retCls, rs, sizeof(rs));
        if (sigLen + strlen(rs) + 2 < sizeof(sig)) {
            strcpy(sig + sigLen, ")"); sigLen += 1;
            strcpy(sig + sigLen, rs);
        } else tooBig = 1;
    }
    jmethodID jm = NULL;
    if (!tooBig) {
        jm = isCtor ? (*env)->GetMethodID(env, cls, "<init>", sig)
            : (wantStatic ? (*env)->GetStaticMethodID(env, declaringCls, name, sig)
                          : (*env)->GetMethodID(env, declaringCls, name, sig));
    }
    int pushed = -1;
    char* lastException = NULL;
    if (jm && !(*env)->ExceptionCheck(env)) {
        jclass objArrCls = (*env)->FindClass(env, "java/lang/Object");
        jobjectArray argsArr = (*env)->NewObjectArray(env, bestPcount, objArrCls, NULL);
        for (jsize k = 0; k < bestPcount; k++) {
            jobject boxed = box_arg_for_class(env, L, startIdx + (int)k, pcs[k]);
            if (boxed) (*env)->SetObjectArrayElement(env, argsArr, (jsize)k, boxed);
            (*env)->DeleteLocalRef(env, boxed);
        }
        jvalue argsArr2[bestPcount ? bestPcount : 1];
        memset(argsArr2, 0, sizeof(jvalue) * (bestPcount ? bestPcount : 1));
        char argIsRef[bestPcount ? bestPcount : 1]; // 基本类型成员不作为 jobject 释放
        for (jsize k = 0; k < bestPcount; k++) {
            jobject el = (*env)->GetObjectArrayElement(env, argsArr, k);
            char ps[256]; jni_sig_from_class(env, pcs[k], ps, sizeof(ps));
            argIsRef[k] = (ps[0] == 'L' || ps[0] == '[');
            switch (ps[0]) {
                case 'I': argsArr2[k].i = (*env)->CallIntMethod(env, el, (*env)->GetMethodID(env, (*env)->GetObjectClass(env, el), "intValue", "()I")); break;
                case 'J': argsArr2[k].j = (*env)->CallLongMethod(env, el, (*env)->GetMethodID(env, (*env)->GetObjectClass(env, el), "longValue", "()J")); break;
                case 'D': argsArr2[k].d = (*env)->CallDoubleMethod(env, el, (*env)->GetMethodID(env, (*env)->GetObjectClass(env, el), "doubleValue", "()D")); break;
                case 'F': argsArr2[k].f = (*env)->CallFloatMethod(env, el, (*env)->GetMethodID(env, (*env)->GetObjectClass(env, el), "floatValue", "()F")); break;
                case 'Z': argsArr2[k].z = (*env)->CallBooleanMethod(env, el, (*env)->GetMethodID(env, (*env)->GetObjectClass(env, el), "booleanValue", "()Z")); break;
                case 'B': argsArr2[k].b = (*env)->CallByteMethod(env, el, (*env)->GetMethodID(env, (*env)->GetObjectClass(env, el), "byteValue", "()B")); break;
                case 'S': argsArr2[k].s = (*env)->CallShortMethod(env, el, (*env)->GetMethodID(env, (*env)->GetObjectClass(env, el), "shortValue", "()S")); break;
                case 'C': argsArr2[k].c = (*env)->CallCharMethod(env, el, (*env)->GetMethodID(env, (*env)->GetObjectClass(env, el), "charValue", "()C")); break;
                default:  argsArr2[k].l = (*env)->NewLocalRef(env, el); break;
            }
            (*env)->DeleteLocalRef(env, el);
        }
        (*env)->DeleteLocalRef(env, argsArr);
        (*env)->DeleteLocalRef(env, objArrCls);

        if (isCtor) {
            jobject o = (*env)->NewObjectA(env, cls, jm, argsArr2);
            if (o && !(*env)->ExceptionCheck(env)) { new_java_object_ud(L, o); pushed = 1; }
            if (o) (*env)->DeleteLocalRef(env, o);
        } else {
            char rt = return_type_char_from_class(env, retCls);
            jvalue result; memset(&result, 0, sizeof(result));
            if (wantStatic) {
                switch (rt) {
                    case 'V': (*env)->CallStaticVoidMethodA(env, declaringCls, jm, argsArr2); break;
                    case 'I': result.i = (*env)->CallStaticIntMethodA(env, declaringCls, jm, argsArr2); break;
                    case 'J': result.j = (*env)->CallStaticLongMethodA(env, declaringCls, jm, argsArr2); break;
                    case 'D': result.d = (*env)->CallStaticDoubleMethodA(env, declaringCls, jm, argsArr2); break;
                    case 'F': result.f = (*env)->CallStaticFloatMethodA(env, declaringCls, jm, argsArr2); break;
                    case 'Z': result.z = (*env)->CallStaticBooleanMethodA(env, declaringCls, jm, argsArr2); break;
                    case 'B': result.b = (*env)->CallStaticByteMethodA(env, declaringCls, jm, argsArr2); break;
                    case 't': result.s = (*env)->CallStaticShortMethodA(env, declaringCls, jm, argsArr2); break;
                    case 'C': result.c = (*env)->CallStaticCharMethodA(env, declaringCls, jm, argsArr2); break;
                    default:  result.l = (*env)->CallStaticObjectMethodA(env, declaringCls, jm, argsArr2); break;
                }
            } else {
                switch (rt) {
                    case 'V': (*env)->CallVoidMethodA(env, obj, jm, argsArr2); break;
                    case 'I': result.i = (*env)->CallIntMethodA(env, obj, jm, argsArr2); break;
                    case 'J': result.j = (*env)->CallLongMethodA(env, obj, jm, argsArr2); break;
                    case 'D': result.d = (*env)->CallDoubleMethodA(env, obj, jm, argsArr2); break;
                    case 'F': result.f = (*env)->CallFloatMethodA(env, obj, jm, argsArr2); break;
                    case 'Z': result.z = (*env)->CallBooleanMethodA(env, obj, jm, argsArr2); break;
                    case 'B': result.b = (*env)->CallByteMethodA(env, obj, jm, argsArr2); break;
                    case 't': result.s = (*env)->CallShortMethodA(env, obj, jm, argsArr2); break;
                    case 'C': result.c = (*env)->CallCharMethodA(env, obj, jm, argsArr2); break;
                    default:  result.l = (*env)->CallObjectMethodA(env, obj, jm, argsArr2); break;
                }
            }
            if (!(*env)->ExceptionCheck(env)) {
                switch (rt) {
                    case 'V': lua_pushnil(L); pushed = 1; break;
                    case 'I': lua_pushinteger(L, result.i); pushed = 1; break;
                    case 'J': lua_pushinteger(L, (lua_Integer)result.j); pushed = 1; break;
                    case 'D': lua_pushnumber(L, result.d); pushed = 1; break;
                    case 'F': lua_pushnumber(L, result.f); pushed = 1; break;
                    case 'Z': lua_pushboolean(L, result.z); pushed = 1; break;
                    case 'B': lua_pushinteger(L, result.b); pushed = 1; break;
                    case 't': lua_pushinteger(L, result.s); pushed = 1; break;
                    case 'C': lua_push_java_char(L, result.c); pushed = 1; break;
                    default: {
                        // 已知返回 this：一次 IsSameObject 就能确认，省掉 push_boxed_object_ex
                        // 里十几次 FindClass/IsInstanceOf（String/装箱类解箱探测 + LuaFunctionObj + 容器判定）
                        int reused = 0;
                        if (retThisHint == 1 && result.l && selfIdx > 0 && !wantStatic &&
                            (*env)->IsSameObject(env, obj, result.l)) {
                            lua_pushvalue(L, selfIdx);
                            reused = 1;
                        } else {
                            push_boxed_object_ex(L, env, result.l, selfIdx, &reused);
                        }
                        if (result.l) (*env)->DeleteLocalRef(env, result.l);
                        pushed = 1;
                        if (reusedOut) *reusedOut = reused;
                        break;
                    }
                }
            } else {
                if (lastException) free(lastException);
                lastException = take_java_exception_message(env);
            }
        }
        // 释放引用类型参数本地引用
        for (jsize k = 0; k < bestPcount; k++)
            if (argIsRef[k] && argsArr2[k].l) (*env)->DeleteLocalRef(env, argsArr2[k].l);
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    } else {
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    }

    if (retCls) (*env)->DeleteLocalRef(env, retCls);
    (*env)->DeleteLocalRef(env, declaringCls);
    for (jsize p = 0; p < bestPcount; p++) (*env)->DeleteLocalRef(env, pcs[p]);
    free(pcs);
    // 已解析出有效 jmethodID 时写入缓存，后续同形状调用可跳过 Phase 1 扫描
    if (!fromCache && jm && rkey[0]) meta_put_reflect(env, rkey, best, bestPcount);
    // 回写“返回 this”结论。必须放在 meta_put_reflect 之后：首次调用时条目此刻才建立，
    // 否则写不进去，标志会晚一轮才生效。只有真的复用了接收者才记 1（对应值转换链允许
    // 复用的分支），从而保证 1 不会出现在 String/数字/布尔/容器这类会被转成 Lua 原生值的返回上。
    if (selfIdx > 0 && rkey[0] && reusedOut) {
        int v = *reusedOut ? 1 : -1;
        if (v != cachedRetThis) meta_set_ret_this(rkey, MC_REFLECT, v);
    }
    (*env)->DeleteGlobalRef(env, best);
    (*env)->DeleteLocalRef(env, modCls);
    (*env)->DeleteLocalRef(env, execCls);
    if (pushed == -1 && lastException) {
        lua_pushfstring(L, "Java exception: %s", lastException);
        free(lastException);
        return -2;
    }
    free(lastException);
    return pushed;
}

// 实例/静态方法反射兜底（isCtor=0）。retThisHint 为调用方已知的“返回 this”结论
// （通常是快路径负条目上镜像的同一结论），命中反射条目时以条目自身为准；
// reusedOut 回报本次是否复用了接收者 userdata（可传 NULL）。
static int invoke_reflective(lua_State* L, JNIEnv* env, jclass cls, jobject obj,
                             const char* name, int wantStatic,
                             int startIdx, int nargs, int selfIdx,
                             int retThisHint, int* reusedOut) {
    return invoke_reflective_core(L, env, cls, obj, name, wantStatic, 0, startIdx, nargs,
                                  selfIdx, retThisHint, reusedOut);
}

// 构造器反射兜底（isCtor=1）：成功时已把 new 出的对象压栈并返回 1（无接收者，selfIdx 恒为 -1）
static int invoke_reflective_ctor(lua_State* L, JNIEnv* env, jclass cls, int startIdx, int nargs) {
    return invoke_reflective_core(L, env, cls, NULL, NULL, 0, 1, startIdx, nargs, -1, 0, NULL);
}

// 判断类（含继承链上的 public 方法）是否存在名为 name 的方法。
// 用于 java_object_index：方法优先于字段，避免字段遮蔽方法（如 BigDecimal.scale）。
static int class_has_method(JNIEnv* env, jclass cls, const char* name) {
    jclass classCls = (*env)->FindClass(env, "java/lang/Class");
    if (!classCls) { (*env)->ExceptionClear(env); return 0; }
    jmethodID getMethods = (*env)->GetMethodID(env, classCls, "getMethods", "()[Ljava/lang/reflect/Method;");
    jobjectArray methods = (jobjectArray)(*env)->CallObjectMethod(env, cls, getMethods);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        (*env)->DeleteLocalRef(env, classCls);
        return 0;
    }
    jsize count = (*env)->GetArrayLength(env, methods);
    jclass methodCls = (*env)->FindClass(env, "java/lang/reflect/Method");
    jmethodID getName = (*env)->GetMethodID(env, methodCls, "getName", "()Ljava/lang/String;");
    int found = 0;
    for (jsize i = 0; i < count; i++) {
        jobject m = (*env)->GetObjectArrayElement(env, methods, i);
        jstring mn = (jstring)(*env)->CallObjectMethod(env, m, getName);
        const char* mnc = (*env)->GetStringUTFChars(env, mn, NULL);
        int match = (strcmp(mnc, name) == 0);
        (*env)->ReleaseStringUTFChars(env, mn, mnc);
        (*env)->DeleteLocalRef(env, mn);
        (*env)->DeleteLocalRef(env, m);
        if (match) { found = 1; break; }
    }
    (*env)->DeleteLocalRef(env, methods);
    (*env)->DeleteLocalRef(env, methodCls);
    (*env)->DeleteLocalRef(env, classCls);
    return found;
}

// ========== 类型推导辅助 ==========
// 按 Lua 值类型返回可尝试的形参类型候选表，返回候选个数。
// 表本身是不可变的静态字符串数组，指针由调用方持有——枚举是递归的，若像旧实现那样
// 用共享的 static 指针数组，第 2 个参数的递归会把父层正在遍历的候选列表覆盖掉，
// 导致混合形状（如 (int, double)）永远试不到 (double, double)，只能掉到反射打分。
static int get_possible_arg_types(char c, const char* const** options) {
    static const char* const intOptions[]    = { "I", "D", "J", "Ljava/lang/Object;", NULL };
    static const char* const doubleOptions[] = { "D", "Ljava/lang/Object;", NULL };
    static const char* const stringOptions[] = { "Ljava/lang/String;", "Ljava/lang/Object;", "C", NULL };
    static const char* const boolOptions[]   = { "Z", "Ljava/lang/Object;", NULL };
    static const char* const objOptions[]    = { "Ljava/lang/Object;", NULL };

    switch (c) {
        case 'I':           *options = intOptions;    return 4;
        case 'D':
        case 'F':           *options = doubleOptions; return 2;
        case 'S':           *options = stringOptions; return 3;
        case 'Z':           *options = boolOptions;   return 2;
        default:            *options = objOptions;    return 1;   // 'A' 与其它值都按引用尝试
    }
}

static const char* lua_type_to_jni_sig(lua_State* L, int idx) {
    int t = lua_type(L, idx);
    switch (t) {
        case LUA_TNUMBER: return lua_isinteger(L,idx)?"I":"D";
        case LUA_TSTRING: return "Ljava/lang/String;";
        case LUA_TBOOLEAN: return "Z";
        default: return "Ljava/lang/Object;";
    }
}

#define JAVA_SIG_BUF_SIZE 512
// 组合枚举的复杂度是 4^nargs，参数过多时既慢又容易耗尽签名缓冲；
// 超过该阈值直接走反射打分路径（invoke_reflective_core）。
#define JAVA_MAX_FAST_ARGS 6

static jmethodID try_method_combinations(JNIEnv* env, jclass cls, const char* name,
                                          lua_State* L, int startIdx, int nargs,
                                          char returnType, int argIdx,
                                          char* sigBuf, size_t sigCap, char* outReturnType,
                                          char* outParamTypes, int isStatic) {
    if (argIdx == nargs) {
        const char* retSig;
        switch (returnType) {
            case 'S': retSig = "Ljava/lang/String;"; break;
            case 'I': retSig = "I"; break;
            case 'D': retSig = "D"; break;
            case 'F': retSig = "F"; break;
            case 'Z': retSig = "Z"; break;
            case 'V': retSig = "V"; break;
            case 'J': retSig = "J"; break;
            default:  retSig = "Ljava/lang/Object;"; break;
        }
        if (strlen(sigBuf) + 1 + strlen(retSig) + 1 > sigCap) return NULL;
        strcat(sigBuf, ")");
        strcat(sigBuf, retSig);
        jmethodID method = isStatic ?
            (*env)->GetStaticMethodID(env, cls, name, sigBuf) :
            (*env)->GetMethodID(env, cls, name, sigBuf);
        if (method && !(*env)->ExceptionCheck(env)) {
            if (outReturnType) *outReturnType = returnType;
            return method;
        }
        (*env)->ExceptionClear(env);
        return NULL;
    }
    char c = get_java_type_char(L, startIdx + argIdx);
    const char* const* optPtrs;
    int count = get_possible_arg_types(c, &optPtrs);
    for (int i = 0; i < count; i++) {
        if (strlen(sigBuf) + strlen(optPtrs[i]) + 1 > sigCap) continue;
        char saved[JAVA_SIG_BUF_SIZE];
        strcpy(saved, sigBuf);
        strcat(sigBuf, optPtrs[i]);
        if (outParamTypes) outParamTypes[argIdx] = optPtrs[i][0];
        jmethodID m = try_method_combinations(env, cls, name, L, startIdx, nargs, returnType, argIdx+1, sigBuf, sigCap, outReturnType, outParamTypes, isStatic);
        if (m) return m;
        strcpy(sigBuf, saved);
    }
    return NULL;
}

static jmethodID try_find_method(JNIEnv* env, jclass cls, const char* name,
                                  lua_State* L, int startIdx, int nargs,
                                  char* outReturnType, char* outParamTypes,
                                  int isStatic) {
    char returnTypes[] = {'S','I','Z','D','F','J','V','O',0};
    if (outParamTypes) for (int i = 0; i < nargs && i < 16; i++) outParamTypes[i] = 0;
    for (char* rt=returnTypes; *rt; rt++) {
        char sig[JAVA_SIG_BUF_SIZE] = "(";
        jmethodID m = try_method_combinations(env, cls, name, L, startIdx, nargs, *rt, 0, sig, sizeof(sig), outReturnType, outParamTypes, isStatic);
        if (m) return m;
    }
    return NULL;
}

// 按目标形参的真实 JNI 类型字符打包 jvalue。targetTypes 由 try_method_combinations 的
// outParamTypes 提供（原始 Lua 值类型可能与之不符，如整数字面量匹配到 Object 形参）。
// 引用类型（'L'/'['）且 Lua 值为标量时，自动装箱为 Integer/Long/Double/String/Boolean，
// 并将 boxed[i] 置 1，调用方据此释放 NewGlobalRef/NewStringUTF 生成的局部引用。
static void push_jni_args(lua_State* L, JNIEnv* env, int startIdx, int nargs,
                          jvalue* args, const char* targetTypes, unsigned char* boxed) {
    for (int i = 0; i < nargs; i++) {
        int idx = startIdx + i;
        char t = targetTypes[i];
        switch (t) {
            case 'I': args[i].i = (jint)lua_tointeger(L, idx); break;
            case 'J': args[i].j = (jlong)lua_tointeger(L, idx); break;
            case 'D': args[i].d = (jdouble)lua_tonumber(L, idx); break;
            case 'F': args[i].f = (jfloat)lua_tonumber(L, idx); break;
            case 'Z': args[i].z = (jboolean)lua_toboolean(L, idx); break;
            case 'B': args[i].b = (jbyte)lua_tointeger(L, idx); break;
            case 't': args[i].s = (jshort)lua_tointeger(L, idx); break;
            case 'C': args[i].c = lua_to_java_char(L, idx); break;
            default: { // 引用类型 'L'/'['：userdata 复用全局引用，标量自动装箱
                args[i].l = NULL;
                if (lua_isuserdata(L, idx)) {
                    JavaUserdata* ud = (JavaUserdata*)luaL_testudata(L, idx, JAVAOBJECT_META);
                    if (ud) { args[i].l = ud->obj; break; }
                    JavaArray* arr = (JavaArray*)luaL_testudata(L, idx, JAVAARRAY_META);
                    if (arr) { args[i].l = arr->arrayObj; break; }
                }
                jobject boxedObj = box_arg_object(env, L, idx);
                if (boxedObj) {
                    args[i].l = boxedObj;
                    boxed[i] = 1;
                }
                break;
            }
        }
    }
}

static int push_java_result(lua_State* L, JNIEnv* env, jvalue result, char returnType,
                            int selfIdx, int* reused) {
    if (reused) *reused = 0;
    switch (returnType) {
        case 'V': lua_pushnil(L); return 1;
        case 'I': lua_pushinteger(L, (lua_Integer)result.i); return 1;
        case 'D': lua_pushnumber(L, (lua_Number)result.d); return 1;
        case 'F': lua_pushnumber(L, (lua_Number)result.f); return 1;
        case 'Z': lua_pushboolean(L, result.z); return 1;
        case 'J': lua_pushinteger(L, (lua_Integer)result.j); return 1;
        case 'S': {
            if (!result.l) { lua_pushnil(L); }
            else { lua_push_java_string(L, env, (jstring)result.l); }
            return 1;
        }
        default:
            // Object 返回值：优先转换为 Lua 原生类型（String/数字/布尔/数组），
            // 其余对象包装为 Java 对象 userdata —— 与 Java→Lua 传参行为一致；
            // 若返回的就是接收者本身（return this），复用调用方已有的 userdata
            if (!result.l) { lua_pushnil(L); }
            else { push_java_arg_ex(L, env, result.l, selfIdx, reused); }
            return 1;
    }
}

// 用已解析的 jmethodID 调用方法：按 paramTypes 打包/装箱参数并选择 Call*MethodA，
// 结果交给 push_java_result。成功返回压栈个数；Java 异常时压入错误信息并返回 -2。
// selfIdx > 0 表示接收者 userdata 在 Lua 栈上的位置：返回值若就是它（return this），
// 直接复用该 userdata，避免每次链式调用都新建包装与 global ref。
// retThisHint 是该缓存条目上次的观测结论（0 未知 / 1 是 / -1 否）：为 1 时只做一次
// IsSameObject 就跳过整条值转换链（十几次 FindClass/IsInstanceOf）；
// reused 回报本次是否复用了接收者，调用方据此回写标志。
static int invoke_with_mid(lua_State* L, JNIEnv* env, jobject target, jclass owner,
                           jmethodID mid, int isStatic, char ret,
                           const char* params, int firstArgIdx, int nargs,
                           const char* name, int selfIdx, int retThisHint, int* reused) {
    unsigned char boxed[16];
    memset(boxed, 0, sizeof(boxed));
    jvalue args[16];
    memset(args, 0, sizeof(args));
    int n = nargs > 16 ? 16 : nargs;
    push_jni_args(L, env, firstArgIdx, n, args, params, boxed);

    jvalue result;
    memset(&result, 0, sizeof(result));
    jobject tgt = isStatic ? (jobject)owner : target;

    if (isStatic) {
        switch (ret) {
            case 'S': result.l = (*env)->CallStaticObjectMethodA(env, owner, mid, args); break;
            case 'I': result.i = (*env)->CallStaticIntMethodA(env, owner, mid, args); break;
            case 'D': result.d = (*env)->CallStaticDoubleMethodA(env, owner, mid, args); break;
            case 'F': result.f = (*env)->CallStaticFloatMethodA(env, owner, mid, args); break;
            case 'Z': result.z = (*env)->CallStaticBooleanMethodA(env, owner, mid, args); break;
            case 'V': (*env)->CallStaticVoidMethodA(env, owner, mid, args); break;
            case 'J': result.j = (*env)->CallStaticLongMethodA(env, owner, mid, args); break;
            default:  result.l = (*env)->CallStaticObjectMethodA(env, owner, mid, args); break;
        }
    } else {
        switch (ret) {
            case 'S': result.l = (*env)->CallObjectMethodA(env, tgt, mid, args); break;
            case 'I': result.i = (*env)->CallIntMethodA(env, tgt, mid, args); break;
            case 'D': result.d = (*env)->CallDoubleMethodA(env, tgt, mid, args); break;
            case 'F': result.f = (*env)->CallFloatMethodA(env, tgt, mid, args); break;
            case 'Z': result.z = (*env)->CallBooleanMethodA(env, tgt, mid, args); break;
            case 'V': (*env)->CallVoidMethodA(env, tgt, mid, args); break;
            case 'J': result.j = (*env)->CallLongMethodA(env, tgt, mid, args); break;
            default:  result.l = (*env)->CallObjectMethodA(env, tgt, mid, args); break;
        }
    }

    for (int i = 0; i < n; i++)
        if (boxed[i] && args[i].l) (*env)->DeleteLocalRef(env, args[i].l);

    if (reused) *reused = 0;
    if ((*env)->ExceptionCheck(env)) {
        char* msg = take_java_exception_message(env);
        if (msg) {
            lua_pushfstring(L, "Java exception in %s: %s", name, msg);
            free(msg);
        } else {
            lua_pushfstring(L, "Java exception in %s", name);
        }
        return -2;
    }
    // 已知该方法返回 this：一次 IsSameObject 即可确认，省掉 push_java_result 与
    // push_java_arg_ex 里的 LuaTable/LuaFunctionObj/String/Boolean/Character/Number
    // 探测以及 java_table_dispatch_ex 的 Map/List 判定
    if (retThisHint == 1 && selfIdx > 0 && !isStatic && result.l && ret != 'V') {
        JavaUserdata* self = (JavaUserdata*)luaL_testudata(L, selfIdx, JAVAOBJECT_META);
        if (self && self->obj && (*env)->IsSameObject(env, self->obj, result.l)) {
            lua_pushvalue(L, selfIdx);
            if (reused) *reused = 1;
            return 1;
        }
    }
    return push_java_result(L, env, result, ret, selfIdx, reused);
}

// ========== Java.Array 元方法 ==========
static int java_array_index(lua_State* L) {
    JNIEnv* env = getEnv();
    JavaArray* arr = (JavaArray*)luaL_checkudata(L, 1, JAVAARRAY_META);
    int idx = (int)luaL_checkinteger(L, 2);

    // 下标 1 基（Lua 习惯）：有效范围 1 .. #arr，便于直接用 ipairs/#/table.insert
    if (idx < 1 || idx > arr->length) {
        return luaL_error(L, "array index out of bounds: %d (size %d)", idx, arr->length);
    }

    jclass arrayCls = (*env)->FindClass(env, "java/lang/reflect/Array");
    jmethodID getMid = (*env)->GetStaticMethodID(env, arrayCls, "get", "(Ljava/lang/Object;I)Ljava/lang/Object;");
    jobject val = (*env)->CallStaticObjectMethod(env, arrayCls, getMid, arr->arrayObj, idx - 1);
    (*env)->DeleteLocalRef(env, arrayCls);

    if (!val) { lua_pushnil(L); return 1; }

    switch (arr->elementType) {
        case 'I': {
            jclass intCls = (*env)->GetObjectClass(env, val);
            jmethodID intVal = (*env)->GetMethodID(env, intCls, "intValue", "()I");
            lua_pushinteger(L, (*env)->CallIntMethod(env, val, intVal));
            (*env)->DeleteLocalRef(env, intCls);
            break;
        }
        case 'D': {
            jclass dblCls = (*env)->GetObjectClass(env, val);
            jmethodID dblVal = (*env)->GetMethodID(env, dblCls, "doubleValue", "()D");
            lua_pushnumber(L, (*env)->CallDoubleMethod(env, val, dblVal));
            (*env)->DeleteLocalRef(env, dblCls);
            break;
        }
        case 'Z': {
            jclass boolCls = (*env)->GetObjectClass(env, val);
            jmethodID boolVal = (*env)->GetMethodID(env, boolCls, "booleanValue", "()Z");
            lua_pushboolean(L, (*env)->CallBooleanMethod(env, val, boolVal));
            (*env)->DeleteLocalRef(env, boolCls);
            break;
        }
        case 'S': {
            lua_push_java_string(L, env, (jstring)val);
            break;
        }
        default:
            java_table_dispatch(L, val);
            break;
    }
    (*env)->DeleteLocalRef(env, val);
    return 1;
}

static int java_array_newindex(lua_State* L) {
    JNIEnv* env = getEnv();
    JavaArray* arr = (JavaArray*)luaL_checkudata(L, 1, JAVAARRAY_META);
    int idx = (int)luaL_checkinteger(L, 2);

    // 下标 1 基：有效范围 1 .. #arr
    if (idx < 1 || idx > arr->length) {
        lua_pushfstring(L, "array index out of bounds: %d (size %d)", idx, arr->length);
        return lua_error(L);
    }
    idx -= 1;   // 转到 Java 的 0 基下标

    jclass arrayCls = (*env)->FindClass(env, "java/lang/reflect/Array");

    switch (arr->elementType) {
        case 'I': {
            jint val = (jint)luaL_checkinteger(L, 3);
            jmethodID setMid = (*env)->GetStaticMethodID(env, arrayCls, "setInt", "(Ljava/lang/Object;II)V");
            (*env)->CallStaticVoidMethod(env, arrayCls, setMid, arr->arrayObj, idx, val);
            break;
        }
        case 'D': {
            jdouble val = (jdouble)luaL_checknumber(L, 3);
            jmethodID setMid = (*env)->GetStaticMethodID(env, arrayCls, "setDouble", "(Ljava/lang/Object;ID)V");
            (*env)->CallStaticVoidMethod(env, arrayCls, setMid, arr->arrayObj, idx, val);
            break;
        }
        case 'Z': {
            jboolean val = (jboolean)lua_toboolean(L, 3);
            jmethodID setMid = (*env)->GetStaticMethodID(env, arrayCls, "setBoolean", "(Ljava/lang/Object;IZ)V");
            (*env)->CallStaticVoidMethod(env, arrayCls, setMid, arr->arrayObj, idx, val);
            break;
        }
        case 'S': {
            jstring val = lua_check_jstring(env, L, 3);
            jmethodID setMid = (*env)->GetStaticMethodID(env, arrayCls, "set", "(Ljava/lang/Object;ILjava/lang/Object;)V");
            (*env)->CallStaticVoidMethod(env, arrayCls, setMid, arr->arrayObj, idx, val);
            (*env)->DeleteLocalRef(env, val);
            break;
        }
        default: {
            JavaUserdata* ud = (JavaUserdata*)luaL_testudata(L, 3, JAVAOBJECT_META);
            if (ud) {
                jmethodID setMid = (*env)->GetStaticMethodID(env, arrayCls, "set", "(Ljava/lang/Object;ILjava/lang/Object;)V");
                (*env)->CallStaticVoidMethod(env, arrayCls, setMid, arr->arrayObj, idx, ud->obj);
            }
            break;
        }
    }
    (*env)->DeleteLocalRef(env, arrayCls);
    return 0;
}

static int java_array_len(lua_State* L) {
    JavaArray* arr = (JavaArray*)luaL_checkudata(L, 1, JAVAARRAY_META);
    lua_pushinteger(L, arr->length);
    return 1;
}

static int java_array_tostring(lua_State* L) {
    JavaArray* arr = (JavaArray*)luaL_checkudata(L, 1, JAVAARRAY_META);
    const char* typeStr = "Object";
    switch (arr->elementType) {
        case 'I': typeStr = "int"; break;
        case 'D': typeStr = "double"; break;
        case 'Z': typeStr = "boolean"; break;
        case 'S': typeStr = "String"; break;
    }
    lua_pushfstring(L, "Java.Array[%s](%d)", typeStr, arr->length);
    return 1;
}

static int java_array_gc(lua_State* L) {
    JNIEnv* env = getEnv();
    JavaArray* arr = (JavaArray*)luaL_checkudata(L, 1, JAVAARRAY_META);
    if (arr->arrayObj) { (*env)->DeleteGlobalRef(env, arr->arrayObj); arr->arrayObj = NULL; }
    if (arr->elementClass) { (*env)->DeleteWeakGlobalRef(env, arr->elementClass); arr->elementClass = NULL; }
    return 0;
}

static int method_lookup_call(lua_State* L) {
    JNIEnv* env = getEnv();
    MethodLookup* ml = (MethodLookup*)luaL_checkudata(L, 1, METHODLOOKUP_META);
    if (!ml) {
        luaL_error(L, "invalid method lookup");
        return 0;
    }

    int firstArgIdx = 2;
    int nargs = lua_gettop(L) - 1;
    // 冒号语法剥离出来的接收者 userdata 在栈上的位置（没有则 -1）。
    // 方法返回 this 时复用它，避免每次链式调用都新建包装 + 新 global ref。
    int selfIdx = -1;

    // 处理实例方法调用时的 self 参数（instance:method()）
    if (ml->isStatic == 0 && nargs >= 1 && lua_isuserdata(L, firstArgIdx)) {
        if (lua_getmetatable(L, firstArgIdx)) {
            luaL_getmetatable(L, JAVAOBJECT_META);
            int isObj = lua_rawequal(L, -1, -2);
            lua_pop(L, 2);
            if (isObj) {
                JavaUserdata* ud = (JavaUserdata*)lua_touserdata(L, firstArgIdx);
                if (ud && (*env)->IsSameObject(env, ud->obj, ml->obj)) {
                    selfIdx = firstArgIdx;
                    firstArgIdx = 3;
                    nargs = lua_gettop(L) - 2;
                }
            }
        }
    }

    // 处理类方法调用时的 self 参数（Class:method() 冒号语法）。
    // 类方法查找（isStatic == -1 自动检测，或显式静态）同样需剥离冒号传入的类本身，
    // 否则类对象会被当成第一个实参参与签名匹配，导致 "method not found"。
    if ((ml->isStatic == -1 || ml->isStatic == 1) && nargs >= 1 && lua_isuserdata(L, firstArgIdx)) {
        if (lua_getmetatable(L, firstArgIdx)) {
            luaL_getmetatable(L, JAVACLASS_META);
            int isCls = lua_rawequal(L, -1, -2);
            lua_pop(L, 2);
            if (isCls) {
                JavaUserdata* ud = (JavaUserdata*)lua_touserdata(L, firstArgIdx);
                if (ud && (*env)->IsSameObject(env, ud->obj, ml->obj)) {
                    firstArgIdx = 3;
                    nargs = lua_gettop(L) - 2;
                }
            }
        }
    }

    jclass cls = NULL;
    int actualIsStatic = ml->isStatic;
    char returnType = 'O';
    jmethodID method = NULL;
    char paramTypes[16];
    memset(paramTypes, 0, sizeof(paramTypes));
    // 参数过多时 4^nargs 组合枚举会指数爆炸，直接交给反射打分路径
    int useFastPath = (nargs <= JAVA_MAX_FAST_ARGS);

    if (ml->isStatic == 1) {
        cls = (jclass)ml->obj;
        actualIsStatic = 1;
    } else if (ml->isStatic == 0) {
        cls = (*env)->GetObjectClass(env, ml->obj);
        actualIsStatic = 0;
    } else {
        // isStatic == -1: 自动检测（ml->obj 是 Class 对象），静态优先
        cls = (jclass)ml->obj;
    }

    // ---- 缓存查找：按“类名|方法名|分派模式|参数形状”命中则跳过重载扫描 ----
    char shape[64];
    fast_shape(L, firstArgIdx, nargs, shape, sizeof(shape));
    char mkey[512];
    // 类名优先用 MethodLookup 创建时缓存的（属性访问路径已查过），避免每次调用再查一遍
    char* tmpName = NULL;
    const char* clsName = ml->clsName;
    if (!clsName) clsName = tmpName = get_class_name_from_classobj(env, cls);
    const char* keyParts[] = { "M|", clsName, "|", ml->methodName, "|", shape, "|" };
    int cacheable = nargs <= 16 && meta_key(mkey, sizeof(mkey), keyParts, 7, ml->isStatic);
    free(tmpName);

    int cachedMiss = 0;   // 命中负条目：快路径已确认无解，直接交给反射兜底
    int cachedRetThis = 0; // 该条目上次观测到的“返回 this”结论（负条目上是反射结果的镜像）
    if (cacheable) {
        jclass owner = NULL;
        int cachedStatic = 0, cachedN = 0;
        // 实例调用（isStatic == 0）不需要目标类引用
        jobject* ownerOut = (ml->isStatic == 0) ? NULL : &owner;
        if (meta_get_method(env, mkey, &method, ownerOut, &cachedStatic, &returnType, paramTypes,
                            &cachedN, &cachedRetThis)) {
            if (method) {
                int reused = 0;
                int pushed = invoke_with_mid(L, env, ml->obj, owner, method, cachedStatic,
                                             returnType, paramTypes, firstArgIdx, nargs,
                                             ml->methodName, selfIdx, cachedRetThis, &reused);
                if (owner) (*env)->DeleteLocalRef(env, owner);
                if (cls && (jobject)cls != ml->obj) (*env)->DeleteLocalRef(env, cls);
                // 观测结论（仅在变化时写回，避免每次调用都多一次哈希查找）
                if (selfIdx > 0) {
                    int v = reused ? 1 : -1;
                    if (v != cachedRetThis) meta_set_ret_this(mkey, MC_METHOD, v);
                }
                if (pushed == -2) return lua_error(L);
                return pushed;
            }
            cachedMiss = 1;
        }
    }

    if (ml->isStatic == 1) {
        if (!cachedMiss && useFastPath) method = try_find_method(env, cls, ml->methodName, L, firstArgIdx, nargs, &returnType, paramTypes, 1);
    } else if (ml->isStatic == 0) {
        if (!cachedMiss && useFastPath) method = try_find_method(env, cls, ml->methodName, L, firstArgIdx, nargs, &returnType, paramTypes, 0);
    } else {
        // 先尝试静态方法
        if (!cachedMiss && useFastPath) method = try_find_method(env, cls, ml->methodName, L, firstArgIdx, nargs, &returnType, paramTypes, 1);
        if (method) {
            actualIsStatic = 1;
        } else {
            // 再尝试实例方法（Class 对象本身作为实例）
            cls = (*env)->GetObjectClass(env, ml->obj);
            if (!cachedMiss && useFastPath) method = try_find_method(env, cls, ml->methodName, L, firstArgIdx, nargs, &returnType, paramTypes, 0);
            if (method) {
                actualIsStatic = 0;
            }
        }
    }

    // 快速路径确实试过且没找到：记住结论，避免下次重复枚举（反射结果另有缓存）
    if (!cachedMiss && !method && useFastPath && cacheable) meta_put_method_none(env, mkey);

    // 关键修改：常规方法查找失败，尝试反射调用（支持任意返回类型，如 java.math 的方法）
    if (!method) {
        // 快路径负条目命中的就是这条路径：负条目上镜像了反射条目学到的“返回 this”结论，
        // 这里直接当提示传给反射兜底（反射条目存在时仍以条目为准）
        if (ml->isStatic == 1 || ml->isStatic == -1) {
            // isStatic==-1 时 cls 可能已被重赋值为 Class 对象的类，静态查找需用原类
            jclass scls = (ml->isStatic == 1) ? cls : (jclass)ml->obj;
            int reused = 0;
            int pushed = invoke_reflective(L, env, scls, NULL, ml->methodName, 1,
                                           firstArgIdx, nargs, selfIdx, cachedRetThis, &reused);
            if (pushed == -2) {
                if (cls && (jobject)cls != ml->obj) (*env)->DeleteLocalRef(env, cls);
                return lua_error(L);
            }
            if (pushed != -1) {
                if (cls && (jobject)cls != ml->obj) (*env)->DeleteLocalRef(env, cls);
                return pushed;
            }
        }
        if (ml->isStatic == 0 || ml->isStatic == -1) {
            int reused = 0;
            int pushed = invoke_reflective(L, env, cls, ml->obj, ml->methodName, 0,
                                           firstArgIdx, nargs, selfIdx, cachedRetThis, &reused);
            if (pushed == -2) {
                if (cls && (jobject)cls != ml->obj) (*env)->DeleteLocalRef(env, cls);
                return lua_error(L);
            }
            if (pushed != -1) {
                // 把这轮观测到的结论镜像到快路径负条目上：下次命中负条目就能直接把提示
                // 交给反射兜底，不必等反射条目再学一遍
                if (cacheable && selfIdx > 0) {
                    int v = reused ? 1 : -1;
                    if (v != cachedRetThis) meta_set_ret_this(mkey, MC_METHOD, v);
                }
                if (cls && (jobject)cls != ml->obj) (*env)->DeleteLocalRef(env, cls);
                return pushed;
            }
        }
        if (cls && (jobject)cls != ml->obj) (*env)->DeleteLocalRef(env, cls);
        luaL_error(L, "method not found: %s", ml->methodName);
        return 0;
    }

    // 解析成功：写入缓存（方法名+分派模式+参数形状已唯一确定 jmethodID），再统一调用
    if (cacheable)
        meta_put_method(env, mkey, method, cls, actualIsStatic, returnType, paramTypes, nargs);

    int reused = 0;
    int pushed = invoke_with_mid(L, env, ml->obj, cls, method, actualIsStatic,
                                 returnType, paramTypes, firstArgIdx, nargs, ml->methodName,
                                 selfIdx, 0, &reused);
    // 首次解析后同样记录“是否返回 this”，后续命中缓存即可跳过值转换链
    if (cacheable && selfIdx > 0) meta_set_ret_this(mkey, MC_METHOD, reused ? 1 : -1);
    if (cls && (jobject)cls != ml->obj) (*env)->DeleteLocalRef(env, cls);
    if (pushed == -2) return lua_error(L);
    return pushed;
}

static int method_lookup_gc(lua_State* L) {
    JNIEnv* env = getEnv();
    MethodLookup* ml = (MethodLookup*)luaL_checkudata(L, 1, METHODLOOKUP_META);
    if (ml->obj) (*env)->DeleteGlobalRef(env, ml->obj);
    free(ml->methodName);
    free(ml->clsName);
    return 0;
}

// ========== Java 对象 __call ==========
// obj(a, b, ...) → 调用该 Java 对象的实例方法 call(a, b, ...)；无 call 方法时报错。
// 复用 method_lookup_call：把栈重排为 [lookup_call, obj, args...]，由它剥离 self 后按实例方法调用。
static int java_object_call(lua_State* L) {
    JavaUserdata* ud = (JavaUserdata*)luaL_checkudata(L, 1, JAVAOBJECT_META);
    if (!ud || !ud->obj) return luaL_error(L, "attempt to call a nil Java object");
    new_method_lookup(L, ud->obj, "call", 0, ud_class_name(ud));   // push method lookup for instance "call"
    lua_rotate(L, 1, 1);                        // [obj, a1..an] -> [lookup, obj, a1..an]
    return method_lookup_call(L);
}

// ========== Java.Class 元方法 ==========
static int java_class_tostring(lua_State* L) {
    JNIEnv* env = getEnv();
    JavaUserdata* ud = (JavaUserdata*)luaL_checkudata(L, 1, JAVACLASS_META);
    char* name = get_class_name_from_classobj(env, (jclass)ud->obj);
    lua_pushfstring(L, "Java.Class[%s]", name);
    free(name);
    return 1;
}

static int java_class_call(lua_State* L) {
    JNIEnv* env = getEnv();
    JavaUserdata* ud = (JavaUserdata*)luaL_checkudata(L, 1, JAVACLASS_META);
    jclass cls = (jclass)ud->obj;
    int nargs = lua_gettop(L) - 1;
    char returnType = 'V';
    char sig[JAVA_SIG_BUF_SIZE] = "(";
    char paramTypes[16];
    memset(paramTypes, 0, sizeof(paramTypes));
    jmethodID ctor = NULL;
    // 构造器缓存：类名 + 参数形状唯一确定 <init> 的 jmethodID
    char shape[64];
    fast_shape(L, 2, nargs, shape, sizeof(shape));
    char ctorKey[512];
    const char* ctorParts[] = { "M|", ud_class_name(ud), "|<init>|", shape, "|" };
    int ctorCacheable = nargs <= 16 && meta_key(ctorKey, sizeof(ctorKey), ctorParts, 5, 0);
    int ctorMiss = 0;   // 命中负条目：快路径已确认无匹配构造器
    if (ctorCacheable) {
        int cachedStatic = 0, cachedN = 0;
        char cachedRet = 'V';
        if (meta_get_method(env, ctorKey, &ctor, NULL, &cachedStatic, &cachedRet, paramTypes, &cachedN, NULL)) {
            if (!ctor) ctorMiss = 1;
        } else {
            ctor = NULL;
        }
    }
    if (!ctor && !ctorMiss) {
        if (nargs <= JAVA_MAX_FAST_ARGS) {
            ctor = try_method_combinations(env, cls, "<init>", L, 2, nargs, returnType, 0, sig, sizeof(sig), &returnType, paramTypes, 0);
            if (ctor && ctorCacheable)
                meta_put_method(env, ctorKey, ctor, cls, 0, 'V', paramTypes, nargs);
        }
        if (!ctor && nargs == 1 && lua_isuserdata(L, 2)) {
            JavaUserdata* argUd = (JavaUserdata*)luaL_testudata(L, 2, JAVAOBJECT_META);
            if (argUd) {
                jclass argCls = (*env)->GetObjectClass(env, argUd->obj);
                ctor = (*env)->GetMethodID(env, cls, "<init>", "(Ljava/lang/Runnable;)V");
                if (!ctor || (*env)->ExceptionCheck(env)) {
                    (*env)->ExceptionClear(env);
                    ctor = (*env)->GetMethodID(env, cls, "<init>", "(Ljava/lang/Object;)V");
                }
                paramTypes[0] = 'L';
                (*env)->DeleteLocalRef(env, argCls);
                if (ctor && ctorCacheable)
                    meta_put_method(env, ctorKey, ctor, cls, 0, 'V', paramTypes, nargs);
            }
        }
        // 签名枚举及泛化构造器均未命中：记住这个形状无快路径解，再走反射打分兜底
        if (!ctor) {
            if (ctorCacheable && nargs <= JAVA_MAX_FAST_ARGS) meta_put_method_none(env, ctorKey);
            int pushed = invoke_reflective_ctor(L, env, cls, 2, nargs);
            if (pushed == -2) return lua_error(L);
            if (pushed != -1) return pushed;
        }
    }
    if (!ctor || (*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        return luaL_error(L, "constructor not found");
    }
    unsigned char boxed[16];
    memset(boxed, 0, sizeof(boxed));
    jvalue args[nargs]; memset(args, 0, sizeof(args));
    push_jni_args(L, env, 2, nargs, args, paramTypes, boxed);
    jobject obj = (*env)->NewObjectA(env, cls, ctor, args);
    for (int i=0; i<nargs && i<16; i++) if (boxed[i] && args[i].l) (*env)->DeleteLocalRef(env, args[i].l);
    if (!obj || (*env)->ExceptionCheck(env)) {
        char* msg = take_java_exception_message(env);
        lua_pushnil(L);
        if (msg) {
            lua_pushfstring(L, "failed to create object: %s", msg);
            free(msg);
        } else {
            lua_pushstring(L, "failed to create object");
        }
        return 2;
    }
    new_java_object_ud(L, obj);
    (*env)->DeleteLocalRef(env, obj);
    return 1;
}

// 按字段签名（只可能是 String/I/Z/D 四种之一）读取字段值并压栈。
// 静态与实例字段两套访问器分开，供字段缓存的命中与未命中两条路径共用。
static void push_static_field_value(lua_State* L, JNIEnv* env, jclass cls, jfieldID fid, const char* sig) {
    if (strcmp(sig, "Ljava/lang/String;") == 0) {
        jstring val = (jstring)(*env)->GetStaticObjectField(env, cls, fid);
        if (val) { lua_push_java_string(L, env, val); (*env)->DeleteLocalRef(env, val); }
        else lua_pushnil(L);
    } else if (strcmp(sig, "I") == 0) {
        lua_pushinteger(L, (*env)->GetStaticIntField(env, cls, fid));
    } else if (strcmp(sig, "Z") == 0) {
        lua_pushboolean(L, (*env)->GetStaticBooleanField(env, cls, fid));
    } else {
        lua_pushnumber(L, (*env)->GetStaticDoubleField(env, cls, fid));
    }
}

static void push_instance_field_value(lua_State* L, JNIEnv* env, jobject obj, jfieldID fid, const char* sig) {
    if (strcmp(sig, "Ljava/lang/String;") == 0) {
        jstring val = (jstring)(*env)->GetObjectField(env, obj, fid);
        if (val) { lua_push_java_string(L, env, val); (*env)->DeleteLocalRef(env, val); }
        else lua_pushnil(L);
    } else if (strcmp(sig, "I") == 0) {
        lua_pushinteger(L, (*env)->GetIntField(env, obj, fid));
    } else if (strcmp(sig, "Z") == 0) {
        lua_pushboolean(L, (*env)->GetBooleanField(env, obj, fid));
    } else {
        lua_pushnumber(L, (*env)->GetDoubleField(env, obj, fid));
    }
}

static int java_class_index(lua_State* L) {
    JNIEnv* env = getEnv();
    JavaUserdata* ud = (JavaUserdata*)luaL_checkudata(L, 1, JAVACLASS_META);
    const char* key = luaL_checkstring(L, 2);
    if (strcmp(key, "new") == 0) {
        lua_pushcfunction(L, java_class_call);
        return 1;
    }
    jclass cls = (jclass)ud->obj;
    const char* clsName = ud_class_name(ud);

    // 静态字段缓存：键 = 类名|字段名，命中直接读；负命中（确认四个签名都不存在）转方法查找
    char fkey[512];
    const char* fparts[] = { "GR|", clsName, "|", key, "|" };
    int fcacheable = meta_key(fkey, sizeof(fkey), fparts, 5, 0);
    if (fcacheable) {
        jfieldID cfid = NULL;
        char csig[96] = "";
        if (meta_get_field(env, fkey, &cfid, csig, sizeof(csig))) {
            if (!cfid) return new_method_lookup(L, ud->obj, key, -1, clsName);
            push_static_field_value(L, env, cls, cfid, csig);
            return 1;
        }
    }

    // 依次尝试四种字段签名（String/int/boolean/double），命中后写入缓存
    static const char* probeSigs[4] = { "Ljava/lang/String;", "I", "Z", "D" };
    for (int i = 0; i < 4; i++) {
        jfieldID field = (*env)->GetStaticFieldID(env, cls, key, probeSigs[i]);
        if (field && !(*env)->ExceptionCheck(env)) {
            if (fcacheable) meta_put_field(env, fkey, cls, field, probeSigs[i]);
            push_static_field_value(L, env, cls, field, probeSigs[i]);
            return 1;
        }
        (*env)->ExceptionClear(env);
    }
    if (fcacheable) meta_put_field(env, fkey, cls, NULL, NULL);

    // 返回 MethodLookup，isStatic = -1 表示自动检测
    return new_method_lookup(L, ud->obj, key, -1, clsName);
}

static int java_class_newindex(lua_State* L) {
    JNIEnv* env = getEnv();
    JavaUserdata* ud = (JavaUserdata*)luaL_checkudata(L, 1, JAVACLASS_META);
    const char* key = luaL_checkstring(L, 2);
    jclass cls = (jclass)ud->obj;
    const char* sig = lua_type_to_jni_sig(L, 3);

    // 静态字段写入缓存：键 = 类名|字段名|签名
    char fkey[512];
    const char* fparts[] = { "GW|", ud_class_name(ud), "|", key, "|", sig, "|" };
    int fcacheable = meta_key(fkey, sizeof(fkey), fparts, 7, 0);
    jfieldID field = NULL;
    if (!fcacheable || !meta_get_field(env, fkey, &field, NULL, 0)) {
        field = (*env)->GetStaticFieldID(env, cls, key, sig);
        if (field && !(*env)->ExceptionCheck(env) && fcacheable) meta_put_field(env, fkey, cls, field, sig);
    }
    if (!field || (*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); lua_pushfstring(L, "static field not found: %s", key); return lua_error(L); }
    switch (lua_type(L, 3)) {
        case LUA_TNUMBER: if (lua_isinteger(L,3)) (*env)->SetStaticIntField(env, cls, field, (jint)lua_tointeger(L,3)); else (*env)->SetStaticDoubleField(env, cls, field, (jdouble)lua_tonumber(L,3)); break;
        case LUA_TSTRING: { jstring s = lua_check_jstring(env, L, 3); (*env)->SetStaticObjectField(env, cls, field, s); (*env)->DeleteLocalRef(env, s); break; }
        case LUA_TBOOLEAN: (*env)->SetStaticBooleanField(env, cls, field, (jboolean)lua_toboolean(L,3)); break;
    }
    return 0;
}

// ========== Java.Object 元方法 ==========
static int java_object_tostring(lua_State* L) {
    JavaUserdata* ud = (JavaUserdata*)luaL_checkudata(L, 1, JAVAOBJECT_META);
    if (!ud || !ud->obj) {
        lua_pushstring(L, "Java.Object (released)");
        return 1;
    }
    JNIEnv* env = getEnv();
    jclass cls = (*env)->GetObjectClass(env, ud->obj);
    jmethodID toString = (*env)->GetMethodID(env, cls, "toString", "()Ljava/lang/String;");
    if (toString && !(*env)->ExceptionCheck(env)) {
        jstring js = (jstring)(*env)->CallObjectMethod(env, ud->obj, toString);
        if (js) {
            lua_push_java_string(L, env, js);
            (*env)->DeleteLocalRef(env, js);
        } else {
            lua_pushstring(L, "Java.Object");
        }
    } else {
        (*env)->ExceptionClear(env);
        lua_pushstring(L, "Java.Object");
    }
    (*env)->DeleteLocalRef(env, cls);
    return 1;
}

static int java_object_index(lua_State* L) {
    JavaUserdata* ud = (JavaUserdata*)luaL_checkudata(L, 1, JAVAOBJECT_META);
    const char* key = luaL_checkstring(L, 2);
    JNIEnv* env = getEnv();
    const char* clsName = ud_class_name(ud);   // 惰性缓存，避免每次成员访问都查类名

    // 方法优先：存在同名方法时返回方法查找，避免字段遮蔽方法（如 BigDecimal.scale()）
    char hkey[512];
    const char* hparts[] = { "H|", clsName, "|", key, "|" };
    int hcacheable = meta_key(hkey, sizeof(hkey), hparts, 5, 0);
    int hasMethod;
    if (hcacheable && meta_get_hasmethod(env, hkey, &hasMethod)) {
        if (hasMethod) return new_method_lookup(L, ud->obj, key, 0, clsName);
    } else {
        jclass cls = (*env)->GetObjectClass(env, ud->obj);
        hasMethod = class_has_method(env, cls, key);
        (*env)->DeleteLocalRef(env, cls);
        if (hcacheable) meta_put_hasmethod(env, hkey, hasMethod);
        if (hasMethod) return new_method_lookup(L, ud->obj, key, 0, clsName);
    }

    // 实例字段缓存：键 = 类名|字段名，命中直接读；负命中（确认四个签名都不存在）转方法查找
    char fkey[512];
    const char* fparts[] = { "FR|", clsName, "|", key, "|" };
    int fcacheable = meta_key(fkey, sizeof(fkey), fparts, 5, 0);
    if (fcacheable) {
        jfieldID cfid = NULL;
        char csig[96] = "";
        if (meta_get_field(env, fkey, &cfid, csig, sizeof(csig))) {
            if (!cfid) return new_method_lookup(L, ud->obj, key, 0, clsName);
            push_instance_field_value(L, env, ud->obj, cfid, csig);
            return 1;
        }
    }

    jclass cls = (*env)->GetObjectClass(env, ud->obj);
    static const char* probeSigs[4] = { "Ljava/lang/String;", "I", "Z", "D" };
    for (int i = 0; i < 4; i++) {
        jfieldID field = (*env)->GetFieldID(env, cls, key, probeSigs[i]);
        if (field && !(*env)->ExceptionCheck(env)) {
            if (fcacheable) meta_put_field(env, fkey, cls, field, probeSigs[i]);
            (*env)->DeleteLocalRef(env, cls);
            push_instance_field_value(L, env, ud->obj, field, probeSigs[i]);
            return 1;
        }
        (*env)->ExceptionClear(env);
    }
    if (fcacheable) meta_put_field(env, fkey, cls, NULL, NULL);
    (*env)->DeleteLocalRef(env, cls);
    return new_method_lookup(L, ud->obj, key, 0, clsName);
}

static int java_object_newindex(lua_State* L) {
    JNIEnv* env = getEnv();
    JavaUserdata* ud = (JavaUserdata*)luaL_checkudata(L, 1, JAVAOBJECT_META);
    const char* key = luaL_checkstring(L, 2);
    const char* sig = lua_type_to_jni_sig(L, 3);

    // 实例字段写入缓存：键 = 类名|字段名|签名
    char fkey[512];
    const char* fparts[] = { "FW|", ud_class_name(ud), "|", key, "|", sig, "|" };
    int fcacheable = meta_key(fkey, sizeof(fkey), fparts, 7, 0);
    jfieldID field = NULL;
    if (!fcacheable || !meta_get_field(env, fkey, &field, NULL, 0)) {
        jclass cls = (*env)->GetObjectClass(env, ud->obj);
        field = (*env)->GetFieldID(env, cls, key, sig);
        if (field && !(*env)->ExceptionCheck(env) && fcacheable) meta_put_field(env, fkey, cls, field, sig);
        (*env)->DeleteLocalRef(env, cls);
    }
    if (!field || (*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        lua_pushfstring(L, "field not found: %s", key); return lua_error(L);
    }
    switch (lua_type(L, 3)) {
        case LUA_TNUMBER: if (lua_isinteger(L,3)) (*env)->SetIntField(env, ud->obj, field, (jint)lua_tointeger(L,3)); else (*env)->SetDoubleField(env, ud->obj, field, (jdouble)lua_tonumber(L,3)); break;
        case LUA_TSTRING: { jstring s = lua_check_jstring(env, L, 3); (*env)->SetObjectField(env, ud->obj, field, s); (*env)->DeleteLocalRef(env, s); break; }
        case LUA_TBOOLEAN: (*env)->SetBooleanField(env, ud->obj, field, (jboolean)lua_toboolean(L,3)); break;
        default: { JavaUserdata* vud = (JavaUserdata*)luaL_testudata(L, 3, JAVAOBJECT_META); if (vud && vud->obj) (*env)->SetObjectField(env, ud->obj, field, vud->obj); break; }
    }
    return 0;
}

static int java_object_gc(lua_State* L) {
    JNIEnv* env = getEnv();
    JavaUserdata* ud = (JavaUserdata*)luaL_checkudata(L, 1, JAVAOBJECT_META);
    if (ud->obj) { (*env)->DeleteGlobalRef(env, ud->obj); ud->obj = NULL; }
    if (ud->cls) { (*env)->DeleteWeakGlobalRef(env, ud->cls); ud->cls = NULL; }
    free(ud->clsName); ud->clsName = NULL;
    return 0;
}

// ========== java.createProxy ==========
static int java_createProxy(lua_State* L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    luaL_checktype(L, 2, LUA_TTABLE);
    JNIEnv* env = getEnv();

    // 获取 statePtr
    lua_pushstring(L, "luajava_stateptr");
    lua_rawget(L, LUA_REGISTRYINDEX);
    jlong statePtr = (jlong)lua_tointeger(L, -1);
    lua_pop(L, 1);

    // 读取接口名数组
    int nInterfaces = (int)luaL_len(L, 1);

    // 防御：接口列表不能为空，否则后续 GetObjectArrayElement(ifaceArray, 0)
    // 会对空数组越界并解引用 NULL，导致段错误。常见误用是把接口列表和
    // handler 表两个参数传反（应为 java.createProxy({接口...}, handler)）。
    if (nInterfaces <= 0) {
        if (luaL_len(L, 2) > 0) {
            lua_pushnil(L);
            lua_pushstring(L,
                "invalid interface list (argument 1 is empty): "
                "expected java.createProxy({interface...}, handler)");
        } else {
            lua_pushnil(L);
            lua_pushstring(L,
                "invalid interface list: argument 1 must be a non-empty array of interface names");
        }
        return 2;
    }

    jclass clsCls = (*env)->FindClass(env, "java/lang/Class");
    if (!clsCls || (*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        lua_pushnil(L);
        lua_pushstring(L, "java.lang.Class not found");
        return 2;
    }

    jobjectArray ifaceArray = (*env)->NewObjectArray(env, nInterfaces, clsCls, NULL);
    (*env)->DeleteLocalRef(env, clsCls);
    if (!ifaceArray || (*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        lua_pushnil(L);
        lua_pushstring(L, "failed to allocate interface array");
        return 2;
    }

    for (int i = 0; i < nInterfaces; i++) {
        lua_rawgeti(L, 1, i + 1);
        if (lua_type(L, -1) != LUA_TSTRING) {
            lua_pop(L, 1);
            (*env)->DeleteLocalRef(env, ifaceArray);
            lua_pushnil(L);
            lua_pushfstring(L, "interface name at index %d is not a string", i);
            return 2;
        }
        const char* name = lua_tostring(L, -1);

        jclass iface = resolve_class(env, name);
        lua_pop(L, 1);

        if (!iface || (*env)->ExceptionCheck(env)) {
            (*env)->ExceptionClear(env);
            (*env)->DeleteLocalRef(env, ifaceArray);
            lua_pushnil(L);
            lua_pushfstring(L, "interface not found: %s", name);
            return 2;
        }
        (*env)->SetObjectArrayElement(env, ifaceArray, i, iface);
        (*env)->DeleteLocalRef(env, iface);
    }
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        (*env)->DeleteLocalRef(env, ifaceArray);
        lua_pushnil(L);
        lua_pushstring(L, "failed to fill interface array");
        return 2;
    }

    // 保存 Lua 表到注册表
    lua_pushvalue(L, 2);
    int tableRef = luaL_ref(L, LUA_REGISTRYINDEX);
    lua_state_add_ref(L); // 该 handler 持有状态引用，防止状态被提前 lua_close

    // 创建 LuaInvocationHandler
    jclass handlerCls = (*env)->FindClass(env, "com/luajava/LuaInvocationHandler");
    if (!handlerCls || (*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        luaL_unref(L, LUA_REGISTRYINDEX, tableRef);
        lua_state_release_ref(L);
        (*env)->DeleteLocalRef(env, ifaceArray);
        lua_pushnil(L);
        lua_pushstring(L, "com.luajava.LuaInvocationHandler not found");
        return 2;
    }

    jmethodID handlerCtor = (*env)->GetMethodID(env, handlerCls, "<init>", "(JI)V");
    if (!handlerCtor || (*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        luaL_unref(L, LUA_REGISTRYINDEX, tableRef);
        lua_state_release_ref(L);
        (*env)->DeleteLocalRef(env, handlerCls);
        (*env)->DeleteLocalRef(env, ifaceArray);
        lua_pushnil(L);
        lua_pushstring(L, "LuaInvocationHandler constructor not found");
        return 2;
    }

    jobject handler = (*env)->NewObject(env, handlerCls, handlerCtor, statePtr, (jint)tableRef);
    (*env)->DeleteLocalRef(env, handlerCls);
    if (!handler || (*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        luaL_unref(L, LUA_REGISTRYINDEX, tableRef);
        lua_state_release_ref(L);
        (*env)->DeleteLocalRef(env, ifaceArray);
        lua_pushnil(L);
        lua_pushstring(L, "failed to create LuaInvocationHandler");
        return 2;
    }

    // Proxy.newProxyInstance
    jclass proxyCls = (*env)->FindClass(env, "java/lang/reflect/Proxy");
    if (!proxyCls || (*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        luaL_unref(L, LUA_REGISTRYINDEX, tableRef);
        lua_state_release_ref(L);
        (*env)->DeleteLocalRef(env, handler);
        (*env)->DeleteLocalRef(env, ifaceArray);
        lua_pushnil(L);
        lua_pushstring(L, "java.lang.reflect.Proxy not found");
        return 2;
    }

    jmethodID newProxy = (*env)->GetStaticMethodID(env, proxyCls,
        "newProxyInstance",
        "(Ljava/lang/ClassLoader;[Ljava/lang/Class;Ljava/lang/reflect/InvocationHandler;)Ljava/lang/Object;");
    if (!newProxy || (*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        luaL_unref(L, LUA_REGISTRYINDEX, tableRef);
        lua_state_release_ref(L);
        (*env)->DeleteLocalRef(env, handler);
        (*env)->DeleteLocalRef(env, proxyCls);
        (*env)->DeleteLocalRef(env, ifaceArray);
        lua_pushnil(L);
        lua_pushstring(L, "Proxy.newProxyInstance not found");
        return 2;
    }

    // 获取类加载器（nInterfaces > 0 已保证接口数组非空）
    jobject firstIface = (*env)->GetObjectArrayElement(env, ifaceArray, 0);
    if (!firstIface || (*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        luaL_unref(L, LUA_REGISTRYINDEX, tableRef);
        lua_state_release_ref(L);
        (*env)->DeleteLocalRef(env, handler);
        (*env)->DeleteLocalRef(env, proxyCls);
        (*env)->DeleteLocalRef(env, ifaceArray);
        lua_pushnil(L);
        lua_pushstring(L, "failed to read first interface");
        return 2;
    }

    jclass ifaceCls = (*env)->GetObjectClass(env, firstIface);
    if (!ifaceCls || (*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        luaL_unref(L, LUA_REGISTRYINDEX, tableRef);
        lua_state_release_ref(L);
        (*env)->DeleteLocalRef(env, firstIface);
        (*env)->DeleteLocalRef(env, handler);
        (*env)->DeleteLocalRef(env, proxyCls);
        (*env)->DeleteLocalRef(env, ifaceArray);
        lua_pushnil(L);
        lua_pushstring(L, "failed to resolve interface class");
        return 2;
    }

    jmethodID getClassLoader = (*env)->GetMethodID(env, ifaceCls, "getClassLoader", "()Ljava/lang/ClassLoader;");
    if (!getClassLoader || (*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        luaL_unref(L, LUA_REGISTRYINDEX, tableRef);
        lua_state_release_ref(L);
        (*env)->DeleteLocalRef(env, ifaceCls);
        (*env)->DeleteLocalRef(env, firstIface);
        (*env)->DeleteLocalRef(env, handler);
        (*env)->DeleteLocalRef(env, proxyCls);
        (*env)->DeleteLocalRef(env, ifaceArray);
        lua_pushnil(L);
        lua_pushstring(L, "getClassLoader not found");
        return 2;
    }

    jobject classLoader = (*env)->CallObjectMethod(env, firstIface, getClassLoader);
    (*env)->DeleteLocalRef(env, ifaceCls);
    (*env)->DeleteLocalRef(env, firstIface);

    // 调用 newProxyInstance
    jobject proxy = (*env)->CallStaticObjectMethod(env, proxyCls, newProxy,
        classLoader, ifaceArray, handler);

    (*env)->DeleteLocalRef(env, classLoader);
    (*env)->DeleteLocalRef(env, ifaceArray);
    (*env)->DeleteLocalRef(env, handler);
    (*env)->DeleteLocalRef(env, proxyCls);

    if (!proxy || (*env)->ExceptionCheck(env)) {
        (*env)->ExceptionDescribe(env);
        (*env)->ExceptionClear(env);
        luaL_unref(L, LUA_REGISTRYINDEX, tableRef);
        lua_state_release_ref(L);
        lua_pushnil(L);
        lua_pushstring(L, "failed to create proxy");
        return 2;
    }

    new_java_object_ud(L, proxy);
    (*env)->DeleteLocalRef(env, proxy);
    return 1;
}

// ========== java.newArray ==========
static int java_newArray(lua_State* L) {
    const char* typeName = luaL_checkstring(L, 1);
    int size = (int)luaL_checkinteger(L, 2);
    JNIEnv* env = getEnv();

    // 防御：负数长度会让 Array.newInstance 抛 NegativeArraySizeException 并返回
    // NULL，之后 NewGlobalRef(NULL) 与数组访问会崩溃。
    if (size < 0) {
        lua_pushnil(L);
        lua_pushstring(L, "array size must be >= 0");
        return 2;
    }

    JavaArray* arr = (JavaArray*)lua_newuserdatauv(L, sizeof(JavaArray), 0);
    arr->length = size;

    if (strcmp(typeName, "int") == 0 || strcmp(typeName, "java.lang.Integer") == 0) {
        jclass intCls = (*env)->FindClass(env, "java/lang/Integer");
        jfieldID typeField = (*env)->GetStaticFieldID(env, intCls, "TYPE", "Ljava/lang/Class;");
        jclass intTypeCls = (jclass)(*env)->GetStaticObjectField(env, intCls, typeField);
        jclass arrCls = (*env)->FindClass(env, "java/lang/reflect/Array");
        jmethodID newArr = (*env)->GetStaticMethodID(env, arrCls, "newInstance",
            "(Ljava/lang/Class;I)Ljava/lang/Object;");
        jobject arrayObj = (*env)->CallStaticObjectMethod(env, arrCls, newArr, intTypeCls, size);
        arr->arrayObj = (*env)->NewGlobalRef(env, arrayObj);
        arr->elementType = 'I';
        arr->elementClass = (*env)->NewWeakGlobalRef(env, intTypeCls);
        (*env)->DeleteLocalRef(env, arrayObj);
        (*env)->DeleteLocalRef(env, arrCls);
        (*env)->DeleteLocalRef(env, intTypeCls);
        (*env)->DeleteLocalRef(env, intCls);
    } else if (strcmp(typeName, "double") == 0 || strcmp(typeName, "java.lang.Double") == 0) {
        jclass dblCls = (*env)->FindClass(env, "java/lang/Double");
        jfieldID typeField = (*env)->GetStaticFieldID(env, dblCls, "TYPE", "Ljava/lang/Class;");
        jclass dblTypeCls = (jclass)(*env)->GetStaticObjectField(env, dblCls, typeField);
        jclass arrCls = (*env)->FindClass(env, "java/lang/reflect/Array");
        jmethodID newArr = (*env)->GetStaticMethodID(env, arrCls, "newInstance",
            "(Ljava/lang/Class;I)Ljava/lang/Object;");
        jobject arrayObj = (*env)->CallStaticObjectMethod(env, arrCls, newArr, dblTypeCls, size);
        arr->arrayObj = (*env)->NewGlobalRef(env, arrayObj);
        arr->elementType = 'D';
        arr->elementClass = (*env)->NewWeakGlobalRef(env, dblTypeCls);
        (*env)->DeleteLocalRef(env, arrayObj);
        (*env)->DeleteLocalRef(env, arrCls);
        (*env)->DeleteLocalRef(env, dblTypeCls);
        (*env)->DeleteLocalRef(env, dblCls);
    } else if (strcmp(typeName, "boolean") == 0 || strcmp(typeName, "java.lang.Boolean") == 0) {
        jclass boolCls = (*env)->FindClass(env, "java/lang/Boolean");
        jfieldID typeField = (*env)->GetStaticFieldID(env, boolCls, "TYPE", "Ljava/lang/Class;");
        jclass boolTypeCls = (jclass)(*env)->GetStaticObjectField(env, boolCls, typeField);
        jclass arrCls = (*env)->FindClass(env, "java/lang/reflect/Array");
        jmethodID newArr = (*env)->GetStaticMethodID(env, arrCls, "newInstance",
            "(Ljava/lang/Class;I)Ljava/lang/Object;");
        jobject arrayObj = (*env)->CallStaticObjectMethod(env, arrCls, newArr, boolTypeCls, size);
        arr->arrayObj = (*env)->NewGlobalRef(env, arrayObj);
        arr->elementType = 'Z';
        arr->elementClass = (*env)->NewWeakGlobalRef(env, boolTypeCls);
        (*env)->DeleteLocalRef(env, arrayObj);
        (*env)->DeleteLocalRef(env, arrCls);
        (*env)->DeleteLocalRef(env, boolTypeCls);
        (*env)->DeleteLocalRef(env, boolCls);
    } else if (strcmp(typeName, "String") == 0 || strcmp(typeName, "java.lang.String") == 0) {
        jclass strCls = (*env)->FindClass(env, "java/lang/String");
        jclass arrCls = (*env)->FindClass(env, "java/lang/reflect/Array");
        jmethodID newArr = (*env)->GetStaticMethodID(env, arrCls, "newInstance",
            "(Ljava/lang/Class;I)Ljava/lang/Object;");
        jobject arrayObj = (*env)->CallStaticObjectMethod(env, arrCls, newArr, strCls, size);
        arr->arrayObj = (*env)->NewGlobalRef(env, arrayObj);
        arr->elementType = 'S';
        arr->elementClass = (*env)->NewWeakGlobalRef(env, strCls);
        (*env)->DeleteLocalRef(env, arrayObj);
        (*env)->DeleteLocalRef(env, arrCls);
        (*env)->DeleteLocalRef(env, strCls);
    } else {
        lua_pushnil(L);
        lua_pushfstring(L, "unsupported array type: %s", typeName);
        return 2;
    }

    luaL_getmetatable(L, JAVAARRAY_META);
    lua_setmetatable(L, -2);
    return 1;
}

// ========== 库函数 ==========
static int java_import(lua_State* L) {
    const char* className = luaL_checkstring(L, 1);
    JNIEnv* env = getEnv();
    jclass cls = resolve_class(env, className);
    if (!cls) {
        return luaL_error(L, "class not found: %s (if it lives in a jar, call java.load first)", className);
    }
    new_java_class_ud(L, cls);
    (*env)->DeleteLocalRef(env, cls);
    return 1;
}

// ========== java.load(path, ...) ==========
// 运行期附加 JAR/ZIP 或 class 目录。
// 最后一个参数可以是选项表 {natives=true}，请求提取并绑定 JAR 内本地库。
// 返回：新增条目数、本次告警列表（table）。
static int java_load(lua_State* L) {
    int top = lua_gettop(L);
    int natives = 0;
    if (top >= 1 && lua_istable(L, top)) {
        lua_getfield(L, top, "natives");
        natives = lua_toboolean(L, -1);
        lua_pop(L, 1);
        top--;
    }
    int n = top;
    if (n == 0) return luaL_error(L, "java.load requires at least one path");

    JNIEnv* env = getEnv();
    jclass cls = (*env)->FindClass(env, "com/luajava/JarLoader");
    if (!cls || (*env)->ExceptionCheck(env)) {
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        return luaL_error(L, "java.load is unavailable: JarLoader not found");
    }
    jmethodID mid = (*env)->GetStaticMethodID(env, cls, "load", "(Ljava/lang/String;Z)I");
    if (!mid || (*env)->ExceptionCheck(env)) {
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        (*env)->DeleteLocalRef(env, cls);
        return luaL_error(L, "java.load is unavailable: JarLoader.load missing");
    }

    // 丢弃上一次调用遗留的告警，保证返回值只描述本次加载。
    jmethodID drain = (*env)->GetStaticMethodID(env, cls, "drainWarnings", "()[Ljava/lang/String;");
    if (!drain) {
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    } else {
        jobject old = (*env)->CallStaticObjectMethod(env, cls, drain);
        if (old) (*env)->DeleteLocalRef(env, old);
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    }

    int total = 0;
    for (int i = 1; i <= n; i++) {
        size_t len = 0;
        const char* path = luaL_checklstring(L, i, &len);
        jstring jpath = utf8_to_jstring(env, path, len);
        jint added = jpath
            ? (*env)->CallStaticIntMethod(env, cls, mid, jpath, (jboolean)(natives ? JNI_TRUE : JNI_FALSE))
            : 0;
        if (jpath) (*env)->DeleteLocalRef(env, jpath);
        if ((*env)->ExceptionCheck(env)) {
            char* msg = take_java_exception_message(env);
            (*env)->DeleteLocalRef(env, cls);
            lua_pushfstring(L, "java.load failed: %s", msg ? msg : "unknown error");
            free(msg);
            return lua_error(L);
        }
        total += (int)added;
    }

    int warnCount = 0;
    if (drain) {
        jobjectArray arr = (jobjectArray)(*env)->CallStaticObjectMethod(env, cls, drain);
        if ((*env)->ExceptionCheck(env)) {
            (*env)->ExceptionClear(env);
            arr = NULL;
        }
        lua_createtable(L, arr ? (*env)->GetArrayLength(env, arr) : 0, 0);
        if (arr) {
            jsize count = (*env)->GetArrayLength(env, arr);
            for (jsize i = 0; i < count; i++) {
                jstring js = (jstring)(*env)->GetObjectArrayElement(env, arr, i);
                const char* s = js ? (*env)->GetStringUTFChars(env, js, NULL) : NULL;
                lua_pushstring(L, s ? s : "");
                if (s) (*env)->ReleaseStringUTFChars(env, js, s);
                if (js) (*env)->DeleteLocalRef(env, js);
                lua_rawseti(L, -2, ++warnCount);
            }
            (*env)->DeleteLocalRef(env, arr);
        }
    } else {
        lua_createtable(L, 0, 0);
    }

    (*env)->DeleteLocalRef(env, cls);
    lua_pushinteger(L, total);
    lua_insert(L, -2);
    return 2;
}

static int java_toString(lua_State* L) {
    return java_object_tostring(L);
}

// ========== 创建元表 ==========
static void create_metatables(lua_State* L) {
    luaL_newmetatable(L, JAVACLASS_META);
    lua_pushstring(L, "__call");     lua_pushcfunction(L, java_class_call);     lua_settable(L, -3);
    lua_pushstring(L, "__index");    lua_pushcfunction(L, java_class_index);    lua_settable(L, -3);
    lua_pushstring(L, "__newindex"); lua_pushcfunction(L, java_class_newindex); lua_settable(L, -3);
    lua_pushstring(L, "__tostring"); lua_pushcfunction(L, java_class_tostring); lua_settable(L, -3);
    lua_pop(L, 1);

    luaL_newmetatable(L, JAVAOBJECT_META);
    lua_pushstring(L, "__call");     lua_pushcfunction(L, java_object_call);     lua_settable(L, -3);
    lua_pushstring(L, "__index");    lua_pushcfunction(L, java_object_index);    lua_settable(L, -3);
    lua_pushstring(L, "__newindex"); lua_pushcfunction(L, java_object_newindex); lua_settable(L, -3);
    lua_pushstring(L, "__tostring"); lua_pushcfunction(L, java_object_tostring); lua_settable(L, -3);
    lua_pushstring(L, "__gc");       lua_pushcfunction(L, java_object_gc);       lua_settable(L, -3);
    lua_pop(L, 1);

    luaL_newmetatable(L, METHODLOOKUP_META);
    lua_pushstring(L, "__call"); lua_pushcfunction(L, method_lookup_call); lua_settable(L, -3);
    lua_pushstring(L, "__gc");   lua_pushcfunction(L, method_lookup_gc);   lua_settable(L, -3);
    lua_pop(L, 1);

    luaL_newmetatable(L, JAVAARRAY_META);
    lua_pushstring(L, "__index");    lua_pushcfunction(L, java_array_index);    lua_settable(L, -3);
    lua_pushstring(L, "__newindex"); lua_pushcfunction(L, java_array_newindex); lua_settable(L, -3);
    lua_pushstring(L, "__len");      lua_pushcfunction(L, java_array_len);      lua_settable(L, -3);
    lua_pushstring(L, "__tostring"); lua_pushcfunction(L, java_array_tostring); lua_settable(L, -3);
    lua_pushstring(L, "__gc");       lua_pushcfunction(L, java_array_gc);       lua_settable(L, -3);
    lua_pop(L, 1);

    luaL_newmetatable(L, JAVATABLE_META);
    lua_pushstring(L, "__index");    lua_pushcfunction(L, java_table_index);    lua_settable(L, -3);
    lua_pushstring(L, "__newindex"); lua_pushcfunction(L, java_table_newindex); lua_settable(L, -3);
    lua_pushstring(L, "__len");      lua_pushcfunction(L, java_table_len);      lua_settable(L, -3);
    lua_pushstring(L, "__pairs");    lua_pushcfunction(L, java_table_pairs);    lua_settable(L, -3);
    lua_pushstring(L, "__gc");       lua_pushcfunction(L, java_table_gc);       lua_settable(L, -3);
    lua_pop(L, 1);
}


int promise_next_id = 1;
PromiseEntry* promise_registry = NULL;   // 链表（清理遍历用）

// O(1) 查找的哈希桶：桶下标 = id % promose_bucket_count，桶内按 hnext 链接。
// 旧实现是链表线性扫（promise_find × 每次 checkPromise/complete/await），
// 未消费 Promise 一多就变成 O(N²)。
#define PROMISE_INITIAL_BUCKETS 1024
static PromiseEntry** promose_hash = NULL;
static int promose_bucket_count = PROMISE_INITIAL_BUCKETS;
static int promose_count = 0;

static void promose_hash_grow(void) {
    if (promose_count <= promose_bucket_count * 0.75) return;
    int old_count = promose_bucket_count;
    PromiseEntry** old = promose_hash;
    promose_bucket_count *= 2;
    promose_hash = (PromiseEntry**)calloc(promose_bucket_count, sizeof(PromiseEntry*));
    for (int i = 0; i < old_count; i++) {
        PromiseEntry* e = old[i];
        while (e) {
            PromiseEntry* next = e->hnext;
            unsigned int h = (unsigned int)e->id % (unsigned int)promose_bucket_count;
            e->hnext = promose_hash[h];
            promose_hash[h] = e;
            e = next;
        }
    }
    if (old) free(old);
}

// 查找条目（调用方须持有 promise_mutex）
PromiseEntry* promise_find(int id) {
    if (id <= 0) return NULL;
    if (!promose_hash) return NULL;
    unsigned int h = (unsigned int)id % (unsigned int)promose_bucket_count;
    PromiseEntry* e = promose_hash[h];
    while (e) { if (e->id == id) return e; e = e->hnext; }
    return NULL;
}

// 从链表与哈希桶摘除并释放条目（调用方须持有 promise_mutex）
void promise_remove(PromiseEntry* target) {
    if (!target) return;
    PromiseEntry** pp = &promise_registry;
    while (*pp) {
        if (*pp == target) { *pp = target->next; break; }
        pp = &(*pp)->next;
    }
    if (promose_hash) {
        unsigned int h = (unsigned int)target->id % (unsigned int)promose_bucket_count;
        PromiseEntry** hp = &promose_hash[h];
        while (*hp) {
            if (*hp == target) { *hp = target->hnext; break; }
            hp = &(*hp)->hnext;
        }
    }
    if (target->result) free(target->result);
    free(target);
    if (promose_count > 0) promose_count--;
}

static int java_promise(lua_State* L) {
    pthread_mutex_lock(&promise_mutex);
    if (!promose_hash) {
        promose_hash = (PromiseEntry**)calloc(promose_bucket_count, sizeof(PromiseEntry*));
    }
    PromiseEntry* entry = (PromiseEntry*)malloc(sizeof(PromiseEntry));
    entry->id = promise_next_id++;
    entry->co = NULL;
    entry->owner = L;
    entry->callbackRef = LUA_NOREF;
    entry->done = 0;
    entry->expandArrays = lua_toboolean(L, 1);
    entry->result = NULL;
    entry->next = promise_registry;
    promise_registry = entry;
    unsigned int h = (unsigned int)entry->id % (unsigned int)promose_bucket_count;
    entry->hnext = promose_hash[h];
    promose_hash[h] = entry;
    promose_count++;
    promose_hash_grow();
    pthread_mutex_unlock(&promise_mutex);
    lua_pushinteger(L, entry->id);
    return 1;
}

static int java_await(lua_State* L) {
    int id = (int)luaL_checkinteger(L, 1);
    pthread_mutex_lock(&promise_mutex);
    PromiseEntry* entry = promise_find(id);
    if (!entry) {
        pthread_mutex_unlock(&promise_mutex);
        return luaL_error(L, "promise not found: %d", id);
    }
    if (entry->done) {
        // 已完成：不挂起，直接按 checkPromise 的结果语义返回
        char* r = entry->result ? strdup(entry->result) : NULL;
        pthread_mutex_unlock(&promise_mutex);
        int n = r ? java_push_parsed_result(L, r) : 0;
        free(r);
        return n;
    }
    entry->co = L;
    pthread_mutex_unlock(&promise_mutex);
    return lua_yield(L, 0);
}

// ========== 回调注册：java.onComplete(id, callback) ==========
// 回调签名：callback(err, result...)
//   err == nil    ：成功，result... 与 checkPromise 返回值语义一致
//   err == string ：失败，内容为 E: 后的错误信息
// 若任务已完成则立即派发（处理"先完成再注册回调"的竞态）。
static int java_onComplete(lua_State* L) {
    int id = (int)luaL_checkinteger(L, 1);
    luaL_checktype(L, 2, LUA_TFUNCTION);

    pthread_mutex_lock(&promise_mutex);
    PromiseEntry* e = promise_find(id);
    if (!e) {
        pthread_mutex_unlock(&promise_mutex);
        return luaL_error(L, "promise not found: %d", id);
    }
    // 同一 promise 重复 then：释放旧回调引用（后者覆盖）
    if (e->callbackRef != LUA_NOREF) luaL_unref(L, LUA_REGISTRYINDEX, e->callbackRef);
    e->owner = L;
    lua_pushvalue(L, 2);
    e->callbackRef = luaL_ref(L, LUA_REGISTRYINDEX);

    int alreadyDone = e->done;
    lua_State* owner = e->owner;
    int cbRef = e->callbackRef;
    char* result = NULL;
    if (alreadyDone) {
        result = e->result ? strdup(e->result) : NULL;
        e->callbackRef = LUA_NOREF;
        promise_remove(e);
    }
    pthread_mutex_unlock(&promise_mutex);

    if (alreadyDone) {
        dispatch_callback(owner, cbRef, result);
        if (result) free(result);
    }
    return 0;
}

// ========== java.yield(ms)：让出 lua_mutex，等待回调派发 ==========
// 主线程在 _doFile/_doString 期间持有递归锁 lua_mutex，工作线程的
// dispatch_callback 拿不到锁，回调会一直阻塞到脚本结束。
// java.yield 短暂释放 lua_mutex 再重新获取，给工作线程执行回调的机会。
// 等待循环应使用 java.yield 替代 Thread.sleep（后者不释放 lua_mutex）。
static int java_yield(lua_State* L) {
    long ms = (long)luaL_optinteger(L, 1, 10);
    if (ms < 0) ms = 0;
    pthread_mutex_unlock(&lua_mutex);
#if defined(_WIN32)
    // Windows 下用 Sleep：没有 EINTR，休眠不会被回调打断
    if (ms > 0) Sleep((DWORD)ms);
#else
    struct timespec req, rem;
    req.tv_sec = ms / 1000;
    req.tv_nsec = (ms % 1000) * 1000000L;
    while (nanosleep(&req, &rem) == -1) {
        if (errno == EINTR) { req = rem; continue; }
        break;
    }
#endif
    pthread_mutex_lock(&lua_mutex);
    return 0;
}

static int java_complete(lua_State* L) {
    int id = (int)luaL_checkinteger(L, 1);
    int nargs = lua_gettop(L) - 1;

    pthread_mutex_lock(&promise_mutex);
    PromiseEntry* entry = promise_find(id);
    if (!entry) {
        pthread_mutex_unlock(&promise_mutex);
        return luaL_error(L, "promise not found: %d", id);
    }
    if (entry->done) {
        pthread_mutex_unlock(&promise_mutex);
        return 0;
    }

    lua_State* co = entry->co;
    // 写结果：保留 Lua 值类型前缀（I:/N:/B:/S:/O:），与 checkPromise 的
    // 解析器（java_push_parsed_result）语义一致。旧实现统一写 'S:' 会把
    // 数字/布尔变成字符串（布尔还会被解析器当 nil）。
    if (nargs > 0) {
        char* res = NULL;
        int t = lua_type(L, 2);
        if (t == LUA_TNUMBER) {
            char buf[64];
            if (lua_isinteger(L, 2)) {
                int n = snprintf(buf, sizeof(buf), "%lld", (long long)lua_tointeger(L, 2));
                res = malloc(n + 3);
                res[0] = 'I'; res[1] = ':';
                memcpy(res + 2, buf, n);
                res[n + 2] = '\0';
            } else {
                int n = snprintf(buf, sizeof(buf), "%.17g", (double)lua_tonumber(L, 2));
                res = malloc(n + 3);
                res[0] = 'N'; res[1] = ':';
                memcpy(res + 2, buf, n);
                res[n + 2] = '\0';
            }
        } else if (t == LUA_TBOOLEAN) {
            const char* b = lua_toboolean(L, 2) ? "true" : "false";
            size_t len = strlen(b);
            res = malloc(len + 3);
            res[0] = 'B'; res[1] = ':';
            memcpy(res + 2, b, len);
            res[len + 2] = '\0';
        } else if (t == LUA_TUSERDATA) {
            // Java 对象（类/对象/数组/表）注册到对象池，结果形如 O:<id>
            JNIEnv* env = getEnv();
            if (env) {
                jclass agentCls = (*env)->FindClass(env, "com/luajava/LuaAgent");
                jobject obj = java_ud_to_object(L, 2);
                jmethodID regMid = (*env)->GetStaticMethodID(env, agentCls,
                        "registerObjectStrong", "(Ljava/lang/Object;)I");
                if (obj && regMid) {
                    jint oid = (*env)->CallStaticIntMethod(env, agentCls, regMid, obj);
                    char buf[32];
                    int n = snprintf(buf, sizeof(buf), "%d", (int)oid);
                    res = malloc(n + 3);
                    res[0] = 'O'; res[1] = ':';
                    memcpy(res + 2, buf, n);
                    res[n + 2] = '\0';
                }
                if (obj) (*env)->DeleteLocalRef(env, obj);
                if (agentCls) (*env)->DeleteLocalRef(env, agentCls);
            }
        }
        if (!res) {
            size_t len;
            const char* s = lua_tolstring(L, 2, &len);
            if (s) {
                res = malloc(len + 3);
                res[0] = 'S'; res[1] = ':';
                memcpy(res + 2, s, len);
                res[len + 2] = '\0';
            }
        }
        if (res) {
            if (entry->result) free(entry->result);
            entry->result = res;
        }
    }
    entry->done = 1;

    int cbRef = entry->callbackRef;
    lua_State* owner = entry->owner;
    char* rcopy = NULL;
    if (cbRef != LUA_NOREF) {
        rcopy = entry->result ? strdup(entry->result) : NULL;
        entry->callbackRef = LUA_NOREF;
        promise_remove(entry);
    }
    pthread_mutex_unlock(&promise_mutex);

    // 恢复挂起的协程（不持 promise_mutex，避免协程内再调 java API 死锁）
    if (co) {
        for (int i = 2; i <= nargs + 1; i++) {
            lua_pushvalue(L, i);
            lua_xmove(L, co, 1);
        }
        int nres;
        int rc = lua_resume(co, L, nargs, &nres);
        if (rc == LUA_OK && nres > 0) {
            // 和 LuaAgent_complete 的异步恢复路径一样：取走 await 后留在协程栈上的
            // 返回值，否则 coroutine.status() 永远 suspended。
            lua_pop(co, nres);
        } else if (rc != LUA_OK && rc != LUA_YIELD) {
            const char* msg = lua_tostring(co, -1);
            fprintf(stderr, "java.complete resume error: %s\n", msg ? msg : "unknown");
            lua_pop(co, 1);
        }
    }

    if (rcopy) {
        dispatch_callback(owner, cbRef, rcopy);
        free(rcopy);
    }
    return 0;
}


// ========== 跨语言全局存储 (哈希表优化版) ==========
#define INITIAL_BUCKETS 1024

typedef struct StoreEntry {
    char* key;
    int type;
    union {
        lua_Number numVal;
        lua_Integer intVal;
        char* strVal;
        int boolVal;
    } value;
    int isInteger;
    struct StoreEntry* next;
} StoreEntry;

static StoreEntry** store_hash = NULL;
static int bucket_count = INITIAL_BUCKETS;
static int total_entries = 0;

// FNV-1a 哈希算法 (快速且分布均匀)
static unsigned int hash_key(const char* key) {
    unsigned int hash = 2166136261u;
    while (*key) {
        hash ^= (unsigned char)(*key++);
        hash *= 16777619u;
    }
    return hash;
}

// 查找或创建条目 (减少重复代码)
static StoreEntry* find_or_create_entry(lua_State* L, const char* key, int create) {
    if (!store_hash) {
        store_hash = (StoreEntry**)calloc(bucket_count, sizeof(StoreEntry*));
    }
    
    unsigned int h = hash_key(key) % bucket_count;
    StoreEntry* e = store_hash[h];
    while (e) {
        if (strcmp(e->key, key) == 0) return e;
        e = e->next;
    }
    
    if (!create) return NULL;
    
    // 负载因子超过0.75时扩容
    if (total_entries > bucket_count * 0.75) {
        int old_count = bucket_count;
        bucket_count *= 2;
        StoreEntry** new_hash = (StoreEntry**)calloc(bucket_count, sizeof(StoreEntry*));
        
        for (int i = 0; i < old_count; i++) {
            StoreEntry* entry = store_hash[i];
            while (entry) {
                StoreEntry* next = entry->next;
                unsigned int new_h = hash_key(entry->key) % bucket_count;
                entry->next = new_hash[new_h];
                new_hash[new_h] = entry;
                entry = next;
            }
        }
        free(store_hash);
        store_hash = new_hash;
        h = hash_key(key) % bucket_count;
    }
    
    e = (StoreEntry*)malloc(sizeof(StoreEntry));
    e->key = strdup(key);
    e->value.strVal = NULL;
    e->type = LUA_TNIL;
    e->isInteger = 0;
    e->next = store_hash[h];
    store_hash[h] = e;
    total_entries++;
    return e;
}

static int java_store(lua_State* L) {
    const char* key = luaL_checkstring(L, 1);
    StoreEntry* e = find_or_create_entry(L, key, 1);
    
    // 释放旧字符串 (仅当之前存储的是字符串)
    if (e->type == LUA_TSTRING && e->value.strVal) {
        free(e->value.strVal);
        e->value.strVal = NULL;
    }
    
    int t = lua_type(L, 2);
    e->type = t;
    
    switch (t) {
        case LUA_TNUMBER:
            if (lua_isinteger(L, 2)) {
                e->value.intVal = lua_tointeger(L, 2);
                e->isInteger = 1;
            } else {
                e->value.numVal = lua_tonumber(L, 2);
                e->isInteger = 0;
            }
            break;
        case LUA_TSTRING:
            e->value.strVal = strdup(lua_tostring(L, 2));
            break;
        case LUA_TBOOLEAN:
            e->value.boolVal = lua_toboolean(L, 2);
            break;
        default:
            e->type = LUA_TNIL;
            break;
    }
    return 0;
}

static int java_fetch(lua_State* L) {
    const char* key = luaL_checkstring(L, 1);
    
    if (!store_hash) {
        lua_pushnil(L);
        return 1;
    }
    
    unsigned int h = hash_key(key) % bucket_count;
    StoreEntry* e = store_hash[h];
    while (e) {
        if (strcmp(e->key, key) == 0) {
            switch (e->type) {
                case LUA_TNUMBER:
                    if (e->isInteger) lua_pushinteger(L, e->value.intVal);
                    else lua_pushnumber(L, e->value.numVal);
                    break;
                case LUA_TSTRING:
                    lua_pushstring(L, e->value.strVal);
                    break;
                case LUA_TBOOLEAN:
                    lua_pushboolean(L, e->value.boolVal);
                    break;
                default:
                    lua_pushnil(L);
                    break;
            }
            return 1;
        }
        e = e->next;
    }
    lua_pushnil(L);
    return 1;
}

// 列出当前进程 store 中所有键值对，返回一个 Lua 表（key -> value）
static int java_listall(lua_State* L) {
    lua_newtable(L);
    if (!store_hash) return 1;

    for (int i = 0; i < bucket_count; i++) {
        StoreEntry* e = store_hash[i];
        while (e) {
            // nil 值的条目跳过（rawset 为 nil 等价于删除键）
            if (e->type != LUA_TNIL) {
                switch (e->type) {
                    case LUA_TNUMBER:
                        if (e->isInteger) lua_pushinteger(L, e->value.intVal);
                        else lua_pushnumber(L, e->value.numVal);
                        break;
                    case LUA_TSTRING:
                        lua_pushstring(L, e->value.strVal);
                        break;
                    case LUA_TBOOLEAN:
                        lua_pushboolean(L, e->value.boolVal);
                        break;
                    default:
                        lua_pushnil(L);
                        break;
                }
                // lua_setfield 按字面字符串设置字段，任意 key 均可
                lua_setfield(L, -2, e->key);
            }
            e = e->next;
        }
    }
    return 1;
}

static int java_deleteStore(lua_State* L) {
    const char* key = luaL_checkstring(L, 1);
    
    if (!store_hash) return 0;
    
    unsigned int h = hash_key(key) % bucket_count;
    StoreEntry* prev = NULL;
    StoreEntry* e = store_hash[h];
    
    while (e) {
        if (strcmp(e->key, key) == 0) {
            if (prev) prev->next = e->next;
            else store_hash[h] = e->next;
            
            free(e->key);
            if (e->type == LUA_TSTRING && e->value.strVal) {
                free(e->value.strVal);
            }
            free(e);
            total_entries--;
            return 0;
        }
        prev = e;
        e = e->next;
    }
    return 0;
}

// 清理函数 (防止内存泄漏)
static int java_cleanup(lua_State* L) {
    if (!store_hash) return 0;
    
    for (int i = 0; i < bucket_count; i++) {
        StoreEntry* e = store_hash[i];
        while (e) {
            StoreEntry* next = e->next;
            free(e->key);
            if (e->type == LUA_TSTRING && e->value.strVal) {
                free(e->value.strVal);
            }
            free(e);
            e = next;
        }
    }
    free(store_hash);
    store_hash = NULL;
    total_entries = 0;
    return 0;
}
static const luaL_Reg javalib[] = {
    {"import",      java_import},
    {"load",        java_load},
    {"toString",    java_toString},
    {"promise",     java_promise},
    {"await",       java_await},
    {"onComplete",  java_onComplete},
    {"yield",       java_yield},
    {"createProxy", java_createProxy},
    {"complete",    java_complete},
    {"newArray",    java_newArray},
    {"store",       java_store},
    {"fetch",       java_fetch},
    {"listall",     java_listall},
    {"deleteStore", java_deleteStore},
    {"cleanup",     java_cleanup},
    {"runAsync",    java_runAsync},
    {"runAsyncObj", java_runAsyncObj},
    {"getObject",   java_getObject},
    {"checkPromise", java_checkPromise},
    {NULL, NULL}
};


int luaopen_java(lua_State* L) {
    create_metatables(L);
    luaL_newlib(L, javalib);
    return 1;
}
// 供 lualib_async.c 使用的辅助函数
jobject java_get_obj(lua_State* L, int idx) {
    JavaUserdata* ud = (JavaUserdata*)luaL_checkudata(L, idx, JAVAOBJECT_META);
    return ud ? ud->obj : NULL;
}

// 把 Java 相关 userdata 还原为底层对象，返回一个新的局部引用（调用方负责 DeleteLocalRef）。
// 非 Java userdata（如 calc 数组）返回 NULL。
jobject java_ud_to_object(lua_State* L, int idx) {
    JNIEnv* env = getEnv();
    jobject obj = NULL;
    JavaUserdata* ud = (JavaUserdata*)luaL_testudata(L, idx, JAVAOBJECT_META);
    if (ud) obj = ud->obj;
    else if ((ud = (JavaUserdata*)luaL_testudata(L, idx, JAVACLASS_META))) obj = ud->obj;
    else {
        JavaArray* arr = (JavaArray*)luaL_testudata(L, idx, JAVAARRAY_META);
        if (arr) obj = arr->arrayObj;
        else {
            JavaTable* jt = (JavaTable*)luaL_testudata(L, idx, JAVATABLE_META);
            if (jt) obj = jt->obj;
        }
    }
    return obj ? (*env)->NewLocalRef(env, obj) : NULL;
}
