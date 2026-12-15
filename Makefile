# BhukampaNet Dual-Target Build System
# Supports Host POSIX simulation/unit-tests and native QNX SDP 8.0 cross-compilation
# (x86_64 QEMU + aarch64le Raspberry Pi 5).

SHELL := /bin/sh

HOST_CC      ?= $(shell command -v gcc >/dev/null 2>&1 && echo gcc || echo clang)
QCC_X86_64   ?= qcc -Vgcc_ntox86_64
QCC_ARM64    ?= qcc -Vgcc_ntoaarch64le

COMMON_INC   := -Iqnx/common
CFLAGS_BASE  := -std=gnu11 -O2 -Wall -Wextra -Werror $(COMMON_INC)
CFLAGS_HOST  := $(CFLAGS_BASE) -D_POSIX_C_SOURCE=200809L
LDFLAGS_HOST := -lm -lpthread

CFLAGS_QNX   := $(CFLAGS_BASE) -D_QNX_SOURCE
LDFLAGS_QNX  := -lm -lslog2 -lsocket

BUILD_DIR       := build
HOST_BUILD_DIR  := $(BUILD_DIR)/host
QNX_X86_DIR     := $(BUILD_DIR)/qnx-x86_64
QNX_ARM64_DIR   := $(BUILD_DIR)/qnx-arm64

COMMON_SRCS  := $(wildcard qnx/common/*.c)
TEST_SRCS    := $(wildcard tests/test_*.c)
TEST_BINS    := $(patsubst tests/%.c,$(HOST_BUILD_DIR)/%,$(TEST_SRCS))

DAEMONS      := sensord detectd quorumd seismorm supervisord bridged stormd
AVAILABLE_DAEMONS := $(foreach d,$(DAEMONS),$(if $(wildcard qnx/$(d)/main.c),$(d),))
CTL_SRC      := $(wildcard qnx/ctl/bhukampa_ctl.c)

HOST_BINS    := $(addprefix $(HOST_BUILD_DIR)/,$(AVAILABLE_DAEMONS)) \
                $(if $(CTL_SRC),$(HOST_BUILD_DIR)/bhukampa_ctl,)
QNX_X86_BINS := $(addprefix $(QNX_X86_DIR)/,$(AVAILABLE_DAEMONS)) \
                $(if $(CTL_SRC),$(QNX_X86_DIR)/bhukampa_ctl,)
QNX_ARM_BINS := $(addprefix $(QNX_ARM64_DIR)/,$(AVAILABLE_DAEMONS)) \
                $(if $(CTL_SRC),$(QNX_ARM64_DIR)/bhukampa_ctl,)

.PHONY: all host qnx-x86_64 qnx-arm64 test test-py bench clean check-env

all: host

check-env:
	@bash scripts/check_env.sh

$(HOST_BUILD_DIR) $(QNX_X86_DIR) $(QNX_ARM64_DIR):
	@mkdir -p $@

# ---- Host POSIX Build ----
host: $(HOST_BUILD_DIR) $(HOST_BINS)
	@echo "[host] Built targets: $(if $(HOST_BINS),$(HOST_BINS),none yet)"

define HOST_DAEMON_RULE
$(HOST_BUILD_DIR)/$(1): qnx/$(1)/main.c $(COMMON_SRCS) | $(HOST_BUILD_DIR)
	$(HOST_CC) $(CFLAGS_HOST) $$^ -o $$@ $(LDFLAGS_HOST)
endef
$(foreach d,$(AVAILABLE_DAEMONS),$(eval $(call HOST_DAEMON_RULE,$(d))))

$(HOST_BUILD_DIR)/bhukampa_ctl: qnx/ctl/bhukampa_ctl.c $(COMMON_SRCS) | $(HOST_BUILD_DIR)
	$(HOST_CC) $(CFLAGS_HOST) $^ -o $@ $(LDFLAGS_HOST)

# ---- Unit Tests ----
$(HOST_BUILD_DIR)/test_%: tests/test_%.c $(COMMON_SRCS) | $(HOST_BUILD_DIR)
	$(HOST_CC) $(CFLAGS_HOST) $^ -o $@ $(LDFLAGS_HOST)

test: $(TEST_BINS)
	@if [ -z "$(TEST_BINS)" ]; then \
		echo "[test] No test_*.c files present yet."; \
	else \
		for t in $(TEST_BINS); do \
			echo "=== Running $$t ==="; \
			./"$$t" || exit 1; \
		done; \
	fi

# Host bridge / ledger verifier / report tests (needs: pip install -r host/requirements.txt -r host/requirements-dev.txt)
test-py:
	python3 tests/test_host_bridge.py

# ---- QNX SDP 8.0 x86_64 (QEMU) ----
qnx-x86_64: $(QNX_X86_DIR) $(QNX_X86_BINS)
	@echo "[qnx-x86_64] Built targets: $(if $(QNX_X86_BINS),$(QNX_X86_BINS),none yet)"

define QNX_X86_DAEMON_RULE
$(QNX_X86_DIR)/$(1): qnx/$(1)/main.c $(COMMON_SRCS) | $(QNX_X86_DIR)
	$(QCC_X86_64) $(CFLAGS_QNX) $$^ -o $$@ $(LDFLAGS_QNX)
endef
$(foreach d,$(AVAILABLE_DAEMONS),$(eval $(call QNX_X86_DAEMON_RULE,$(d))))

$(QNX_X86_DIR)/bhukampa_ctl: qnx/ctl/bhukampa_ctl.c $(COMMON_SRCS) | $(QNX_X86_DIR)
	$(QCC_X86_64) $(CFLAGS_QNX) $^ -o $@ $(LDFLAGS_QNX)

# ---- QNX SDP 8.0 aarch64le (Raspberry Pi 5) ----
qnx-arm64: $(QNX_ARM64_DIR) $(QNX_ARM_BINS)
	@echo "[qnx-arm64] Built targets: $(if $(QNX_ARM_BINS),$(QNX_ARM_BINS),none yet)"

define QNX_ARM_DAEMON_RULE
$(QNX_ARM64_DIR)/$(1): qnx/$(1)/main.c $(COMMON_SRCS) | $(QNX_ARM64_DIR)
	$(QCC_ARM64) $(CFLAGS_QNX) $$^ -o $$@ $(LDFLAGS_QNX)
endef
$(foreach d,$(AVAILABLE_DAEMONS),$(eval $(call QNX_ARM_DAEMON_RULE,$(d))))

$(QNX_ARM64_DIR)/bhukampa_ctl: qnx/ctl/bhukampa_ctl.c $(COMMON_SRCS) | $(QNX_ARM64_DIR)
	$(QCC_ARM64) $(CFLAGS_QNX) $^ -o $@ $(LDFLAGS_QNX)

# ---- Benchmarks ----
bench: host
	@bash scripts/run_qnx_benchmarks.sh --mode host

# ---- Clean ----
clean:
	@rm -rf $(BUILD_DIR)
	@find qnx tests -type f \( -name '*.o' -o -name '*.d' \) -delete 2>/dev/null || true
	@echo "[clean] Removed $(BUILD_DIR) and object files."
