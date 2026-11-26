CC ?= cc
CFLAGS ?= -O2 -g
BUILD_DIR ?= build
UAPI_DIR ?= ../uapi
SYSCALL_SOURCE ?= ../patches/0001-smolvm-cow-uapi.patch
STATIC ?= 1

UAPI = $(UAPI_DIR)/linux/smolvm_cow.h
BIN = $(BUILD_DIR)/smolvm-cow-k1
KVM_BIN = $(BUILD_DIR)/smolvm-cow-kvm
WARNINGS = -Wall -Wextra -Werror

ifeq ($(STATIC),1)
LINK_STATIC = -static
endif

.PHONY: all check clean

all: $(BIN) $(KVM_BIN)

$(BIN): cow_k1.c
$(KVM_BIN): cow_kvm.c cow_kvm_guest.S
$(KVM_BIN): THREAD_FLAGS = -pthread

$(BIN) $(KVM_BIN): cow_abi.h $(UAPI) $(SYSCALL_SOURCE) Makefile
	mkdir -p $(BUILD_DIR)
	@set -e; \
	nr=$$(awk '$$2 == "64" && $$3 == "smolvm_cow" && $$4 == "sys_smolvm_cow" { sub(/^\+/, "", $$1); print $$1 }' "$(SYSCALL_SOURCE)"); \
	case "$$nr" in ""|*[!0-9]*) echo "Expected one native smolvm_cow syscall table row" >&2; exit 1;; esac; \
	digest=$$(sha256sum "$(UAPI)"); digest=$${digest%% *}; \
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) -std=gnu11 -I$(UAPI_DIR) \
		"-DCOW_UAPI_SHA=\"$$digest\"" "-DCOW_EXPECTED_NR=$$nr" \
		$(THREAD_FLAGS) $(LINK_STATIC) $(LDFLAGS) -o $@ $(filter %.c %.S,$^) $(LDLIBS)

check: $(BIN)
	@$(BIN); code=$$?; test $$code -eq 0 || test $$code -eq 4

clean:
	rm -f $(BIN) $(KVM_BIN)
