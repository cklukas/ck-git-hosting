# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT

# Every build artifact is deliberately kept outside the source tree.  A caller
# must select an explicit, unique build directory beneath an approved build
# root.  The portable default is the system temp directory (TMPDIR when set,
# else /tmp); CI and package builds pass BUILD_ROOT explicitly (for example
# $RUNNER_TEMP). BUILD_ROOT may list several approved roots, separated by
# spaces; the one holding BUILD_DIR is also the root the tests create their
# fixtures under. A local, untracked local.mk (see local.mk.example) can pin a
# different default for one particular checkout -- this development Mac uses
# it to keep builds off the source volume, on its scratch volumes.
-include local.mk
BUILD_ROOT ?= $(or $(TMPDIR),/tmp)
BUILD_ROOT_ABS := $(abspath $(BUILD_ROOT))
ifeq ($(strip $(BUILD_DIR)),)
$(error Set BUILD_DIR to a unique directory beneath $(BUILD_ROOT_ABS))
endif

BUILD_DIR_ABS := $(abspath $(BUILD_DIR))
BUILD_TEST_ROOT := $(firstword $(foreach root,$(BUILD_ROOT_ABS),$(if $(filter $(root)/%,$(BUILD_DIR_ABS)),$(root))))
ifeq ($(BUILD_TEST_ROOT),)
$(error BUILD_DIR must be beneath $(if $(word 2,$(BUILD_ROOT_ABS)),one of )$(BUILD_ROOT_ABS))
endif
# Tests locate helper executables below CKGIT_TEST_ROOT/bin. Keep that root at
# the actual build directory; BUILD_ROOT is only the approved parent volume.
BUILD_TEST_ROOT := $(BUILD_DIR_ABS)

CXX ?= c++
CPPFLAGS := -D_GNU_SOURCE -Iinclude
CXXFLAGS ?= -std=c++20 -Wall -Wextra -Wpedantic -Werror -O2
# GCC on 64-bit ARM (the Raspberry Pi server) notes, for every function that
# takes or returns a std::pair<double, double>, that GCC 10.1 changed how such
# values are passed. That only matters when linking code built by a GCC older
# than 10.1; this build compiles everything with one compiler, so the notes are
# noise in every build log. Only GCC knows the flag (clang would reject it under
# -Werror), and `override` keeps it when a caller passes CXXFLAGS of its own.
CXX_IS_CLANG := $(shell $(CXX) -dM -E -x c++ /dev/null 2>/dev/null | grep -c __clang__)
ifeq ($(CXX_IS_CLANG),0)
override CXXFLAGS += -Wno-psabi
# In `x = a; try { x = f(); } catch (...) {}` GCC 12 drops `x = a` when f returns
# a small class, a std::chrono duration for instance, although x is still a when
# f throws. GCC 13 does not. testKeptValue in tests/unit/outbox_tests.cpp.
CXX_GCC_MAJOR := $(shell echo __GNUC__ | $(CXX) -E -P -x c++ - 2>/dev/null)
ifneq ($(filter 10 11 12,$(CXX_GCC_MAJOR)),)
override CXXFLAGS += -fno-tree-dse
endif
endif
LDFLAGS ?= -pthread

# Source archives retain their release version; Git checkouts additionally
# identify the revision and tracked modifications. When there is no .git at
# all (a git-archive export, including this project's own self-hosted CI
# sandbox checkout) but the commit was stamped into .ckgit/build-commit via
# export-subst (see .gitattributes), fall back to that -- the same recipe
# .ckgit/ci.yml's own build step already uses, so a source tarball built by
# hand reports a real commit too, not just "+source". Release packaging may
# pass an exact CKGIT_BUILD_VERSION, bypassing all of this.
CKGIT_RELEASE_VERSION := $(strip $(shell cat VERSION))
CKGIT_GIT_VERSION := $(strip $(shell git describe --always --dirty --abbrev=12 --exclude '*' 2>/dev/null))
ifeq ($(CKGIT_GIT_VERSION),)
# Deliberately avoids shell's ${#var} length syntax here: Make's own
# variable-reference syntax is also ${...}, and even after Make reduces $$
# to a literal $, the following { confuses Make's (naive, quote-blind) paren
# counting for the enclosing $(shell ...)/$(strip ...) calls. awk's length()
# and substr() sidestep that -- their parens are literal text to Make, and
# happen to stay balanced, which is all its counting actually checks.
CKGIT_GIT_VERSION := $(strip $(shell e=`tr -cd '0-9a-f' < .ckgit/build-commit 2>/dev/null`; printf '%s' "$$e" | awk 'length($$0) >= 40 { print substr($$0,1,12) }'))
endif
CKGIT_BUILD_VERSION ?= $(CKGIT_RELEASE_VERSION)$(if $(CKGIT_GIT_VERSION),+g$(CKGIT_GIT_VERSION),+source)

