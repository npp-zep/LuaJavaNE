# ============================================================
# LuaJavaNE Makefile - 支持 macOS (dylib) / Linux (so)
# ============================================================

# ---------- 变量定义 ----------
JAVA_HOME := $(strip $(shell ./select_jdk.sh))
JAVA_BIN := $(JAVA_HOME)/bin/java
JAVAC_BIN := $(JAVA_HOME)/bin/javac

.PHONY: all clean test repl ninja release release-clean info

BUILD_DIR = build
OUT_DIR = out
LIB_DIR = lib
JAVA_SRC = java/src
TEST_SRC = test

JLINE_JAR = $(LIB_DIR)/jline.jar
JUNIT_JAR = $(LIB_DIR)/junit-standalone.jar

# ---------- 从 version.properties 读取版本号 ----------
VERSION_FILE := version.properties
ifneq ($(wildcard $(VERSION_FILE)),)
    PROJECT_VERSION := $(shell grep '^PROJECT_VERSION=' $(VERSION_FILE) | cut -d'=' -f2 | tr -d '\r')
    PROJECT_NAME := $(shell grep '^PROJECT_NAME=' $(VERSION_FILE) | cut -d'=' -f2 | tr -d '\r')
endif
PROJECT_VERSION ?= 2.0.0
PROJECT_NAME ?= LuaJavaNE

# ---------- CMake 特性开关（可由环境变量覆盖） ----------
# 默认与原 CMakeLists.txt 一致（均为 ON）；CI 通过环境变量按 variant 传入。
LUAJAVA_ENABLE_SLEEF ?= ON
LUAJAVA_ENABLE_OPENMP ?= ON

# 额外的 cmake 参数（如 macOS libomp 的 OpenMP_C_* 设置），由调用方通过环境变量传入
CMAKE_ARGS ?=

# ---------- 平台检测 ----------
UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Darwin)
    LIB_EXT = dylib
else
    LIB_EXT = so
endif
SO_PATH = $(abspath $(BUILD_DIR)/luajava.$(LIB_EXT))

# 收集所有 Java 源码（递归）
JAVA_SRCS := $(shell find $(JAVA_SRC) -name "*.java")
TEST_SRCS := $(shell find $(TEST_SRC) -name "*.java")

# ---------- 默认目标 ----------
all: $(BUILD_DIR)/luajava.$(LIB_EXT) | $(OUT_DIR)
	@echo "========================================"
	@echo "  $(PROJECT_NAME) Build System v$(PROJECT_VERSION)"
	@echo "  JDK: $$($(JAVA_BIN) -version 2>&1 | head -1)"
	@echo "  CC:  $$(cc --version 2>&1 | head -1)"
	@echo "  OS:  $$(uname -sm)"
	@echo "  Library extension: $(LIB_EXT)"
	@echo "  Sleef: $(LUAJAVA_ENABLE_SLEEF)  OpenMP: $(LUAJAVA_ENABLE_OPENMP)"
	@echo "========================================"
	@echo "Building Java classes..."
	$(JAVAC_BIN) -d $(OUT_DIR) -cp $(JLINE_JAR) $(JAVA_SRCS)
	jar cf luajava.jar -C $(OUT_DIR) .
	@echo "Build complete. Run './luaj.sh' to start."

# ---------- 收集所有 C 源码（用于 .so 依赖检查） ----------
NATIVE_SRCS := $(shell find native -name "*.c")
LUA_SRCS := $(shell find lua -name "*.c" ! -name "luac.c")

# ---------- 构建 C 库 ----------
# 关键改动：显式传入 Sleef/OpenMP 开关与 CMAKE_ARGS，避免 clean 后重新配置回落到默认 ON
$(BUILD_DIR)/luajava.$(LIB_EXT): $(NATIVE_SRCS) $(LUA_SRCS) CMakeLists.txt
	@mkdir -p $(BUILD_DIR)
	@cd $(BUILD_DIR) && cmake -DPROJECT_VERSION=$(PROJECT_VERSION) \
		-DLUAJAVA_ENABLE_SLEEF=$(LUAJAVA_ENABLE_SLEEF) \
		-DLUAJAVA_ENABLE_OPENMP=$(LUAJAVA_ENABLE_OPENMP) \
		$(CMAKE_ARGS) .. && $(MAKE)

