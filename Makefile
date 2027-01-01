.DEFAULT_GOAL := help
.NOTPARALLEL:
SHELL := bash
.SHELLFLAGS := -eu -o pipefail -c
override ROOT := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
DEFAULT_TARGET := x86_64-linux-gnu
INSTALL_TARGET := $(if $(filter undefined,$(origin TARGET)),auto,$(TARGET))
INSTALL_MAKE := $(MAKE)
TARGET ?= $(DEFAULT_TARGET)
DEMO_BENCHMARKS := benchmark-embed benchmark-skynet benchmark-big benchmark-thread-ring benchmark-ping-pong benchmark-bounded-buffer benchmark-snapshot benchmark-mandelbrot \
	benchmark-policy-engine benchmark-fairness benchmark-wakeup-storm benchmark-allocation-churn benchmark-suite benchmark-show benchmark-show-capture
CONFIG ?= $(if $(filter test install package benchmark benchmark-parallel benchmark-scheduler benchmark-native benchmark-pslog benchmark-gc benchmark-cms benchmark-scale $(DEMO_BENCHMARKS),$(MAKECMDGOALS)),release,debug)
CANDIDATE_VERSION ?=
JOBS ?= 1
TEST_RUNNER ?=
PERFORMANCE_GATE ?= $(if $(TEST_RUNNER),OFF,$(if $(and $(filter test,$(MAKECMDGOALS)),$(filter release,$(CONFIG)),$(filter x86_64-linux-gnu x86_64-linux-musl,$(TARGET))),ON,OFF))
BUILD_TESTING ?= ON
LIFECYCLE_SCRIPTS_DIR ?= $(HOME)/.codex/skills/pkt-systems-cmake-lifecycle/scripts
BINDIR ?= $(or $(bindir),bin)
LIBDIR ?= $(or $(libdir),lib)
INCLUDEDIR ?= $(or $(includedir),include)
DATADIR ?= $(or $(datadir),$(datarootdir),share)
PREFIX ?= $(prefix)
export PREFIX DESTDIR BINDIR LIBDIR INCLUDEDIR DATADIR
TEST_TARGETS := unit test memcheck racecheck benchmark benchmark-parallel benchmark-scheduler benchmark-native benchmark-pslog benchmark-gc benchmark-scale $(DEMO_BENCHMARKS)
ifneq ($(filter $(TEST_TARGETS),$(MAKECMDGOALS)),)
ifneq ($(BUILD_TESTING),ON)
$(error $(filter $(TEST_TARGETS),$(MAKECMDGOALS)) requires BUILD_TESTING=ON)
endif
endif
ifneq ($(filter memcheck,$(MAKECMDGOALS)),)
ifneq ($(TARGET),x86_64-linux-gnu)
$(error memcheck requires TARGET=x86_64-linux-gnu)
endif
ifneq ($(strip $(TEST_RUNNER)),)
$(error memcheck requires native execution with TEST_RUNNER unset)
endif
ifneq ($(shell uname -sm),Linux x86_64)
$(error memcheck requires an x86_64 Linux host)
endif
endif
BUILD_TYPE_debug := Debug
BUILD_TYPE_release := Release
BUILD_TYPE := $(BUILD_TYPE_$(CONFIG))
ifeq ($(BUILD_TYPE),)
$(error CONFIG must be debug or release)
endif
BUILD_ROOT := $(ROOT)/build/$(if $(filter $(DEFAULT_TARGET),$(TARGET)),,$(TARGET)/)
BUILD_DIR := $(BUILD_ROOT)$(CONFIG)
CMS_BUILD_DIR := $(BUILD_ROOT)cms-$(CONFIG)
RACE_BUILD_DIR := $(BUILD_ROOT)thread-sanitizer
RACE_FALLBACK_DIR := $(BUILD_ROOT)debug
RELEASE_MAKE := $(MAKE)
TOOLCHAIN := $(ROOT)/cmake/toolchains/$(if $(filter arm64-apple-darwin,$(TARGET)),darwin,bootlin).cmake

