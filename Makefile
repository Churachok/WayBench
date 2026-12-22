CC = gcc
PKG_CONFIG ?= pkg-config
VARIANT ?= release
WAYLAND ?= auto
BUILD = build/$(VARIANT)
BASE_PKGS = json-c libarchive openssl
WL_PRESENT := $(shell $(PKG_CONFIG) --exists wayland-client wayland-protocols && command -v wayland-scanner >/dev/null && echo yes)
ifneq ($(WAYLAND),no)
ifeq ($(WL_PRESENT),yes)
WL_PKGS = wayland-client
WL_XML := $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)/stable/xdg-shell/xdg-shell.xml
CPPFLAGS += -DWB_WAYLAND=1 -I$(BUILD)
WL_CODE = $(BUILD)/xdg-shell-protocol.o
endif
endif
ifeq ($(WAYLAND),yes)
ifeq ($(WL_PRESENT),)
$(error Требуются wayland, wayland-protocols и wayland-scanner)
endif
endif
CPPFLAGS += -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -Iinclude $(shell $(PKG_CONFIG) --cflags $(BASE_PKGS) $(WL_PKGS))
CFLAGS += -std=c17 -Wall -Wextra -Wpedantic -Wformat=2 -Wshadow -MMD -MP
LDLIBS += $(shell $(PKG_CONFIG) --libs $(BASE_PKGS) $(WL_PKGS)) -ldl
ifeq ($(VARIANT),debug)
CFLAGS += -O1 -g3 -fsanitize=address,undefined -fno-omit-frame-pointer
LDFLAGS += -fsanitize=address,undefined
else
CFLAGS += -O2
endif
SOURCES := $(wildcard src/*.c)
OBJECTS := $(SOURCES:src/%.c=$(BUILD)/%.o) $(WL_CODE)

.PHONY: all release minimal full debug test clean waybench
all: waybench
waybench: $(BUILD)/waybench
	install -m 0755 $< $(BUILD)/waybench.top
	mv -f $(BUILD)/waybench.top $@
release:
	$(MAKE) VARIANT=release
minimal:
	$(MAKE) VARIANT=minimal WAYLAND=no
full:
	$(MAKE) VARIANT=full WAYLAND=yes
debug:
	$(MAKE) VARIANT=debug
test: waybench $(BUILD)/tests
	$(BUILD)/tests
	sh tests/integration.sh ./waybench
clean:
	rm -rf build waybench
$(BUILD):
	mkdir -p $@
$(BUILD)/%.o: src/%.c | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@
ifneq ($(WL_CODE),)
$(BUILD)/wayland.o: $(BUILD)/xdg-shell-client.h
$(BUILD)/xdg-shell-client.h: $(WL_XML) | $(BUILD)
	wayland-scanner client-header $< $@
$(BUILD)/xdg-shell-protocol.c: $(WL_XML) | $(BUILD)
	wayland-scanner private-code $< $@
$(WL_CODE): $(BUILD)/xdg-shell-protocol.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@
endif
$(BUILD)/waybench: $(OBJECTS)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@
$(BUILD)/tests: tests/unit.c $(filter-out $(BUILD)/main.o,$(OBJECTS))
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) $^ $(LDLIBS) -o $@
-include $(OBJECTS:.o=.d)