# Every source in these directories belongs to the build, except those that need
# Windows itself; only CMakeLists.txt builds these. (windows_command_line.cpp
# is Windows' rules for names and quoting as plain functions, and portable.)
WINDOWS_SOURCES := $(wildcard src/common/*_windows.cpp) src/common/windows.cpp \
	src/common/windows_ci_executor.cpp src/common/windows_sandbox.cpp
COMMON_SOURCES := $(filter-out $(WINDOWS_SOURCES),$(sort $(wildcard src/archive/*.cpp src/common/*.cpp src/common/web/*.cpp)))
COMMON_OBJECTS := $(patsubst %.cpp,$(BUILD_DIR_ABS)/obj/%.o,$(COMMON_SOURCES))
COMMON_HEADERS := $(wildcard include/ckgit/*.hpp)

# Build the pinned C dependency offline, inside this build's own workspace.
CMAKE ?= cmake
ARCHIVE_BUILD_JOBS ?= 2
ARCHIVE_BUILD_DIR := $(BUILD_DIR_ABS)/libarchive
ARCHIVE_LIB := $(ARCHIVE_BUILD_DIR)/lib/libarchive.a
ARCHIVE_CPPFLAGS := -DLIBARCHIVE_STATIC -I$(ARCHIVE_BUILD_DIR)/_deps/la-src/libarchive
COMMON_LINK_INPUTS := $(COMMON_OBJECTS) $(ARCHIVE_LIB)

$(ARCHIVE_LIB): third_party/libarchive/CMakeLists.txt third_party/libarchive/libarchive-3.8.10.tar.xz
	mkdir -p $(BUILD_DIR_ABS)/test-tmp
	TMPDIR=$(BUILD_DIR_ABS)/test-tmp $(CMAKE) -S third_party/libarchive -B $(ARCHIVE_BUILD_DIR) -G "Unix Makefiles" -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER="$(CC)" -DCMAKE_ARCHIVE_OUTPUT_DIRECTORY=$(ARCHIVE_BUILD_DIR)/lib -DCKGIT_ARCHIVE_SMOKE_TEST=OFF
	+TMPDIR=$(BUILD_DIR_ABS)/test-tmp $(CMAKE) --build $(ARCHIVE_BUILD_DIR) --target archive_static --parallel $(ARCHIVE_BUILD_JOBS)

$(BUILD_DIR_ABS)/obj/src/archive/tar.o: $(ARCHIVE_LIB)
$(BUILD_DIR_ABS)/obj/src/archive/tar.o: CPPFLAGS += $(ARCHIVE_CPPFLAGS)


CLIENT_SOURCES := src/client/main.cpp
ADMIN_SOURCES := $(sort $(wildcard src/admin/*.cpp))
DISPATCHER_SOURCES := src/ssh-dispatcher/main.cpp
RECEIVE_HOOK_SOURCES := src/receive-hook/main.cpp
SERVER_SOURCES := src/server/main.cpp
CI_RUNNER_SOURCES := src/ci-runner/main.cpp
UNAME_S := $(shell uname -s)
CKGIT_ENABLE_EXPERIMENTAL_MACOS_VM ?= 0
ifeq ($(UNAME_S),Darwin)
# The SDK image guard (macos_sdk_guard.cpp) reads disk images through CoreFoundation.
LDFLAGS += -framework CoreFoundation
CI_RUNNER_SOURCES += src/ci-vm-host-macos/run_job.cpp src/ci-vm-host-macos/result_relay.cpp
ifeq ($(CKGIT_ENABLE_EXPERIMENTAL_MACOS_VM),1)
CPPFLAGS += -DCKGIT_ENABLE_EXPERIMENTAL_MACOS_VM=1
endif
CKGIT_MACOS_NATIVE := $(BUILD_DIR_ABS)/bin/ckgit-macos-native
endif
PAGES_SERVER_SOURCES := src/pages-server/main.cpp
OUTBOX_SOURCES := src/outbox/main.cpp
CKDOCS_SOURCES := src/ckdocs/main.cpp src/ckdocs/serve.cpp src/ckdocs/mermaid.cpp

# ckdocs renders Mermaid diagrams with ckplots at the commit pinned in
# third_party/ckplots/ckplots.cmake, which also finds its source:
# CKPLOTS_DIR (a make or environment variable), a source archive's bundled
# snapshot, a sibling ../ckplots checkout, or a fetch of the pinned commit
# from CKPLOTS_URL into this build directory, verified by its hash. CI sets
# CKPLOTS_REQUIRE_PIN=ON so that only the pinned commit builds. See
# third_party/ckplots/README.md.
# Listing files builds nothing and needs no other project.
ifeq ($(filter list-tests list-sources,$(MAKECMDGOALS)),)
CKPLOTS_ROOT := $(shell mkdir -p $(BUILD_DIR_ABS)/test-tmp && TMPDIR=$(BUILD_DIR_ABS)/test-tmp $(CMAKE) \
	-DCKPLOTS_DIR="$(CKPLOTS_DIR)" -DCKPLOTS_URL="$(CKPLOTS_URL)" -DCKPLOTS_REQUIRE_PIN="$(CKPLOTS_REQUIRE_PIN)" \
	-DCKPLOTS_FETCH_DIR=$(BUILD_DIR_ABS)/_deps/ckplots-src -P third_party/ckplots/ckplots.cmake)
ifeq ($(strip $(CKPLOTS_ROOT)),)
$(error ckplots is unavailable (see the message above and third_party/ckplots/README.md))
endif
CKPLOTS_CPPFLAGS := -I$(CKPLOTS_ROOT)/base/include -I$(CKPLOTS_ROOT)/cplot/include -I$(CKPLOTS_ROOT)/cdiagram/include
CKPLOTS_SOURCES := $(sort $(wildcard $(CKPLOTS_ROOT)/base/src/*.cpp $(CKPLOTS_ROOT)/base/src/math/*.cpp \
	$(CKPLOTS_ROOT)/cplot/src/*.cpp $(CKPLOTS_ROOT)/cdiagram/src/*.cpp))
CKPLOTS_OBJ_DIR := $(BUILD_DIR_ABS)/obj/ckplots
CKPLOTS_OBJECTS := $(patsubst $(CKPLOTS_ROOT)/%.cpp,$(CKPLOTS_OBJ_DIR)/%.o,$(CKPLOTS_SOURCES))
CKPLOTS_TEST_SOURCES := $(sort $(wildcard $(CKPLOTS_ROOT)/tests/*.cpp))
CKPLOTS_TEST_BIN := $(BUILD_DIR_ABS)/bin/ckplots-tests
# Objects of one source tree must not pass for another's: a different
# CKPLOTS_ROOT (an override instead of the fetch, say) rebuilds them all.
CKPLOTS_ROOT_STAMP := $(CKPLOTS_OBJ_DIR)/source-root.txt
$(shell mkdir -p $(CKPLOTS_OBJ_DIR) && { printf '%s\n' '$(CKPLOTS_ROOT)' | cmp -s - $(CKPLOTS_ROOT_STAMP) || printf '%s\n' '$(CKPLOTS_ROOT)' > $(CKPLOTS_ROOT_STAMP); })
endif
MERMAID_TEST_BIN := $(BUILD_DIR_ABS)/bin/ckdocs-mermaid-tests
# ckplots promises byte-identical SVG on every architecture, which needs
# floating point without contraction: ARM fuses a*b+c into one rounded FMA by
# default and x86 does not. ckplots' own CMake build sets the same flag.
CKPLOTS_CXXFLAGS := $(CXXFLAGS) -ffp-contract=off
# A test file takes part by being in its directory. CMakeLists.txt has the same
# rules in tests/test_files.cmake; tests/integration/build_files.sh compares
# the two.
UNIT_TESTS := $(sort $(wildcard tests/unit/*.cpp))
MERMAID_TESTS := $(sort $(wildcard tests/mermaid/*.cpp))
PLATFORM_TESTS := $(sort $(wildcard tests/platform/*_tests.cpp))
FUZZ_TARGETS := $(sort $(wildcard tests/fuzz/*_fuzz.cpp))
WORK_TESTS := $(sort $(wildcard tests/work/*.cpp))
INTEGRATION_TESTS := $(filter-out tests/integration/stop_process.sh tests/integration/macos_%,\
	$(sort $(wildcard tests/integration/*.sh)))

CKGIT := $(BUILD_DIR_ABS)/bin/ckgit
CKGIT_ADMIN := $(BUILD_DIR_ABS)/bin/ckgit-admin
CK_GIT_SHELL := $(BUILD_DIR_ABS)/bin/ck-git-shell
CK_GIT_POST_RECEIVE := $(BUILD_DIR_ABS)/hooks/post-receive
CK_GIT_HOSTINGD := $(BUILD_DIR_ABS)/bin/ck-git-hostingd
CK_CI_RUNNER := $(BUILD_DIR_ABS)/bin/ck-ci-runnerd
CK_PAGES := $(BUILD_DIR_ABS)/bin/ck-pagesd
CK_OUTBOX := $(BUILD_DIR_ABS)/bin/ck-outboxd
CKDOCS := $(BUILD_DIR_ABS)/bin/ckdocs
TEST_BIN := $(BUILD_DIR_ABS)/bin/ckgit-unit-tests

PROGRAMS := $(CKGIT) $(CKGIT_ADMIN) $(CK_GIT_SHELL) $(CK_GIT_POST_RECEIVE) $(CK_GIT_HOSTINGD) $(CK_CI_RUNNER) $(CK_PAGES) $(CK_OUTBOX) $(CKDOCS) $(CKGIT_MACOS_NATIVE)

.DEFAULT_GOAL := all
.PHONY: all client check test test-unit test-work test-fuzz test-platform test-integration list-tests list-sources force-build-version

all: $(PROGRAMS)

# The macOS/Linux client and ckdocs; used by the Homebrew formula, which
# packages both from one `make client`.
client: $(CKGIT) $(CKDOCS)

# Everything there is to test. "make run-NAME" runs one script of
# tests/integration, and "make -k check" does not stop at the first failure.
check: test
test: test-mermaid test-unit test-work test-fuzz test-platform test-integration

# Refresh this small translation unit even in a reused build directory, so a
# commit or dirty-state change cannot leave --version reporting an older build.
force-build-version:

$(BUILD_DIR_ABS)/obj/src/common/cli_help.o: src/common/cli_help.cpp force-build-version
$(BUILD_DIR_ABS)/obj/src/common/cli_help.o: CPPFLAGS += -DCKGIT_BUILD_VERSION='"$(CKGIT_BUILD_VERSION)"'

$(CKGIT): $(COMMON_LINK_INPUTS) $(CLIENT_SOURCES) $(wildcard src/client/*.inc) $(COMMON_HEADERS) | $(BUILD_DIR_ABS)/bin
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(COMMON_OBJECTS) $(CLIENT_SOURCES) $(ARCHIVE_LIB) $(LDFLAGS) -o $@

$(CKGIT_ADMIN): $(COMMON_LINK_INPUTS) $(ADMIN_SOURCES) $(COMMON_HEADERS) | $(BUILD_DIR_ABS)/bin
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(COMMON_OBJECTS) $(ADMIN_SOURCES) $(ARCHIVE_LIB) $(LDFLAGS) -o $@

$(CK_GIT_SHELL): $(COMMON_LINK_INPUTS) $(DISPATCHER_SOURCES) $(COMMON_HEADERS) | $(BUILD_DIR_ABS)/bin
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(COMMON_OBJECTS) $(DISPATCHER_SOURCES) $(ARCHIVE_LIB) $(LDFLAGS) -o $@

$(CK_GIT_POST_RECEIVE): $(COMMON_LINK_INPUTS) $(RECEIVE_HOOK_SOURCES) $(COMMON_HEADERS) | $(BUILD_DIR_ABS)/hooks
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(COMMON_OBJECTS) $(RECEIVE_HOOK_SOURCES) $(ARCHIVE_LIB) $(LDFLAGS) -o $@

$(CK_GIT_HOSTINGD): $(COMMON_LINK_INPUTS) $(SERVER_SOURCES) $(COMMON_HEADERS) | $(BUILD_DIR_ABS)/bin
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(COMMON_OBJECTS) $(SERVER_SOURCES) $(ARCHIVE_LIB) $(LDFLAGS) -o $@

$(CK_CI_RUNNER): $(COMMON_LINK_INPUTS) $(CI_RUNNER_SOURCES) $(COMMON_HEADERS) | $(BUILD_DIR_ABS)/bin
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(COMMON_OBJECTS) $(CI_RUNNER_SOURCES) $(ARCHIVE_LIB) $(LDFLAGS) -o $@

$(CK_PAGES): $(COMMON_LINK_INPUTS) $(PAGES_SERVER_SOURCES) $(COMMON_HEADERS) | $(BUILD_DIR_ABS)/bin
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(COMMON_OBJECTS) $(PAGES_SERVER_SOURCES) $(ARCHIVE_LIB) $(LDFLAGS) -o $@

$(CK_OUTBOX): $(COMMON_LINK_INPUTS) $(OUTBOX_SOURCES) $(COMMON_HEADERS) | $(BUILD_DIR_ABS)/bin
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(COMMON_OBJECTS) $(OUTBOX_SOURCES) $(ARCHIVE_LIB) $(LDFLAGS) -o $@

$(CKDOCS): $(COMMON_LINK_INPUTS) $(CKPLOTS_OBJECTS) $(CKDOCS_SOURCES) src/ckdocs/mermaid.hpp $(COMMON_HEADERS) | $(BUILD_DIR_ABS)/bin
	$(CXX) $(CPPFLAGS) $(CKPLOTS_CPPFLAGS) $(CXXFLAGS) $(COMMON_OBJECTS) $(CKPLOTS_OBJECTS) $(CKDOCS_SOURCES) $(ARCHIVE_LIB) $(LDFLAGS) -o $@

ifeq ($(UNAME_S),Darwin)
$(CKGIT_MACOS_NATIVE): $(COMMON_LINK_INPUTS) src/ci-native-macos/main.cpp $(COMMON_HEADERS) | $(BUILD_DIR_ABS)/bin
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(COMMON_OBJECTS) src/ci-native-macos/main.cpp $(ARCHIVE_LIB) $(LDFLAGS) -o $@
endif

$(CKPLOTS_OBJ_DIR)/%.o: $(CKPLOTS_ROOT)/%.cpp $(CKPLOTS_ROOT_STAMP)
	mkdir -p $(@D)
	$(CXX) $(CPPFLAGS) $(CKPLOTS_CPPFLAGS) $(CKPLOTS_CXXFLAGS) -MMD -MP -c $< -o $@

# ckdocs' own diagram tests, and ckplots' suite (parsers, layout and the
# byte-exact SVG goldens) built with this project's compiler and flags.
$(MERMAID_TEST_BIN): $(CKPLOTS_OBJECTS) $(MERMAID_TESTS) src/ckdocs/mermaid.cpp src/ckdocs/mermaid.hpp | $(BUILD_DIR_ABS)/bin
	$(CXX) $(CPPFLAGS) $(CKPLOTS_CPPFLAGS) -Isrc/ckdocs -I$(CKPLOTS_ROOT)/tests $(CXXFLAGS) $(CKPLOTS_OBJECTS) src/ckdocs/mermaid.cpp $(MERMAID_TESTS) $(LDFLAGS) -o $@

$(CKPLOTS_TEST_BIN): $(CKPLOTS_OBJECTS) $(CKPLOTS_TEST_SOURCES) $(wildcard $(CKPLOTS_ROOT)/tests/*.hpp $(CKPLOTS_ROOT)/tests/*/*.hpp) | $(BUILD_DIR_ABS)/bin
	$(CXX) $(CPPFLAGS) $(CKPLOTS_CPPFLAGS) -I$(CKPLOTS_ROOT)/tests -I$(CKPLOTS_ROOT)/cdiagram/src -DCKPLOTS_SOURCE_ROOT=\"$(CKPLOTS_ROOT)\" $(CKPLOTS_CXXFLAGS) $(CKPLOTS_OBJECTS) $(CKPLOTS_TEST_SOURCES) $(LDFLAGS) -o $@

