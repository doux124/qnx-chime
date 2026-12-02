# Blockwatch build.
#
#   make                       host build (macOS/Linux): replay mode + unit tests
#   make test                  run the unit tests and the scenario suite
#   make TARGET=qnx            cross-compile for QNX 8.0 (needs qnxsdp-env.sh sourced)
#   make TARGET=qnx ARCH=x86_64
#
# The QNX build compiles the same portable core plus src/platform/qnx/,
# and adds the bwctl client and the robotarm demo workload.
#
# Every build goes into a NEW directory, build/<target>-<stamp>/, and never
# writes into an existing one; `scripts/latest-build.sh host` prints the newest.
# Pass STAMP=... to choose the name (the scripts do, to know where output lands).

TARGET ?= host
ifndef STAMP
  STAMP := $(shell date +%Y%m%d-%H%M%S)
endif
ARCH   ?= aarch64le

CSTD    := -std=c11
WARN    := -Wall -Wextra -Wshadow -Wno-unused-parameter -Wformat=2
CFLAGS  ?= -O2 -g
CFLAGS  += $(CSTD) $(WARN) -Iinclude
LDLIBS  :=

CORE_SRCS := src/core/model.c src/core/buf.c src/core/scenario.c src/core/analyze.c src/core/emit.c

ifeq ($(TARGET),qnx)
  ifeq ($(origin QNX_HOST),undefined)
    $(error QNX_HOST is not set: source qnxsdp-env.sh from your SDP 8.0 install first)
  endif
  CC       := qcc
  AR       := nto$(subst le,,$(ARCH))-ar
  CSTD     := -std=gnu11
  CFLAGS   += -Vgcc_nto$(ARCH) -D_QNX_SOURCE
  LDFLAGS  += -Vgcc_nto$(ARCH)
  LDLIBS   += -lintrospection
  PLAT_SRCS := src/platform/qnx/collect_qnx.c src/platform/qnx/daemon_qnx.c
  BUILD    := build/qnx-$(ARCH)-$(STAMP)
  EXTRA    := $(BUILD)/bwctl $(BUILD)/robotarm
else
  CC       ?= cc
  CFLAGS   += -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE -D_DARWIN_C_SOURCE
  PLAT_SRCS := src/platform/host/platform_host.c
  BUILD    := build/host-$(STAMP)
  EXTRA    :=
endif

ifneq ($(MAKECMDGOALS),clean)
  ifneq ($(wildcard $(BUILD)),)
    $(error $(BUILD) already exists; builds never write into an existing directory (pick a new STAMP))
  endif
endif

CORE_OBJS := $(CORE_SRCS:%.c=$(BUILD)/%.o)
PLAT_OBJS := $(PLAT_SRCS:%.c=$(BUILD)/%.o)

.PHONY: all test clean scenarios
all: $(BUILD)/blockwatch $(EXTRA) $(if $(filter host,$(TARGET)),$(BUILD)/test_core)
	@echo "built into $(BUILD)/"

$(BUILD)/%.o: %.c $(wildcard include/bw/*.h)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/libbwcore.a: $(CORE_OBJS)
	$(AR) rcs $@ $^

$(BUILD)/blockwatch: $(BUILD)/src/cli/blockwatch_main.o $(PLAT_OBJS) $(BUILD)/libbwcore.a
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD)/bwctl: $(BUILD)/src/cli/bwctl.o
	$(CC) $(LDFLAGS) $^ -o $@

$(BUILD)/robotarm: $(BUILD)/demo/robotarm/robotarm.o
	$(CC) $(LDFLAGS) $^ -o $@

$(BUILD)/test_core: $(BUILD)/tests/test_core.o $(BUILD)/libbwcore.a
	$(CC) $(LDFLAGS) $^ -o $@

test: $(BUILD)/test_core $(BUILD)/blockwatch
	./$(BUILD)/test_core tests/scenarios
	./tests/run_scenarios.sh ./$(BUILD)/blockwatch tests/scenarios
	python3 -I tests/test_mcp.py ./$(BUILD)/blockwatch

# Moves all build directories, as one dated batch, into a discard folder
# (BW_DISCARD_DIR, default ~/Downloads/discard) instead of deleting them.
DISCARD_DIR ?= $(if $(BW_DISCARD_DIR),$(BW_DISCARD_DIR),$(HOME)/Downloads/discard)
clean:
	@if [ -d build ]; then \
	  dest="$(DISCARD_DIR)/blockwatch-builds_$(STAMP)"; \
	  mkdir -p "$$dest" && mv build "$$dest/" && echo "moved build/ to $$dest"; \
	fi
