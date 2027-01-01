cmake_minimum_required(VERSION 3.14)

# ========== 从 version.properties 读取版本号 ==========
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/version.properties" VERSION_LINES)
foreach(line ${VERSION_LINES})
    if(line MATCHES "^PROJECT_VERSION=(.*)$")
        set(PROJECT_VERSION "${CMAKE_MATCH_1}")
    endif()
endforeach()

if(NOT PROJECT_VERSION)
    set(PROJECT_VERSION "2.0.0")
    message(WARNING "PROJECT_VERSION not found in version.properties, using default: ${PROJECT_VERSION}")
endif()

project(LuaJavaNE VERSION ${PROJECT_VERSION} LANGUAGES C)

# ========== 1. 自动检测 Lua 源码 ==========
# 查找 lua/lua-* 目录
file(GLOB LUA_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/lua/lua-*")
if(NOT LUA_DIRS)
    message(FATAL_ERROR "No Lua source directory found in lua/")
endif()

# 使用第一个匹配的目录
list(GET LUA_DIRS 0 LUA_BASE_DIR)
set(LUA_DIR "${LUA_BASE_DIR}/src")

if(NOT EXISTS "${LUA_DIR}")
    message(FATAL_ERROR "Lua source directory not found: ${LUA_DIR}")
endif()

message(STATUS "Using Lua source: ${LUA_DIR}")

# 收集所有 .c 文件
file(GLOB LUA_CORE_SRCS "${LUA_DIR}/*.c")
if(NOT LUA_CORE_SRCS)
    message(FATAL_ERROR "No .c files found in ${LUA_DIR}")
endif()

# 排除 luac.c（如果存在）
list(REMOVE_ITEM LUA_CORE_SRCS "${LUA_DIR}/luac.c")

add_library(lua STATIC ${LUA_CORE_SRCS})
target_include_directories(lua PUBLIC "${LUA_DIR}")
set_target_properties(lua PROPERTIES POSITION_INDEPENDENT_CODE ON)

# ===== 关键修改：启用动态库加载 =====
if(WIN32)
    # Windows 没有 dlfcn.h：Lua 走 LUA_USE_WINDOWS，package.loadlib 由 LoadLibraryA 实现
    target_compile_definitions(lua PRIVATE LUA_USE_WINDOWS)
else()
    target_compile_definitions(lua PRIVATE LUA_USE_DLOPEN)
endif()

if(UNIX)
    target_link_libraries(lua PUBLIC m dl)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_compile_definitions(lua PRIVATE LUA_USE_LINUX)
endif()

if(MSVC)
    # Lua 源码里的 strncpy 等会触发 C4996，且源码按 UTF-8 保存
    target_compile_definitions(lua PRIVATE _CRT_SECURE_NO_WARNINGS)
    target_compile_options(lua PRIVATE /utf-8)
endif()

# ========== 2. 查找 JNI（不强制 AWT） ==========
# 旧版 CMake 的 FindJNI 把 JAVA_AWT_LIBRARY（jawt）列为必需项，headless JDK
# （openjdk-*-headless、Termux 等）没有 libjawt 时会直接判定 JNI 未找到。
# 本项目不使用 AWT，只需要 jni.h 与 libjvm，因此这里把 AWT 视为可选。

set(_JNI_INCLUDE_DIRS "")
set(_JNI_JVM_LIBRARY "")

# 2.1 先交给 CMake 查找（可处理 macOS framework / Windows 布局）。
#     即使 FindJNI 因缺少 AWT 而判定失败，它仍会填充头文件与 libjvm 变量。
find_package(JNI QUIET)
if(JNI_INCLUDE_DIRS)
    set(_JNI_INCLUDE_DIRS ${JNI_INCLUDE_DIRS})
endif()
if(JAVA_JVM_LIBRARY)
    set(_JNI_JVM_LIBRARY "${JAVA_JVM_LIBRARY}")
endif()

# 缓存中可能是已卸载/升级前的 JDK 路径，先校验再采用
if(_JNI_INCLUDE_DIRS)
    set(_jni_h_found FALSE)
    foreach(_inc IN LISTS _JNI_INCLUDE_DIRS)
        if(NOT IS_DIRECTORY "${_inc}")
            set(_JNI_INCLUDE_DIRS "")
            break()
        endif()
        if(EXISTS "${_inc}/jni.h")
            set(_jni_h_found TRUE)
        endif()
    endforeach()
    if(NOT _jni_h_found)
        set(_JNI_INCLUDE_DIRS "")
    endif()
endif()
if(_JNI_JVM_LIBRARY AND NOT EXISTS "${_JNI_JVM_LIBRARY}")
    set(_JNI_JVM_LIBRARY "")
endif()

# 2.2 缺失时按 JAVA_HOME 手工定位
if(NOT _JNI_INCLUDE_DIRS OR NOT _JNI_JVM_LIBRARY)
    set(_JAVA_HOME_CANDIDATES "")

    if(JAVA_HOME)
        list(APPEND _JAVA_HOME_CANDIDATES "${JAVA_HOME}")
    endif()
    if(DEFINED ENV{JAVA_HOME} AND NOT "$ENV{JAVA_HOME}" STREQUAL "")
        list(APPEND _JAVA_HOME_CANDIDATES "$ENV{JAVA_HOME}")
    endif()
    if(DEFINED ENV{JDK_HOME} AND NOT "$ENV{JDK_HOME}" STREQUAL "")
        list(APPEND _JAVA_HOME_CANDIDATES "$ENV{JDK_HOME}")
    endif()

    if(APPLE)
        execute_process(COMMAND /usr/libexec/java_home
            OUTPUT_VARIABLE _MAC_JAVA_HOME
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET)
        if(_MAC_JAVA_HOME)
            list(APPEND _JAVA_HOME_CANDIDATES "${_MAC_JAVA_HOME}")
        endif()
    endif()

    # 从 PATH 中的 javac 反推 JAVA_HOME（REALPATH 会展开 alternatives 软链）
    find_program(_JAVAC_EXECUTABLE NAMES javac)
    if(_JAVAC_EXECUTABLE)
        get_filename_component(_JAVAC_REAL "${_JAVAC_EXECUTABLE}" REALPATH)
        get_filename_component(_JAVAC_BIN_DIR "${_JAVAC_REAL}" DIRECTORY)
        get_filename_component(_JAVA_HOME_FROM_JAVAC "${_JAVAC_BIN_DIR}" DIRECTORY)
        list(APPEND _JAVA_HOME_CANDIDATES "${_JAVA_HOME_FROM_JAVAC}")
    endif()

    if(NOT _JNI_INCLUDE_DIRS)
        foreach(_home IN LISTS _JAVA_HOME_CANDIDATES)
            if(EXISTS "${_home}/include/jni.h")
                list(APPEND _JNI_INCLUDE_DIRS "${_home}/include")
                file(GLOB _JNI_MD_HEADERS "${_home}/include/*/jni_md.h")
                foreach(_md IN LISTS _JNI_MD_HEADERS)
                    get_filename_component(_md_dir "${_md}" DIRECTORY)
                    list(APPEND _JNI_INCLUDE_DIRS "${_md_dir}")
                endforeach()
                break()
            endif()
        endforeach()
    endif()

    if(NOT _JNI_JVM_LIBRARY)
        foreach(_home IN LISTS _JAVA_HOME_CANDIDATES)
            foreach(_lib
                    "${_home}/lib/server/libjvm.so"
                    "${_home}/lib/server/libjvm.dylib"
                    "${_home}/jre/lib/server/libjvm.so"
                    "${_home}/jre/lib/server/libjvm.dylib"
                    "${_home}/lib/client/libjvm.so"
                    "${_home}/lib/jvm.lib"
                    "${_home}/bin/server/jvm.dll")
                if(EXISTS "${_lib}")
                    set(_JNI_JVM_LIBRARY "${_lib}")
                    break()
                endif()
            endforeach()
            if(_JNI_JVM_LIBRARY)
                break()
            endif()
        endforeach()
    endif()

    if(NOT _JNI_JVM_LIBRARY)
        find_library(_JNI_JVM_LIBRARY_FOUND NAMES jvm)
        if(_JNI_JVM_LIBRARY_FOUND)
            set(_JNI_JVM_LIBRARY "${_JNI_JVM_LIBRARY_FOUND}")
        endif()
    endif()
endif()

if(NOT _JNI_INCLUDE_DIRS OR NOT _JNI_JVM_LIBRARY)
    message(FATAL_ERROR
        "JNI not found (jni.h and libjvm are required; AWT/jawt is NOT required).\n"
        "Install a JDK 17+ and set JAVA_HOME, or install CMake >= 3.24.")
endif()

set(JNI_INCLUDE_DIRS ${_JNI_INCLUDE_DIRS})
set(JNI_LIBRARIES "${_JNI_JVM_LIBRARY}")
include_directories(${JNI_INCLUDE_DIRS})
message(STATUS "JNI include: ${JNI_INCLUDE_DIRS}")
message(STATUS "JNI jvm library: ${JNI_LIBRARIES}")

# ========== 3. Sleef SIMD 库（默认启用；x86_64 走 AVX2 4 宽向量 API） ==========
# 说明：calc 批量数学函数使用 Sleef 的 d4 向量 API（Sleef_xxxd4_u10/u35avx2），
# 一次处理 4 个 double；仅在 x86+AVX2 下启用向量路径，其余情况回退标量/libm。
option(LUAJAVA_ENABLE_SLEEF "Enable Sleef AVX2 vector math in calc (falls back to libm)" ON)

if(MSVC AND LUAJAVA_ENABLE_SLEEF)
    # 仓库自带的 sleef 头使用 GNU 扩展（__attribute__ / __builtin_*），MSVC 无法解析；
    # 此时 calc 自动回退 libm（标量），结果一致、只是没有向量加速。
    message(STATUS "Sleef disabled on MSVC (vendored headers require GNU extensions)")
    set(LUAJAVA_ENABLE_SLEEF OFF)
endif()

set(NATIVE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/native")
set(SLEEF_DIR "${NATIVE_DIR}/libs/sleef")

set(SLEEF_INCLUDE_DIR "")
set(SLEEF_LIBRARY "")

if(LUAJAVA_ENABLE_SLEEF)
    # 3.1 优先使用仓库内自带的头文件 + 同目录库（版本严格匹配）
    find_library(SLEEF_VENDORED_LIBRARY NAMES sleef libsleef
        PATHS "${SLEEF_DIR}" NO_DEFAULT_PATH)
    if(SLEEF_VENDORED_LIBRARY AND EXISTS "${SLEEF_DIR}/sleef.h")
        set(SLEEF_INCLUDE_DIR "${SLEEF_DIR}")
        set(SLEEF_LIBRARY "${SLEEF_VENDORED_LIBRARY}")
    endif()

    # 3.2 否则使用系统安装的 Sleef（头文件与库成对出现）
    if(NOT SLEEF_LIBRARY)
        find_path(SLEEF_SYSTEM_INCLUDE_DIR NAMES sleef.h)
        find_library(SLEEF_SYSTEM_LIBRARY NAMES sleef libsleef)
        if(SLEEF_SYSTEM_INCLUDE_DIR AND SLEEF_SYSTEM_LIBRARY)
            set(SLEEF_INCLUDE_DIR "${SLEEF_SYSTEM_INCLUDE_DIR}")
            set(SLEEF_LIBRARY "${SLEEF_SYSTEM_LIBRARY}")
        endif()
    endif()
endif()

if(SLEEF_INCLUDE_DIR AND SLEEF_LIBRARY)
    set(USE_SLEEF TRUE)
    message(STATUS "Sleef enabled (${SLEEF_LIBRARY}), batch math uses AVX2 vector API when available")
else()
    set(USE_SLEEF FALSE)
    if(LUAJAVA_ENABLE_SLEEF)
        message(STATUS "Sleef requested but not found (headers and library required), calc will use libm")
    else()
        message(STATUS "Sleef disabled, calc will use libm")
    endif()
endif()

# ========== 4. 查找 OpenMP（可选；批量运算并行加速，可与 Sleef 叠加） ==========
option(LUAJAVA_ENABLE_OPENMP "Enable OpenMP parallel loops in calc batch operations" ON)
if(LUAJAVA_ENABLE_OPENMP)
    find_package(OpenMP)
    if(OpenMP_C_FOUND)
        set(USE_OPENMP TRUE)
        message(STATUS "OpenMP found, batch operations will use parallel loops")
    else()
        set(USE_OPENMP FALSE)
        message(STATUS "OpenMP not found, batch operations will run serially")
    endif()
else()
    set(USE_OPENMP FALSE)
    message(STATUS "OpenMP disabled (LUAJAVA_ENABLE_OPENMP=OFF), batch operations will run serially")
endif()

# ========== 5. 定义版本宏 ==========
add_definitions(-DPROJECT_VERSION="${PROJECT_VERSION}")

# ========== 6. JNI 桥接库 ==========
add_library(luajava SHARED
    "${NATIVE_DIR}/jni/luajava.c"
    "${NATIVE_DIR}/lualib/lualibjava.c"
    "${NATIVE_DIR}/lualib/lualib_async.c"
    "${NATIVE_DIR}/lualib/lualib_calc.c"
    "${NATIVE_DIR}/lualib/lualib_gc.c"
    "${NATIVE_DIR}/lualib/lualib_utils.c"
    "${NATIVE_DIR}/lualib/lua_custom_init.c"
)

target_include_directories(luajava PRIVATE
    "${NATIVE_DIR}/jni"
    "${NATIVE_DIR}/lualib"
    "${LUA_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/native/jni"
    ${JNI_INCLUDE_DIRS}
)

# 添加 Sleef 头文件路径并链接 Sleef 库
if(USE_SLEEF)
    target_include_directories(luajava PRIVATE "${SLEEF_INCLUDE_DIR}")
    target_compile_definitions(luajava PRIVATE CALC_USE_SLEEF)
    target_link_libraries(luajava PRIVATE ${SLEEF_LIBRARY})
    # 部分发行版的静态 libsleef 由 C++ 编译器构建，需要显式链接 C++ 运行库
    if(CMAKE_C_COMPILER_ID STREQUAL "GNU" OR CMAKE_C_COMPILER_ID STREQUAL "Clang")
        if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
            target_link_libraries(luajava PRIVATE c++)
        else()
            target_link_libraries(luajava PRIVATE stdc++)
        endif()
    endif()
    # 部分发行版的 Sleef 静态库启用了 tlfloat（四倍精度）支持，需要一并链接
    find_library(TLFLOAT_LIBRARY NAMES tlfloat)
    if(TLFLOAT_LIBRARY)
        target_link_libraries(luajava PRIVATE ${TLFLOAT_LIBRARY})
    endif()
endif()

if(WIN32)
    target_link_libraries(luajava PRIVATE lua ${JNI_LIBRARIES})
else()
    target_link_libraries(luajava PRIVATE lua ${JNI_LIBRARIES} dl)
endif()

if(USE_OPENMP)
    target_compile_definitions(luajava PRIVATE CALC_USE_OPENMP)
    target_link_libraries(luajava PRIVATE OpenMP::OpenMP_C)
endif()

# ========== 7. 平台特定的动态库后缀 ==========
if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    set(LIB_SUFFIX ".dylib")
elseif(CMAKE_SYSTEM_NAME STREQUAL "Windows")
    set(LIB_SUFFIX ".dll")
else()
    set(LIB_SUFFIX ".so")
endif()

set_target_properties(luajava PROPERTIES
    PREFIX ""
    OUTPUT_NAME "luajava"
    SUFFIX "${LIB_SUFFIX}"
)

set_target_properties(luajava PROPERTIES POSITION_INDEPENDENT_CODE ON)

# ========== 8. 编译选项 ==========
if(MSVC)
    # /utf-8：源码与注释为 UTF-8，避免 MSVC 按本地代码页解析（C4819）
    target_compile_options(luajava PRIVATE /O2 /W3 /utf-8)
    target_compile_definitions(luajava PRIVATE _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_DEPRECATE)
    # calc 的手写 SIMD 四则运算使用 AVX2 intrinsics，需要 /arch:AVX2
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|amd64")
        target_compile_options(luajava PRIVATE /arch:AVX2)
    endif()
elseif(CMAKE_C_COMPILER_ID STREQUAL "GNU" OR CMAKE_C_COMPILER_ID STREQUAL "Clang")
    target_compile_options(luajava PRIVATE -O3)
    # 手工 SIMD 四则运算路径依赖目标架构指令集，与 Sleef 是否启用无关
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64")
        target_compile_options(luajava PRIVATE -march=armv8-a+fp+simd)
    elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|amd64")
        target_compile_options(luajava PRIVATE -mavx2 -mfma -mf16c)
    endif()
endif()

# ========== 8.1 ARM64：检测 Sleef AdvSIMD（NEON）向量 API ==========
# 四则运算的 NEON 路径由编译选项保证，不依赖 Sleef；这里只检测 2 宽向量数学函数
# 是否可用（Sleef_expd2_u10advsimd 等），不可用时批量数学自动回退标量 libm。
set(USE_SLEEF_NEON FALSE)
if(USE_SLEEF AND CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64")
    include(CheckCSourceCompiles)
    set(CMAKE_REQUIRED_INCLUDES "${SLEEF_INCLUDE_DIR}")
    set(CMAKE_REQUIRED_LIBRARIES "${SLEEF_LIBRARY}")
    set(CMAKE_REQUIRED_FLAGS "-march=armv8-a+fp+simd")
    check_c_source_compiles("
        #include <arm_neon.h>
        #include <sleef.h>
        int main(void) {
            float64x2_t v = vdupq_n_f64(1.0);
            v = Sleef_expd2_u10advsimd(v);
            return (int)vgetq_lane_f64(v, 0);
        }" SLEEF_NEON_WORKS)
    unset(CMAKE_REQUIRED_INCLUDES)
    unset(CMAKE_REQUIRED_LIBRARIES)
    unset(CMAKE_REQUIRED_FLAGS)
    if(SLEEF_NEON_WORKS)
        set(USE_SLEEF_NEON TRUE)
        target_compile_definitions(luajava PRIVATE CALC_USE_SLEEF_NEON)
        message(STATUS "Sleef NEON (AdvSIMD) vector API enabled")
    else()
        message(STATUS "Sleef AdvSIMD symbols unavailable; ARM batch math falls back to scalar libm")
    endif()
endif()

# ========== 9. 打印构建信息 ==========
message(STATUS "LuaJavaNE build configuration:")
message(STATUS "  Version: ${PROJECT_VERSION}")
message(STATUS "  Lua source dir: ${LUA_DIR}")
message(STATUS "  Lua source files: ${LUA_CORE_SRCS}")
message(STATUS "  JNI include: ${JNI_INCLUDE_DIRS}")
message(STATUS "  JNI libraries: ${JNI_LIBRARIES}")
message(STATUS "  Dynamic library suffix: ${LIB_SUFFIX}")
message(STATUS "  Sleef SIMD support: ${USE_SLEEF}")
message(STATUS "  Sleef NEON support: ${USE_SLEEF_NEON}")
message(STATUS "  OpenMP support: ${USE_OPENMP}")