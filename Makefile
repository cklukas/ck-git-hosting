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

COMMON_SOURCES := \
	src/archive/tar.cpp \
	src/common/authorized_keys.cpp \
	src/common/ci_dependency_commit.cpp \
	src/common/ci_dependency_lock.cpp \
	src/common/ci_dependency_store.cpp \
	src/common/ci_provisioned_inventory.cpp \
	src/common/ci_start_permit.cpp \
	src/common/ci_control.cpp \
	src/common/ci_remote.cpp \
	src/common/ci_remote_transport.cpp \
	src/common/runner_config.cpp \
	src/common/ci_gateway.cpp \
	src/common/ci_results.cpp \
	src/common/ci_health.cpp \
	src/common/ci_rerun.cpp \
	src/common/ci_runner.cpp \
	src/common/ci_schedule.cpp \
	src/common/ci_step.cpp \
	src/common/ci_checkout.cpp \
	src/common/ci_runner_protocol.cpp \
	src/common/ci_store.cpp \
	src/common/ci_wait.cpp \
	src/common/ci_vm_protocol.cpp \
	src/common/ci_vm_source.cpp \
	src/common/ci_workflow.cpp \
	src/common/cli_help.cpp \
	src/common/client_config.cpp \
	src/common/client_state.cpp \
	src/common/sync_lock.cpp \
	src/common/directory_identity.cpp \
	src/common/release_control.cpp \
	src/common/display_format.cpp \
	src/common/control_rpc.cpp \
	src/common/control_transport_posix.cpp \
	src/common/checkout_path.cpp \
	src/common/ci_types.cpp \
	src/common/dir_watch.cpp \
	src/common/outbox.cpp \
	src/common/notify.cpp \
	src/common/notify_admin.cpp \
	src/common/notify_config.cpp \
	src/common/notify_event.cpp \
	src/common/notify_problems.cpp \
	src/common/notify_send.cpp \
	src/common/notify_tracker.cpp \
	src/common/private_store.cpp \
	src/common/secret_file.cpp \
	src/common/git_repository.cpp \
	src/common/hash.cpp \
	src/common/tree_file.cpp \
	src/common/temp_directory.cpp \
	src/common/site_file.cpp \
	src/common/http_request.cpp \
	src/common/http_router.cpp \
	src/common/emoji.cpp \
	src/common/markdown.cpp \
	src/common/math.cpp \
	src/common/macos_native.cpp \
	src/common/macos_sdk_guard.cpp \
	src/common/macos_vm_process.cpp \
	src/common/macos_vm_storage.cpp \
	src/common/macos_vm_workspace.cpp \
	src/common/project_index.cpp \
	src/common/web/layout.cpp \
	src/common/web/tree.cpp \
	src/common/web/repository.cpp \
	src/common/web/dashboard.cpp \
	src/common/web/history.cpp \
	src/common/web/mirror.cpp \
	src/common/web/ci.cpp \
	src/common/pages_store.cpp \
	src/common/metadata_store.cpp \
	src/common/mirror_git.cpp \
	src/common/mirror_plan.cpp \
	src/common/mirror_push.cpp \
	src/common/mirror_report.cpp \
	src/common/mirror_service.cpp \
	src/common/mirror_store.cpp \
	src/common/recovery.cpp \
	src/common/process.cpp \
	src/common/process_tools.cpp \
	src/common/project_summary.cpp \
	src/common/repository_store.cpp \
	src/common/remote_url.cpp \
	src/common/ref_status.cpp \
	src/common/runtime_status.cpp \
	src/common/server_config.cpp \
	src/common/server_doctor.cpp \
	src/common/backup_status.cpp \
	src/common/durable_file.cpp \
	src/common/repository_settings.cpp \
	src/common/server_identity.cpp \
	src/common/ssh_command.cpp \
	src/common/text.cpp \
	src/common/validation.cpp \
	src/common/web_renderer.cpp \
	src/common/yaml_subset.cpp \
	src/common/highlight.cpp \
	src/common/docs_i18n.cpp \
	src/common/docs_site.cpp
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
ADMIN_SOURCES := src/admin/main.cpp src/admin/mirror_command.cpp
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
CKDOCS_SOURCES := src/ckdocs/main.cpp src/ckdocs/mermaid.cpp