.PHONY: help prepare configure build unit test benchmark benchmark-parallel benchmark-scheduler benchmark-native benchmark-pslog benchmark-gc memcheck racecheck install stage-install package package-checksums package-verify release-matrix prerelease prerelease-hardening lifecycle-version-contract release-check release format format-check clean
.PHONY: benchmark-scale benchmark-cms $(DEMO_BENCHMARKS)
help:
	@printf '%s\n' \
	  'TARGET=<arch>-linux-<libc>|arm64-apple-darwin CONFIG=debug|release JOBS=1' \
	  'Linux architectures are x86_64, aarch64 and armhf with gnu or musl.' \
	  'Test, package and benchmark targets default to release. Build and unit default to debug.' \
	  'make prepare: prepare the pinned toolchain and upstream Lua reference inputs' \
	  'make configure / build: configure or build the selected target' \
	  'make unit: build and run the short unit suite' \
	  'make test: run fast correctness checks and native x86_64 Release regression gates' \
	  'make memcheck: run Valgrind on the native x86_64 GNU build' \
	  'make racecheck: run native x86_64 GNU race detector checks' \
	  'make benchmark: upstream/Luthr comparison table, raw samples and medians' \
	  'make benchmark-parallel: shared-VM host-pool scaling, latency and memory' \
	  'make benchmark-scheduler: public task scheduling and native compensation' \
	  'make benchmark-native: LoneJSON throughput using LUA_PATH and LUA_CPATH' \
	  'make benchmark-pslog: callback and file throughput using the pinned libpslog release' \
	  'make benchmark-gc: collector work, coordination and stopped-GC controls' \
	  'make benchmark-cms: Luthr collector phase latency, pauses, and allocation pressure (native Linux)' \
	  'make benchmark-scale: Lua slots, task and coroutine population, and blocking thread capacity' \
	  'make benchmark-embed: synchronous C entry, transaction construction and shared callbacks (native Linux)' \
	  'make benchmark-skynet: recursive task and channel benchmark (native Linux)' \
	  'make benchmark-big: many-to-many actor messaging (native Linux)' \
	  'make benchmark-thread-ring: single-token handoffs (native Linux)' \
	  'make benchmark-ping-pong: two-task round trips (native Linux)' \
	  'make benchmark-bounded-buffer: competing producers and consumers (native Linux)' \
	  'make benchmark-snapshot: versioned shared policy reads and publication (native Linux)' \
	  'make benchmark-mandelbrot: parallel fixed-point pixel computation (native Linux)' \
	  'make benchmark-policy-engine: shared tenant routing during policy replacement (native Linux)' \
	  'make benchmark-fairness: echo latency under CPU load (native Linux)' \
	  'make benchmark-wakeup-storm: bursts of worker wakeups (native Linux)' \
	  'make benchmark-allocation-churn: short-lived binary trees (native Linux)' \
	  'make benchmark-suite: run all eleven demos serially (native Linux)' \
	  'make benchmark-show: play the latest complete capture in a 200x50 ANSI dashboard, capturing if needed' \
	  'make benchmark-show-capture: save the same measurements for offline playback' \
	  '  BENCH_RUNTIMES="luthr go dotnet rust python3" BENCH_SLOTS="1 2" BENCH_SAMPLES=3' \
	  'Set TEST_RUNNER for local cross-target tests and PERFORMANCE_GATE=ON to enable timing gates.' \
	  'LUTHR_BENCH_GC=stopped disables automatic collection during native benchmark execution.' \
	  'LIFECYCLE_SCRIPTS_DIR selects the activated lifecycle skill scripts.' \
	  'make install: install the host SDK in ~/.local (user) or /usr/local (root)' \
	  '  Overrides: PREFIX, DESTDIR, BINDIR, LIBDIR, INCLUDEDIR, DATADIR, TARGET=native' \
	  '  TARGET=native prefers the matching pin and permits a host compiler on unsupported Bootlin hosts.' \
	  'make stage-install: stage the selected SDK under build/install/' \
	  'make package: build and verify the selected SDK archive under build/packages/' \
	  'make package-checksums / package-verify: assemble or verify the binary rehearsal manifest' \
	  'make release-matrix CANDIDATE_VERSION=0.0.1: test and package all seven targets locally' \
	  'make prerelease: run the warm release matrix and native Debug tests' \
	  'make prerelease-hardening: run full Linux suites, performance gates, memory and race checks' \
	  'make lifecycle-version-contract: validate the signed, tagged default-branch revision' \
	  'make release: verify the signed release locally and assemble final tarballs under dist/' \
	  'make format / format-check: format or check SDK and test C and C++ sources' \
	  'make clean: remove local build/, dist/ and .cache/'