.PHONY: test-mermaid
test-mermaid: $(MERMAID_TEST_BIN) $(CKPLOTS_TEST_BIN)
	$(MERMAID_TEST_BIN)
	CDIAGRAM_GOLDEN_DIR=$(CKPLOTS_ROOT)/tests/golden $(CKPLOTS_TEST_BIN)

TEST_OBJECTS := $(patsubst %.cpp,$(BUILD_DIR_ABS)/obj/%.o,$(UNIT_TESTS))
$(TEST_BIN): $(COMMON_LINK_INPUTS) $(TEST_OBJECTS) | $(BUILD_DIR_ABS)/bin
	$(CXX) $(CXXFLAGS) $(COMMON_OBJECTS) $(TEST_OBJECTS) $(ARCHIVE_LIB) $(LDFLAGS) -o $@

# The work tests count the steps of these two sources, in objects of their own.
WORK_TEST_BIN := $(BUILD_DIR_ABS)/bin/ckgit-work-tests
WORK_COUNTED := $(patsubst %.cpp,$(BUILD_DIR_ABS)/counted/%.o,src/common/highlight.cpp src/common/math.cpp)
WORK_OBJECTS := $(patsubst %.cpp,$(BUILD_DIR_ABS)/obj/%.o,$(WORK_TESTS))
$(WORK_COUNTED): $(BUILD_DIR_ABS)/counted/%.o: %.cpp
	mkdir -p $(@D)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -fsanitize-coverage=trace-pc -MMD -MP -c $< -o $@
