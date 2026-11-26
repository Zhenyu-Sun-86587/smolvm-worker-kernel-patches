CC ?= cc
CFLAGS ?= -O2 -g
BUILD_DIR ?= build
UAPI_DIR ?= ../uapi
STATIC ?= 1

UAPI = $(UAPI_DIR)/linux/smolvm_cow.h
BIN = $(BUILD_DIR)/smolvm-cow-k1
WARNINGS = -Wall -Wextra -Werror

ifeq ($(STATIC),1)
LINK_STATIC = -static
endif

.PHONY: all check clean

all: $(BIN)

$(BIN): cow_k1.c $(UAPI)
	mkdir -p $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) -std=gnu11 -I$(UAPI_DIR) \
		"-DCOW_UAPI_SHA=\"$$(sha256sum "$(UAPI)" | cut -d ' ' -f 1)\"" \
		$(LINK_STATIC) $(LDFLAGS) -o $@ $< $(LDLIBS)

check: $(BIN)
	@$(BIN); code=$$?; test $$code -eq 0 || test $$code -eq 4

clean:
	rm -f $(BIN)
