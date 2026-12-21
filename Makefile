CXX ?= c++
PKG_CONFIG ?= pkg-config
OBJDUMP ?= objdump
CXXFLAGS ?= -O3 -g
CXXFLAGS += -std=c++17 -Wall -Wextra -Wpedantic
SOURCES = src/main.cpp src/platform.hpp src/audio.hpp src/kvm.hpp src/ms2130.hpp

ifeq ($(OS),Windows_NT)
# Windows (MSYS2 UCRT64/CLANG64, or a mingw-w64 cross compiler with OS=Windows_NT):
# Media Foundation capture and the Windows HID driver, so no libusb. SDL's main()
# wrapper and -mwindows are dropped to keep a console program with stdout/stderr.
EXE = .exe
PKGS = libavcodec libavutil libswscale
CPPFLAGS += $(filter-out -Dmain=SDL_main,$(shell $(PKG_CONFIG) --cflags sdl2 $(PKGS)))
LDLIBS += $(filter-out -lmingw32 -lSDL2main -mwindows,$(shell $(PKG_CONFIG) --libs sdl2)) \
          $(shell $(PKG_CONFIG) --libs $(PKGS)) \
          -lmfplat -lmf -lmfreadwrite -lmfuuid -lstrmiids -lole32 -loleaut32 -luuid \
          -lsetupapi -lcfgmgr32 -lhid -lws2_32
SOURCES += src/capture_mf.hpp src/ms2130_usb_win.hpp
else
PKGS = sdl2 libavcodec libavutil libswscale libusb-1.0
CPPFLAGS += $(shell $(PKG_CONFIG) --cflags $(PKGS))
LDLIBS += $(shell $(PKG_CONFIG) --libs $(PKGS))
SOURCES += src/capture_v4l2.hpp src/ms2130_usb_linux.hpp
endif

all: build/llmon$(EXE)

build/llmon$(EXE): $(SOURCES)
	mkdir -p build
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $< -o $@ $(LDFLAGS) $(LDLIBS)
ifeq ($(OS),Windows_NT)
	@# Copy the MSYS2 DLLs next to the program so it also runs outside the MSYS2 shell.
	-@ldd $@ 2>/dev/null | awk '/\/(ucrt64|clang64|mingw64)\/bin\//{print $$3}' | xargs -r cp -u -t build/
	@# MSYS2's SDL2 is sdl2-compat, which loads SDL3.dll at run time (ldd doesn't list it).
	-@[ -f build/SDL2.dll ] && [ -f "$(MSYSTEM_PREFIX)/bin/SDL3.dll" ] && cp -u "$(MSYSTEM_PREFIX)/bin/SDL3.dll" build/ || true

# A folder and zip with run.cmd, the launcher, llmon.exe and its DLLs, for PCs without MSYS2.
# Cross builds: make dist OS=Windows_NT ... OBJDUMP=llvm-objdump DLL_DIRS="<sysroot>/ucrt64/bin <toolchain DLLs>"
dist: build/llmon$(EXE)
	OBJDUMP="$(OBJDUMP)" tools/package-windows.sh $(DLL_DIRS)
endif

check: build/llmon$(EXE)
	python3 -m unittest discover -s tests -v

clean:
	rm -rf build dist

.PHONY: all check clean dist