$(WORK_TEST_BIN): $(WORK_COUNTED) $(WORK_OBJECTS) | $(BUILD_DIR_ABS)/bin
	$(CXX) $(CXXFLAGS) $(WORK_COUNTED) $(WORK_OBJECTS) $(LDFLAGS) -o $@
-include $(WORK_COUNTED:.o=.d) $(WORK_OBJECTS:.o=.d)

test-work: $(WORK_TEST_BIN)
	$(WORK_TEST_BIN)

# A platform test is a program of its own that gets a directory for its files,
# or what PLATFORM_TEST_ARGUMENTS_<name> says instead.
PLATFORM_TEST_NAMES := $(patsubst tests/platform/%_tests.cpp,%,$(PLATFORM_TESTS))
PLATFORM_TEST_ARGUMENTS_client_transfer = $(BUILD_DIR_ABS)/test-tmp $(CKGIT)
PLATFORM_TEST_ARGUMENTS_git_repository = $(BUILD_DIR_ABS)/test-tmp $(CKGIT)
PLATFORM_TEST_ARGUMENTS_process =
PLATFORM_TEST_BINS := $(patsubst %,$(BUILD_DIR_ABS)/bin/platform-%-tests,$(PLATFORM_TEST_NAMES))
$(PLATFORM_TEST_BINS): $(BUILD_DIR_ABS)/bin/platform-%-tests: $(BUILD_DIR_ABS)/obj/tests/platform/%_tests.o $(COMMON_LINK_INPUTS) | $(BUILD_DIR_ABS)/bin
	$(CXX) $(CXXFLAGS) $(COMMON_OBJECTS) $< $(ARCHIVE_LIB) $(LDFLAGS) -o $@

