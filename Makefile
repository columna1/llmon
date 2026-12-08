CXX ?= c++
PKGS = sdl2 libavcodec libavutil libswscale libusb-1.0
CPPFLAGS += $(shell pkg-config --cflags $(PKGS))
CXXFLAGS ?= -O3 -g
CXXFLAGS += -std=c++17 -Wall -Wextra -Wpedantic
LDLIBS += $(shell pkg-config --libs $(PKGS))

all: build/llmon

build/llmon: src/main.cpp src/audio.hpp src/kvm.hpp src/ms2130.hpp
	mkdir -p build
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $< -o $@ $(LDFLAGS) $(LDLIBS)

check: build/llmon
	python3 -m unittest discover -s tests -v

clean:
	rm -rf build

.PHONY: all check clean
