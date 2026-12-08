CC       := gcc
CXX      := g++
XML      := ../drm-lease-v1.xml

PKG_DEPS := wayland-client libdrm Qt6Widgets
COMMON_FLAGS := -O2 -Wall -Wextra -fPIC -fvisibility=hidden -DHAVE_OBSCONFIG_H -I/usr/include/obs
CFLAGS   := $(COMMON_FLAGS) $(shell pkg-config --cflags wayland-client libdrm)
CXXFLAGS := -std=c++17 $(COMMON_FLAGS) $(shell pkg-config --cflags $(PKG_DEPS))
LDLIBS   := -lobs-frontend-api -lobs -lpthread $(shell pkg-config --libs $(PKG_DEPS))

PLUGIN_DIR := $(HOME)/.local/share/obs-studio/plugins/obs-drm-lease

all: obs-drm-lease.so

drm-lease-v1-client-protocol.h: $(XML)
	wayland-scanner client-header $< $@

drm-lease-v1-protocol.c: $(XML)
	wayland-scanner private-code $< $@

drm-lease-v1-protocol.o: drm-lease-v1-protocol.c drm-lease-v1-client-protocol.h
	$(CC) $(CFLAGS) -c -o $@ $<

obs-drm-lease.o: obs-drm-lease.cpp drm-lease-v1-client-protocol.h
	$(CXX) $(CXXFLAGS) -c -o $@ $<

obs-drm-lease.so: obs-drm-lease.o drm-lease-v1-protocol.o
	$(CXX) -shared -fPIC -o $@ $^ $(LDLIBS)

install: obs-drm-lease.so
	install -Dm755 obs-drm-lease.so "$(PLUGIN_DIR)/obs-drm-lease.so"
	install -Dm755 data/gnome-lease-ctl.py "$(PLUGIN_DIR)/data/gnome-lease-ctl.py"

clean:
	rm -f obs-drm-lease.so obs-drm-lease.o drm-lease-v1-protocol.o \
	      drm-lease-v1-client-protocol.h drm-lease-v1-protocol.c

.PHONY: all install clean
