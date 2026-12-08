CC      := gcc
CFLAGS  := -O2 -Wall -Wextra $(shell pkg-config --cflags wayland-client gstreamer-1.0 gstreamer-app-1.0 gstreamer-video-1.0 libdrm glib-2.0)
LDLIBS  := $(shell pkg-config --libs wayland-client gstreamer-1.0 gstreamer-app-1.0 gstreamer-video-1.0 libdrm glib-2.0)

all: drm-lease-gst

drm-lease-v1-client-protocol.h: drm-lease-v1.xml
	wayland-scanner client-header $< $@

drm-lease-v1-protocol.c: drm-lease-v1.xml
	wayland-scanner private-code $< $@

drm-lease-gst: drm-lease-gst.c drm-lease-v1-protocol.c drm-lease-v1-client-protocol.h
	$(CC) $(CFLAGS) -o $@ drm-lease-gst.c drm-lease-v1-protocol.c $(LDLIBS)

clean:
	rm -f drm-lease-gst drm-lease-v1-client-protocol.h drm-lease-v1-protocol.c

.PHONY: all clean