prepare:
	if [[ "$(TARGET)" != arm64-apple-darwin || "$$(uname -s)" != Darwin ]]; then "$(LIFECYCLE_SCRIPTS_DIR)/cpkt-toolchains.sh" ensure "$(TARGET)"; fi
	cmake -P "$(ROOT)/cmake/LuaReference.cmake"
configure:
	cmake "-Dbuild_dir=$(BUILD_DIR)" -P "$(ROOT)/cmake/OwnedPaths.cmake"
	cmake -S "$(ROOT)" -B "$(BUILD_DIR)" -G Ninja -DCMAKE_TOOLCHAIN_FILE="$(TOOLCHAIN)" -DCPKT_LIFECYCLE_SCRIPTS_DIR="$(LIFECYCLE_SCRIPTS_DIR)" -DLUTHR_TARGET="$(TARGET)" -DCMAKE_BUILD_TYPE="$(BUILD_TYPE)" -DLUTHR_CANDIDATE_VERSION="$(CANDIDATE_VERSION)" -DBUILD_TESTING="$(BUILD_TESTING)" -DLUTHR_THREAD_SANITIZER=OFF -DCMAKE_CROSSCOMPILING_EMULATOR="$(TEST_RUNNER)" -DLUTHR_PERFORMANCE_GATE="$(PERFORMANCE_GATE)" -DCMAKE_INSTALL_BINDIR="$$BINDIR" -DCMAKE_INSTALL_LIBDIR="$$LIBDIR" -DCMAKE_INSTALL_INCLUDEDIR="$$INCLUDEDIR" -DCMAKE_INSTALL_DATADIR="$$DATADIR"
build: configure
	cmake --build "$(BUILD_DIR)" --parallel "$(JOBS)"
unit: configure
	cmake --build "$(BUILD_DIR)" --target unit_build --parallel "$(JOBS)"
	ctest --test-dir "$(BUILD_DIR)" -L unit --parallel 1 --stop-on-failure --output-on-failure --no-tests=error
test: configure
	cmake --build "$(BUILD_DIR)" --target smoke_build --parallel "$(JOBS)"
	cmake "-Dbuild_dir=$(BUILD_DIR)" "-Dperformance_gate=$(PERFORMANCE_GATE)" -P "$(ROOT)/tests/RunTests.cmake"
benchmark: configure
	cmake --build "$(BUILD_DIR)" --target benchmark_lua --parallel "$(JOBS)"
benchmark-parallel: configure
	cmake --build "$(BUILD_DIR)" --target benchmark_parallel --parallel "$(JOBS)"
benchmark-scheduler: configure
	cmake --build "$(BUILD_DIR)" --target benchmark_scheduler --parallel "$(JOBS)"
benchmark-native: configure
	cmake --build "$(BUILD_DIR)" --target benchmark_native --parallel "$(JOBS)"
benchmark-pslog: configure
	cmake --build "$(BUILD_DIR)" --target benchmark_pslog --parallel "$(JOBS)"
benchmark-gc: configure
	cmake --build "$(BUILD_DIR)" --target benchmark_gc --parallel "$(JOBS)"
benchmark-cms:
	$(MAKE) configure CONFIG="$(CONFIG)" BUILD_DIR="$(CMS_BUILD_DIR)" BUILD_TESTING=OFF
	cmake --build "$(CMS_BUILD_DIR)" --target benchmark_cms --parallel "$(JOBS)"
benchmark-scale: configure
	cmake --build "$(BUILD_DIR)" --target benchmark_scale --parallel "$(JOBS)"
$(DEMO_BENCHMARKS): configure
	cmake --build "$(BUILD_DIR)" --target $(subst -,_,$@) --parallel "$(JOBS)"
memcheck: build
	ctest --test-dir "$(BUILD_DIR)" -T MemCheck -L memcheck --parallel 1 --stop-on-failure --output-on-failure --no-tests=error
racecheck:
	cmake "-Dbuild_dir=$(RACE_BUILD_DIR)" -P "$(ROOT)/cmake/OwnedPaths.cmake"
	cmake -S "$(ROOT)" -B "$(RACE_BUILD_DIR)" -G Ninja -DCMAKE_TOOLCHAIN_FILE="$(ROOT)/cmake/toolchains/bootlin.cmake" -DCPKT_LIFECYCLE_SCRIPTS_DIR="$(LIFECYCLE_SCRIPTS_DIR)" -DLUTHR_TARGET="$(TARGET)" -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON -DLUTHR_THREAD_SANITIZER=ON
	cmake --build "$(RACE_BUILD_DIR)" --parallel "$(JOBS)"
	$(MAKE) configure CONFIG=debug BUILD_DIR="$(RACE_FALLBACK_DIR)"
	cmake --build "$(RACE_FALLBACK_DIR)" --target cross_api_test --parallel "$(JOBS)"