# ckdocs renders Mermaid diagrams with ckplots at the commit pinned in
# third_party/ckplots/ckplots.cmake, which also finds its source:
# CKPLOTS_DIR (a make or environment variable), a source archive's bundled
# snapshot, a sibling ../ckplots checkout, or a fetch of the pinned commit
# from CKPLOTS_URL into this build directory, verified by its hash. CI sets
# CKPLOTS_REQUIRE_PIN=ON so that only the pinned commit builds. See
# third_party/ckplots/README.md.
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
MERMAID_TEST_SOURCES := $(wildcard tests/mermaid/*.cpp)
MERMAID_TEST_BIN := $(BUILD_DIR_ABS)/bin/ckdocs-mermaid-tests
# ckplots promises byte-identical SVG on every architecture, which needs
# floating point without contraction: ARM fuses a*b+c into one rounded FMA by
# default and x86 does not. ckplots' own CMake build sets the same flag.
CKPLOTS_CXXFLAGS := $(CXXFLAGS) -ffp-contract=off
TEST_SOURCES := tests/unit/test_main.cpp tests/unit/project_index_tests.cpp tests/unit/router_markdown_tests.cpp tests/unit/deletion_tests.cpp tests/unit/dashboard_tests.cpp tests/unit/bulk_publish_tests.cpp tests/unit/cli_help_tests.cpp tests/unit/client_management_tests.cpp tests/unit/setup_tests.cpp tests/unit/recovery_tests.cpp tests/unit/ci_workflow_tests.cpp tests/unit/ci_dependency_lock_tests.cpp tests/unit/ci_dependency_store_tests.cpp tests/unit/ci_dependency_commit_tests.cpp tests/unit/ci_provisioned_inventory_tests.cpp tests/unit/ci_vm_protocol_tests.cpp tests/unit/ci_store_tests.cpp tests/unit/ci_control_tests.cpp tests/unit/ci_runner_tests.cpp tests/unit/ci_step_tests.cpp tests/unit/ci_schedule_tests.cpp tests/unit/ci_job_policy_tests.cpp tests/unit/ci_distributed_tests.cpp tests/unit/ci_lifecycle_tests.cpp tests/unit/ci_rerun_tests.cpp tests/unit/ci_wait_tests.cpp tests/unit/ci_artifact_fetch_tests.cpp tests/unit/ci_web_tests.cpp tests/unit/pages_store_tests.cpp tests/unit/yaml_subset_tests.cpp tests/unit/highlight_tests.cpp tests/unit/math_tests.cpp tests/unit/markdown_features_tests.cpp tests/unit/emoji_tests.cpp tests/unit/docs_i18n_tests.cpp tests/unit/docs_site_tests.cpp tests/unit/docs_features_tests.cpp tests/unit/v1_compatibility_tests.cpp
TEST_SOURCES += tests/unit/state_damage_tests.cpp tests/unit/server_doctor_tests.cpp
TEST_SOURCES += tests/unit/outbox_tests.cpp tests/unit/notify_tests.cpp
TEST_SOURCES += tests/unit/mirror_tests.cpp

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

.DEFAULT_GOAL := all
.PHONY: all client check test force-build-version

all: $(CKGIT) $(CKGIT_ADMIN) $(CK_GIT_SHELL) $(CK_GIT_POST_RECEIVE) $(CK_GIT_HOSTINGD) $(CK_CI_RUNNER) $(CK_PAGES) $(CK_OUTBOX) $(CKDOCS) $(CKGIT_MACOS_NATIVE)

# The macOS/Linux client and ckdocs; used by the Homebrew formula, which
# packages both from one `make client`.
client: $(CKGIT) $(CKDOCS)

check: test test-archive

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
$(MERMAID_TEST_BIN): $(CKPLOTS_OBJECTS) $(MERMAID_TEST_SOURCES) src/ckdocs/mermaid.cpp src/ckdocs/mermaid.hpp | $(BUILD_DIR_ABS)/bin
	$(CXX) $(CPPFLAGS) $(CKPLOTS_CPPFLAGS) -Isrc/ckdocs -I$(CKPLOTS_ROOT)/tests $(CXXFLAGS) $(CKPLOTS_OBJECTS) src/ckdocs/mermaid.cpp $(MERMAID_TEST_SOURCES) $(LDFLAGS) -o $@

$(CKPLOTS_TEST_BIN): $(CKPLOTS_OBJECTS) $(CKPLOTS_TEST_SOURCES) $(wildcard $(CKPLOTS_ROOT)/tests/*.hpp $(CKPLOTS_ROOT)/tests/*/*.hpp) | $(BUILD_DIR_ABS)/bin
	$(CXX) $(CPPFLAGS) $(CKPLOTS_CPPFLAGS) -I$(CKPLOTS_ROOT)/tests -I$(CKPLOTS_ROOT)/cdiagram/src -DCKPLOTS_SOURCE_ROOT=\"$(CKPLOTS_ROOT)\" $(CKPLOTS_CXXFLAGS) $(CKPLOTS_OBJECTS) $(CKPLOTS_TEST_SOURCES) $(LDFLAGS) -o $@

