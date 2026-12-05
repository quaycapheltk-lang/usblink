CXX ?= g++
CC ?= gcc
CXXFLAGS := -O3 -std=c++17 -Wall -Wextra -pthread $(shell pkg-config --cflags wayland-client libavcodec libavutil libswscale)
CFLAGS := -O3 -Wall $(shell pkg-config --cflags wayland-client)
LDFLAGS := -pthread $(shell pkg-config --libs wayland-client libavcodec libavutil libswscale)

all: usblink-host

wlr-screencopy-unstable-v1-client-protocol.o: wlr-screencopy-unstable-v1-client-protocol.c wlr-screencopy-unstable-v1-client-protocol.h
	$(CC) $(CFLAGS) -c $< -o $@

usblink_host.o: usblink_host.cpp wlr-screencopy-unstable-v1-client-protocol.h
	$(CXX) $(CXXFLAGS) -c $< -o $@

usblink-host: usblink_host.o wlr-screencopy-unstable-v1-client-protocol.o
	$(CXX) $^ -o $@ $(LDFLAGS)

clean:
	rm -f *.o usblink-host
