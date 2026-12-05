# Toy Browser Engine — zero-dependency C++20 build.
#
# Targets:
#   make            Build CLI + unit tests (ASan + UBSan enabled by default)
#   make test       Build and run all unit tests (FILTER=<substr> to filter)
#   make demos      Run all implemented phase demos into out/
#   make RELEASE=1  Optimized -O3 build without sanitizers

CXX ?= g++
CXXFLAGS_BASE := -std=c++20 -Wall -Wextra -Wpedantic -Werror -Iinclude -MMD -MP -pthread

ifeq ($(RELEASE),1)
  BUILD_DIR := build/release
  CXXFLAGS  := $(CXXFLAGS_BASE) -O3 -DNDEBUG
  LDFLAGS   := -pthread
else
  BUILD_DIR := build/debug
  CXXFLAGS  := $(CXXFLAGS_BASE) -O1 -g -D_GLIBCXX_ASSERTIONS -fsanitize=address,undefined -fno-omit-frame-pointer
  LDFLAGS   := -fsanitize=address,undefined -pthread
endif

# System OpenSSL (Phase 10.1 HTTPS) — OS shared-library capability, no vendored code.
# Prefer unversioned -lssl -lcrypto when libssl-dev is installed; on runtime-only
# systems (no .so dev symlink) link the OpenSSL 3 runtime sonames directly.
SSL_DEV_SO := $(shell $(CXX) -print-file-name=libssl.so)
ifneq ($(SSL_DEV_SO),libssl.so)
  LDLIBS_TLS := -lssl -lcrypto
else
  SSL_RT_SO := $(shell $(CXX) -print-file-name=libssl.so.3)
  ifneq ($(SSL_RT_SO),libssl.so.3)
    LDLIBS_TLS := -Wl,--no-as-needed -l:libssl.so.3 -l:libcrypto.so.3
  else
    LDLIBS_TLS := -lssl -lcrypto
  endif
endif

SRCS      := $(shell find src -name '*.cpp' | sort)
OBJS      := $(patsubst src/%.cpp,$(BUILD_DIR)/obj/src/%.o,$(SRCS))
TEST_SRCS := $(shell find tests -name '*.cpp' | sort)
TEST_OBJS := $(patsubst tests/%.cpp,$(BUILD_DIR)/obj/tests/%.o,$(TEST_SRCS))
CLI_OBJ   := $(BUILD_DIR)/obj/tools/cli.o
BENCH_OBJ := $(BUILD_DIR)/obj/tools/bench.o
DEPS      := $(OBJS:.o=.d) $(TEST_OBJS:.o=.d) $(CLI_OBJ:.o=.d) $(BENCH_OBJ:.o=.d)

.PHONY: all test demos bench clean
all: $(BUILD_DIR)/toy_tests $(BUILD_DIR)/toy-browser $(BUILD_DIR)/toy-bench

$(BUILD_DIR)/toy_tests: $(OBJS) $(TEST_OBJS)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS) $(LDLIBS_TLS)

$(BUILD_DIR)/toy-browser: $(OBJS) $(CLI_OBJ)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS) $(LDLIBS_TLS)

$(BUILD_DIR)/toy-bench: $(OBJS) $(BENCH_OBJ)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS) $(LDLIBS_TLS)

$(BUILD_DIR)/obj/%.o: %.cpp
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -c $< -o $@

test: $(BUILD_DIR)/toy_tests
	./$(BUILD_DIR)/toy_tests $(FILTER)

demos: $(BUILD_DIR)/toy-browser
	./$(BUILD_DIR)/toy-browser demo-all

bench: $(BUILD_DIR)/toy-bench
	./$(BUILD_DIR)/toy-bench

clean:
	rm -rf build

-include $(DEPS)