.PHONY: test-mermaid
test-mermaid: $(MERMAID_TEST_BIN) $(CKPLOTS_TEST_BIN)
	$(MERMAID_TEST_BIN)
	CDIAGRAM_GOLDEN_DIR=$(CKPLOTS_ROOT)/tests/golden $(CKPLOTS_TEST_BIN)

$(TEST_BIN): $(COMMON_LINK_INPUTS) $(TEST_SOURCES) $(COMMON_HEADERS) | $(BUILD_DIR_ABS)/bin
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(COMMON_OBJECTS) $(TEST_SOURCES) $(ARCHIVE_LIB) $(LDFLAGS) -o $@

$(BUILD_DIR_ABS)/obj/%.o: %.cpp
	mkdir -p $(@D)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -MMD -MP -c $< -o $@

-include $(COMMON_OBJECTS:.o=.d)
-include $(CKPLOTS_OBJECTS:.o=.d)

$(BUILD_DIR_ABS)/bin:
	mkdir -p $@

$(BUILD_DIR_ABS)/hooks:
	mkdir -p $@

test: test-mermaid $(TEST_BIN) $(CKGIT) $(CKGIT_ADMIN) $(CK_GIT_SHELL) $(CK_GIT_POST_RECEIVE) $(CK_GIT_HOSTINGD) $(CK_CI_RUNNER) $(CK_PAGES) $(CK_OUTBOX) $(CKDOCS)
	mkdir -p $(BUILD_DIR_ABS)/test-tmp
	CKGIT_TEST_ROOT=$(BUILD_TEST_ROOT) CKGIT_SOURCE_ROOT=$(CURDIR) TMPDIR=$(BUILD_DIR_ABS)/test-tmp $(TEST_BIN)
	CKGIT_TEST_ROOT=$(BUILD_TEST_ROOT) CKGIT=$(CKGIT) CKGIT_ADMIN=$(CKGIT_ADMIN) CK_GIT_SHELL=$(CK_GIT_SHELL) CKGIT_POST_RECEIVE=$(CK_GIT_POST_RECEIVE) CKGIT_HOSTINGD=$(CK_GIT_HOSTINGD) TMPDIR=$(BUILD_DIR_ABS)/test-tmp sh tests/integration/control_socket.sh
	CKGIT_TEST_ROOT=$(BUILD_TEST_ROOT) CKGIT=$(CKGIT) CKGIT_ADMIN=$(CKGIT_ADMIN) CK_GIT_SHELL=$(CK_GIT_SHELL) CKGIT_POST_RECEIVE=$(CK_GIT_POST_RECEIVE) CKGIT_HOSTINGD=$(CK_GIT_HOSTINGD) TMPDIR=$(BUILD_DIR_ABS)/test-tmp sh tests/integration/bulk_publish.sh
	CKGIT_TEST_ROOT=$(BUILD_TEST_ROOT) CKGIT=$(CKGIT) CKGIT_ADMIN=$(CKGIT_ADMIN) CK_GIT_SHELL=$(CK_GIT_SHELL) CKGIT_POST_RECEIVE=$(CK_GIT_POST_RECEIVE) CKGIT_HOSTINGD=$(CK_GIT_HOSTINGD) TMPDIR=$(BUILD_DIR_ABS)/test-tmp sh tests/integration/ux_journeys.sh
	CKGIT_TEST_ROOT=$(BUILD_TEST_ROOT) CKGIT_BUILD_DIR=$(BUILD_DIR_ABS) CKGIT_ADMIN=$(CKGIT_ADMIN) CK_GIT_SHELL=$(CK_GIT_SHELL) CKGIT_HOSTINGD=$(CK_GIT_HOSTINGD) TMPDIR=$(BUILD_DIR_ABS)/test-tmp sh tests/integration/install.sh
	CKGIT_TEST_ROOT=$(BUILD_TEST_ROOT) CKGIT=$(CKGIT) CKGIT_HOSTINGD=$(CK_GIT_HOSTINGD) TMPDIR=$(BUILD_DIR_ABS)/test-tmp sh tests/integration/setup_doctor.sh
	CKGIT_TEST_ROOT=$(BUILD_TEST_ROOT) CKGIT=$(CKGIT) CKGIT_ADMIN=$(CKGIT_ADMIN) CK_GIT_SHELL=$(CK_GIT_SHELL) CKGIT_POST_RECEIVE=$(CK_GIT_POST_RECEIVE) CKGIT_HOSTINGD=$(CK_GIT_HOSTINGD) TMPDIR=$(BUILD_DIR_ABS)/test-tmp sh tests/integration/discovery.sh
	CKGIT_TEST_ROOT=$(BUILD_TEST_ROOT) CKGIT=$(CKGIT) CKGIT_ADMIN=$(CKGIT_ADMIN) CK_GIT_SHELL=$(CK_GIT_SHELL) CKGIT_POST_RECEIVE=$(CK_GIT_POST_RECEIVE) CKGIT_HOSTINGD=$(CK_GIT_HOSTINGD) TMPDIR=$(BUILD_DIR_ABS)/test-tmp sh tests/integration/incoming.sh
	CKGIT_TEST_ROOT=$(BUILD_TEST_ROOT) CKGIT_ADMIN=$(CKGIT_ADMIN) TMPDIR=$(BUILD_DIR_ABS)/test-tmp sh tests/integration/recovery.sh
	CKGIT_TEST_ROOT=$(BUILD_TEST_ROOT) CKGIT_ADMIN=$(CKGIT_ADMIN) CKGIT_POST_RECEIVE=$(CK_GIT_POST_RECEIVE) CKGIT_HOSTINGD=$(CK_GIT_HOSTINGD) TMPDIR=$(BUILD_DIR_ABS)/test-tmp sh tests/integration/dashboard.sh
	CKGIT_TEST_ROOT=$(BUILD_TEST_ROOT) CKGIT=$(CKGIT) CK_GIT_SHELL=$(CK_GIT_SHELL) CKGIT_ADMIN=$(CKGIT_ADMIN) CK_CI_RUNNER=$(CK_CI_RUNNER) CKGIT_POST_RECEIVE=$(CK_GIT_POST_RECEIVE) CKGIT_HOSTINGD=$(CK_GIT_HOSTINGD) TMPDIR=$(BUILD_DIR_ABS)/test-tmp sh tests/integration/ci_runner.sh
	CKGIT_TEST_ROOT=$(BUILD_TEST_ROOT) CK_GIT_SHELL=$(CK_GIT_SHELL) CKGIT_ADMIN=$(CKGIT_ADMIN) CK_CI_RUNNER=$(CK_CI_RUNNER) CKGIT_POST_RECEIVE=$(CK_GIT_POST_RECEIVE) TMPDIR=$(BUILD_DIR_ABS)/test-tmp sh tests/integration/ci_remote_runner.sh
	CKGIT_TEST_ROOT=$(BUILD_TEST_ROOT) CKGIT_ADMIN=$(CKGIT_ADMIN) CK_CI_RUNNER=$(CK_CI_RUNNER) TMPDIR=$(BUILD_DIR_ABS)/test-tmp sh tests/integration/ci_schedule.sh
	CKGIT_TEST_ROOT=$(BUILD_TEST_ROOT) CK_GIT_SHELL=$(CK_GIT_SHELL) CKGIT_ADMIN=$(CKGIT_ADMIN) CK_CI_RUNNER=$(CK_CI_RUNNER) CKGIT_POST_RECEIVE=$(CK_GIT_POST_RECEIVE) CKGIT_HOSTINGD=$(CK_GIT_HOSTINGD) TMPDIR=$(BUILD_DIR_ABS)/test-tmp sh tests/integration/ci_runners_shared.sh
	CKGIT_TEST_ROOT=$(BUILD_TEST_ROOT) CKGIT_ADMIN=$(CKGIT_ADMIN) CK_CI_RUNNER=$(CK_CI_RUNNER) CK_PAGES=$(CK_PAGES) CKGIT_POST_RECEIVE=$(CK_GIT_POST_RECEIVE) CKGIT_HOSTINGD=$(CK_GIT_HOSTINGD) TMPDIR=$(BUILD_DIR_ABS)/test-tmp sh tests/integration/pages.sh
	CKGIT_TEST_ROOT=$(BUILD_TEST_ROOT) CKGIT_ADMIN=$(CKGIT_ADMIN) CK_CI_RUNNER=$(CK_CI_RUNNER) CK_OUTBOX=$(CK_OUTBOX) CKGIT_POST_RECEIVE=$(CK_GIT_POST_RECEIVE) TMPDIR=$(BUILD_DIR_ABS)/test-tmp sh tests/integration/notify.sh
	CKGIT_TEST_ROOT=$(BUILD_TEST_ROOT) CKGIT_ADMIN=$(CKGIT_ADMIN) CKGIT_HOSTINGD=$(CK_GIT_HOSTINGD) CK_OUTBOX=$(CK_OUTBOX) CKGIT_POST_RECEIVE=$(CK_GIT_POST_RECEIVE) TMPDIR=$(BUILD_DIR_ABS)/test-tmp sh tests/integration/mirror.sh
	CKGIT_TEST_ROOT=$(BUILD_TEST_ROOT) TMPDIR=$(BUILD_DIR_ABS)/test-tmp sh tests/integration/deploy.sh
	TMPDIR=$(BUILD_DIR_ABS)/test-tmp sh tests/integration/docs.sh
	CKGIT_TEST_ROOT=$(BUILD_TEST_ROOT) CKDOCS=$(CKDOCS) TMPDIR=$(BUILD_DIR_ABS)/test-tmp sh tests/integration/docs_site.sh

.PHONY: test-archive
test-archive: $(BUILD_DIR_ABS)/bin/ckgit-archive-tests
	mkdir -p $(BUILD_DIR_ABS)/test-tmp
	TMPDIR=$(BUILD_DIR_ABS)/test-tmp $(BUILD_DIR_ABS)/bin/ckgit-archive-tests $(BUILD_TEST_ROOT)

$(BUILD_DIR_ABS)/bin/ckgit-archive-tests: $(COMMON_LINK_INPUTS) tests/platform/archive_tests.cpp tests/platform/test_directory_link.hpp $(COMMON_HEADERS) | $(BUILD_DIR_ABS)/bin
	$(CXX) $(CPPFLAGS) $(ARCHIVE_CPPFLAGS) $(CXXFLAGS) $(COMMON_OBJECTS) tests/platform/archive_tests.cpp $(ARCHIVE_LIB) $(LDFLAGS) -o $@