$(BUILD_DIR_ABS)/obj/tests/platform/archive_tests.o: $(ARCHIVE_LIB)
$(BUILD_DIR_ABS)/obj/tests/platform/archive_tests.o: CPPFLAGS += $(ARCHIVE_CPPFLAGS)

# The fuzz targets, with a main() that runs them on their committed inputs (and,
# for "make fuzz" without libFuzzer, on variations of these).
FUZZ_NAMES := $(patsubst tests/fuzz/%_fuzz.cpp,%,$(FUZZ_TARGETS))
FUZZ_BINS := $(patsubst %,$(BUILD_DIR_ABS)/bin/fuzz-%,$(FUZZ_NAMES))
ifneq ($(FUZZ_ENGINE),libfuzzer)
FUZZ_DRIVER := $(BUILD_DIR_ABS)/obj/tests/fuzz/standalone_main.o
endif
$(FUZZ_BINS): $(BUILD_DIR_ABS)/bin/fuzz-%: $(BUILD_DIR_ABS)/obj/tests/fuzz/%_fuzz.o $(FUZZ_DRIVER) $(COMMON_LINK_INPUTS) | $(BUILD_DIR_ABS)/bin
	$(CXX) $(CXXFLAGS) $(FUZZ_LDFLAGS) $< $(FUZZ_DRIVER) $(COMMON_OBJECTS) $(ARCHIVE_LIB) $(LDFLAGS) -o $@