# The pinned libtsan cannot recover libc jump buffers (also fails without Lua).
# Keep this panic/longjmp case under Helgrind; do not suppress its race checks.
	ctest --test-dir "$(RACE_FALLBACK_DIR)" -T MemCheck -R '^cross_api_foreign_error$$' --overwrite 'MemoryCheckCommandOptions=--tool=helgrind --error-exitcode=1 --history-level=approx --fair-sched=yes' --parallel 1 --stop-on-failure --output-on-failure --no-tests=error
	ctest --test-dir "$(RACE_BUILD_DIR)" -L parallel -LE '^demo_benchmark$$' -E '^cross_api_foreign_error$$' --parallel 1 --stop-on-failure --output-on-failure --no-tests=error
install:
	bash "$(ROOT)/tools/install.sh" "$(INSTALL_MAKE)" "$(INSTALL_TARGET)" "$(CONFIG)" "$(JOBS)" "$(LIFECYCLE_SCRIPTS_DIR)"
stage-install: build
	cmake "-Dbuild_dir=$(BUILD_DIR)" "-Dsdk_dir=$(ROOT)/build/install/$(TARGET)/$(CONFIG)" -P "$(ROOT)/cmake/StageSdk.cmake"
package: configure
	cmake --build "$(BUILD_DIR)" --target package_sdk --parallel "$(JOBS)"
package-checksums package-verify:
	cmake "-DLUTHR_CANDIDATE_VERSION=$(CANDIDATE_VERSION)" "-DLUTHR_PACKAGE_ACTION=$@" -P "$(ROOT)/cmake/PackageChecksums.cmake"
release-matrix:
	bash "$(ROOT)/tools/release-matrix.sh" "$(RELEASE_MAKE)" "$(JOBS)" "$(LIFECYCLE_SCRIPTS_DIR)" "$(CANDIDATE_VERSION)" release
prerelease: format-check release-matrix
	$(MAKE) test TARGET=x86_64-linux-gnu CONFIG=debug BUILD_TESTING=ON PERFORMANCE_GATE=OFF TEST_RUNNER=
prerelease-hardening: format-check
	$(MAKE) prepare TARGET=x86_64-linux-gnu
	bash "$(ROOT)/tools/release-matrix.sh" "$(RELEASE_MAKE)" "$(JOBS)" "$(LIFECYCLE_SCRIPTS_DIR)" "$(CANDIDATE_VERSION)" hardening
	$(MAKE) build TARGET=x86_64-linux-gnu CONFIG=debug BUILD_TESTING=ON PERFORMANCE_GATE=OFF TEST_RUNNER=
	cmake "-Dbuild_dir=$(ROOT)/build/debug" -Dhardening=ON -P "$(ROOT)/tests/RunTests.cmake"
	$(MAKE) memcheck TARGET=x86_64-linux-gnu CONFIG=debug BUILD_TESTING=ON PERFORMANCE_GATE=OFF TEST_RUNNER=
	$(MAKE) racecheck TARGET=x86_64-linux-gnu BUILD_TESTING=ON PERFORMANCE_GATE=OFF TEST_RUNNER=
release-check: lifecycle-version-contract
lifecycle-version-contract:
	cmake "-DLUTHR_CANDIDATE_VERSION=$(CANDIDATE_VERSION)" -P "$(ROOT)/cmake/ReleaseCheck.cmake"
release:
	bash "$(ROOT)/tools/release.sh" "$(RELEASE_MAKE)" "$(JOBS)" "$(LIFECYCLE_SCRIPTS_DIR)" "$(CANDIDATE_VERSION)"
# Runtime sources retain Lua's formatting; format the SDK and tests here.
format:
	cd "$(ROOT)" && rg --files src include tests -g '*.[ch]' -g '*.cpp' -g '!src/runtime/**' -0 | xargs -0 clang-format -i
format-check:
	cd "$(ROOT)" && rg --files src include tests -g '*.[ch]' -g '*.cpp' -g '!src/runtime/**' -0 | xargs -0 clang-format --dry-run --Werror
clean:
	rm -rf -- "$(ROOT)/build" "$(ROOT)/dist" "$(ROOT)/.cache"