# ---------- 输出目录 ----------
$(OUT_DIR):
	@mkdir -p $(OUT_DIR)

# ---------- 测试 ----------
test: all
	@echo "Compiling test classes..."
	$(JAVAC_BIN) -d $(OUT_DIR) -cp $(OUT_DIR):$(JLINE_JAR):$(JUNIT_JAR) $(TEST_SRCS)
	@echo "Test classes compiled."
	@echo "Running JUnit tests..."
	$(JAVA_BIN) -Xshare:off -Dluajava.library.path=$(SO_PATH) \
	     -cp $(OUT_DIR):$(JLINE_JAR):$(JUNIT_JAR) \
	     org.junit.platform.console.ConsoleLauncher \
	     --select-class=com.luajava.AllTests \
	     --select-class=com.luajava.PromiseTest \
	     --select-class=com.luajava.AsyncTest \
	     --select-class=com.luajava.AgentTest \
	     --select-class=com.luajava.CallbackTest \
	     --select-class=com.luajava.TableBridgeTest \
	     --select-class=com.luajava.TestBridgeTest \
	     --select-class=com.luajava.JavaApiTest \
	     --select-class=com.luajava.OverloadResolveTest \
	     --select-class=com.luajava.ReplInputTest
	@echo ""
	@echo "All JUnit tests passed."

# ---------- REPL ----------
repl: all
	@./luaj.sh

# ---------- Ninja 构建 ----------
ninja:
	@mkdir -p $(OUT_DIR)
	$(JAVAC_BIN) -d $(OUT_DIR) -cp $(JLINE_JAR) $(JAVA_SRCS)
	jar cf luajava.jar -C $(OUT_DIR) .
	@mkdir -p build_ninja
	@cd build_ninja && cmake -G Ninja -DPROJECT_VERSION=$(PROJECT_VERSION) \
		-DLUAJAVA_ENABLE_SLEEF=$(LUAJAVA_ENABLE_SLEEF) \
		-DLUAJAVA_ENABLE_OPENMP=$(LUAJAVA_ENABLE_OPENMP) \
		$(CMAKE_ARGS) .. && ninja
	@mkdir -p $(BUILD_DIR)
	@cp build_ninja/luajava.$(LIB_EXT) $(BUILD_DIR)/luajava.$(LIB_EXT)
	@echo "Ninja build + Java complete."

# ---------- 发布包 ----------
# 关键改动：release 不再依赖 clean，避免删掉 CI Configure 步骤写入的缓存；
# 需要干净构建时用 `make release-clean`。
release: all
	@mkdir -p release/lib release/docs release/examples
	cp build/luajava.$(LIB_EXT) release/luajava.$(LIB_EXT) 2>/dev/null || cp build_ninja/luajava.$(LIB_EXT) release/luajava.$(LIB_EXT)
	cp luajava.jar release/
	cp select_jdk.sh release/
	cp luaj.sh release/
	cp LICENSE release/
	cp version.properties release/
	cp lib/jline.jar release/lib/
	cp -r examples/* release/examples/
	cp -r docs/* release/docs/
	@echo "Release files are in ./release/"
	@echo "Version: $(PROJECT_VERSION)"

# 需要彻底干净构建时显式使用
release-clean: clean release

# ---------- 清理 ----------
clean:
	@rm -rf $(BUILD_DIR) $(OUT_DIR) build_ninja luajava.jar release
	@echo "Cleaned."

# ---------- 额外信息 ----------
info:
	@echo "Project: $(PROJECT_NAME) v$(PROJECT_VERSION)"
	@echo "JAVA_HOME: $(JAVA_HOME)"
	@echo "Library extension: $(LIB_EXT)"
	@echo "SO_PATH: $(SO_PATH)"
	@echo "Sleef: $(LUAJAVA_ENABLE_SLEEF)  OpenMP: $(LUAJAVA_ENABLE_OPENMP)"