$(BUILD_DIR_ABS)/obj/%.o: %.cpp
	mkdir -p $(@D)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -MMD -MP -c $< -o $@

-include $(COMMON_OBJECTS:.o=.d)
-include $(TEST_OBJECTS:.o=.d)
-include $(patsubst %.cpp,$(BUILD_DIR_ABS)/obj/%.d,$(PLATFORM_TESTS) $(FUZZ_TARGETS) tests/fuzz/standalone_main.cpp)
-include $(CKPLOTS_OBJECTS:.o=.d)

$(BUILD_DIR_ABS)/bin:
	mkdir -p $@

$(BUILD_DIR_ABS)/hooks:
	mkdir -p $@

# What the tests find in their environment, the same for all of them.
TEST_ENVIRONMENT := CKGIT_TEST_ROOT=$(BUILD_TEST_ROOT) CKGIT_BUILD_DIR=$(BUILD_DIR_ABS) CKGIT_SOURCE_ROOT=$(CURDIR) \
	CKGIT=$(CKGIT) CKGIT_ADMIN=$(CKGIT_ADMIN) CK_GIT_SHELL=$(CK_GIT_SHELL) CKGIT_POST_RECEIVE=$(CK_GIT_POST_RECEIVE) \
	CKGIT_HOSTINGD=$(CK_GIT_HOSTINGD) CK_CI_RUNNER=$(CK_CI_RUNNER) CK_PAGES=$(CK_PAGES) CK_OUTBOX=$(CK_OUTBOX) CKDOCS=$(CKDOCS) \
	TMPDIR=$(BUILD_DIR_ABS)/test-tmp

