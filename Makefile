PREFIX ?= /usr/local

PKGS    := wayland-client cairo pangocairo xkbcommon libsystemd
# -Wno-format-truncation: the config-file parsing truncates long lines on purpose
CFLAGS  += -Wall -Wno-format-truncation -O2 -Ibuild $(shell pkg-config --cflags $(PKGS))
LDLIBS  += $(shell pkg-config --libs $(PKGS))

WP := $(shell pkg-config --variable=pkgdatadir wayland-protocols)

# name -> XML file. Generated code goes to build/.
PROTOCOLS := \
    layer-shell:protocols/wlr-layer-shell-unstable-v1.xml \
    xdg-shell:$(WP)/stable/xdg-shell/xdg-shell.xml \
    relative-pointer:$(WP)/unstable/relative-pointer/relative-pointer-unstable-v1.xml \
    cursor-shape:$(WP)/staging/cursor-shape/cursor-shape-v1.xml \
    tablet:$(WP)/unstable/tablet/tablet-unstable-v2.xml \
    xdg-decoration:$(WP)/unstable/xdg-decoration/xdg-decoration-unstable-v1.xml

NAMES := $(foreach p,$(PROTOCOLS),$(firstword $(subst :, ,$(p))))
GEN_C := $(foreach n,$(NAMES),build/$(n)-protocol.c)
GEN_H := $(foreach n,$(NAMES),build/$(n)-client-protocol.h)

osk: osk.c $(GEN_C) $(GEN_H)
	$(CC) $(CFLAGS) -o $@ osk.c $(GEN_C) $(LDLIBS)

# layer-shell refers to xdg_popup and cursor-shape to tablet tools, so
# the generated code for xdg-shell and tablet is linked too.
define PROTOCOL
build/$(1)-client-protocol.h: $(2) | build
	wayland-scanner client-header $$< $$@
build/$(1)-protocol.c: $(2) | build
	wayland-scanner private-code $$< $$@
endef
$(foreach p,$(PROTOCOLS),$(eval $(call PROTOCOL,$(firstword $(subst :, ,$(p))),$(word 2,$(subst :, ,$(p))))))

build:
	mkdir -p build

install: osk
	install -Dm755 osk $(DESTDIR)$(PREFIX)/bin/osk

clean:
	rm -rf osk build

.PHONY: install clean