$(BUILD_DIR_ABS)/test-tmp:
	mkdir -p $@

test-unit: $(TEST_BIN) $(CKGIT_ADMIN) | $(BUILD_DIR_ABS)/test-tmp
	$(TEST_ENVIRONMENT) $(TEST_BIN)

PLATFORM_TEST_RUNS := $(patsubst %,run-platform-%,$(PLATFORM_TEST_NAMES))
test-platform: $(PLATFORM_TEST_RUNS)
$(PLATFORM_TEST_RUNS): run-platform-%: $(BUILD_DIR_ABS)/bin/platform-%-tests $(CKGIT) | $(BUILD_DIR_ABS)/test-tmp
	$(TEST_ENVIRONMENT) $< $(if $(filter undefined,$(origin PLATFORM_TEST_ARGUMENTS_$*)),$(BUILD_DIR_ABS)/test-tmp,$(PLATFORM_TEST_ARGUMENTS_$*))

FUZZ_RUNS := $(patsubst %,run-fuzz-%,$(FUZZ_NAMES))
test-fuzz: $(FUZZ_RUNS)
$(FUZZ_RUNS): run-fuzz-%: $(BUILD_DIR_ABS)/bin/fuzz-% | $(BUILD_DIR_ABS)/test-tmp
	$(TEST_ENVIRONMENT) $< -runs=0 -artifact_prefix=$(BUILD_DIR_ABS)/test-tmp/$*- tests/fuzz/corpus/$*

INTEGRATION_RUNS := $(patsubst tests/integration/%.sh,run-%,$(INTEGRATION_TESTS))
test-integration: $(INTEGRATION_RUNS)
$(INTEGRATION_RUNS): run-%: tests/integration/%.sh $(PROGRAMS) | $(BUILD_DIR_ABS)/test-tmp
	$(TEST_ENVIRONMENT) sh $<

ifeq ($(UNAME_S),Darwin)
# These take what they test as arguments; CMakeLists.txt runs them the same way.
MACOS_CLIENT_TEST_BIN := $(BUILD_DIR_ABS)/bin/ckgit-macos-native-client-test
$(MACOS_CLIENT_TEST_BIN): $(BUILD_DIR_ABS)/obj/tests/platform/macos_native_client_test.o | $(BUILD_DIR_ABS)/bin
	$(CXX) $(CXXFLAGS) $< $(LDFLAGS) -o $@
.PHONY: test-macos
test-macos: $(MACOS_CLIENT_TEST_BIN) $(PROGRAMS) | $(BUILD_DIR_ABS)/test-tmp
	$(TEST_ENVIRONMENT) $(MACOS_CLIENT_TEST_BIN)
	$(TEST_ENVIRONMENT) sh tests/integration/macos_native_check.sh $(CK_CI_RUNNER)
	$(TEST_ENVIRONMENT) sh tests/integration/macos_native_policy.sh $(CKGIT_MACOS_NATIVE) $(BUILD_DIR_ABS)/test-tmp
test: test-macos
endif

.PHONY: $(PLATFORM_TEST_RUNS) $(FUZZ_RUNS) $(INTEGRATION_RUNS)

# Only builds what the tests run: "make -j all test-programs" uses every core,
# and "make check" after it runs one test at a time.
.PHONY: test-programs
test-programs: $(TEST_BIN) $(WORK_TEST_BIN) $(MERMAID_TEST_BIN) $(CKPLOTS_TEST_BIN) $(PLATFORM_TEST_BINS) $(FUZZ_BINS)

list-tests:
	@printf '%s\n' $(UNIT_TESTS) $(MERMAID_TESTS) $(PLATFORM_TESTS) $(FUZZ_TARGETS) $(WORK_TESTS) $(INTEGRATION_TESTS)

list-sources:
	@printf '%s\n' $(COMMON_SOURCES)

# The same tests with memory and undefined-behaviour checks, in a build of
# their own below this one. Every finding ends the run.
SANITIZE_FLAGS := -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer
SANITIZE_CXXFLAGS := -std=c++20 -Wall -Wextra -Wpedantic -Werror -O1 -g -D_GLIBCXX_ASSERTIONS $(SANITIZE_FLAGS)
SANITIZE_TESTS ?= test-unit test-platform test-mermaid test-fuzz
.PHONY: test-asan
test-asan:
	+$(MAKE) BUILD_DIR=$(BUILD_DIR_ABS)/asan CXXFLAGS="$(SANITIZE_CXXFLAGS)" $(SANITIZE_TESTS)

# Looks for new failing inputs, FUZZ_SECONDS for each target. clang's libFuzzer
# is used where the compiler has it; Apple's does not, and then the driver of
# the normal tests, as test-asan builds it, varies the committed inputs without
# knowing what they reach.
FUZZ_SECONDS ?= 60
.PHONY: fuzz fuzz-run
fuzz:
	@mkdir -p $(BUILD_DIR_ABS)/fuzz
	@printf '%s\n' '#include <cstddef>' 'extern "C" int LLVMFuzzerTestOneInput(const unsigned char*, std::size_t) { return 0; }' >$(BUILD_DIR_ABS)/fuzz/probe.cpp
	+@if $(CXX) -std=c++20 -fsanitize=fuzzer $(BUILD_DIR_ABS)/fuzz/probe.cpp -o $(BUILD_DIR_ABS)/fuzz/probe >/dev/null 2>&1; then \
	  $(MAKE) BUILD_DIR=$(BUILD_DIR_ABS)/fuzz FUZZ_ENGINE=libfuzzer FUZZ_LDFLAGS=-fsanitize=fuzzer CXXFLAGS="$(SANITIZE_CXXFLAGS) -fsanitize=fuzzer-no-link" fuzz-run; \
	else \
	  $(MAKE) BUILD_DIR=$(BUILD_DIR_ABS)/asan CXXFLAGS="$(SANITIZE_CXXFLAGS)" fuzz-run; \
	fi

# The first directory receives new inputs; the committed ones are only read.
fuzz-run: $(FUZZ_BINS)
	@for name in $(FUZZ_NAMES); do \
	  mkdir -p $(BUILD_DIR_ABS)/found/$$name && \
	  $(BUILD_DIR_ABS)/bin/fuzz-$$name -max_total_time=$(FUZZ_SECONDS) -timeout=20 -max_len=8192 \
	    -artifact_prefix=$(BUILD_DIR_ABS)/found/$$name- $(BUILD_DIR_ABS)/found/$$name tests/fuzz/corpus/$$name || exit 1; \
	done
