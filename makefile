# zoal-honeycomb X-Plane plugin.
#
# v2 targets X-Plane 12.4.4+ on Apple Silicon macOS, Windows x64 and Linux x64.
# The configurator runs inside X-Plane: a React app (frontend/) shown in a
# SkyScript browser window. Every platform links the SkyScript library and
# ships a renamed copy of it next to its .xpl (see "SkyScript" below).
#
#   make dev        build mac + UI and install into $(XPLANE_PLUGIN_DIR)
#   make release    build every platform into build/zoal-honeycomb
#   make test       build and run the C++ unit tests for this machine

VERSION ?= development
OUT     := build/zoal-honeycomb

XPLANE_PLUGIN_DIR ?= $(HOME)/X-Plane 12/Resources/plugins/zoal-honeycomb

# ---------------------------------------------------------------- SkyScript
# Every SkyScript plugin ships the same library under the same identity, and
# loaders key loaded libraries by that identity, not by path: a second plugin
# with a stock copy (zoal-atc ships one) would silently get the first one's.
# So each platform's copy is renamed before linking, and the .xpl records the
# new name. Same scheme as SkyScript's scripts/unique-library-identity.sh.
# https://github.com/x-z7a/skyscript/blob/main/docs/developer/multiple-plugins.md
SKYSCRIPT_VERSION ?= 0.14.0
SKYSCRIPT_DIR     := Libraries/SkyScript/$(SKYSCRIPT_VERSION)
SKYSCRIPT_DIST    := $(SKYSCRIPT_DIR)/SkyScript-lib/lib
SKYSCRIPT_STAMP   := $(SKYSCRIPT_DIR)/.downloaded

SKYSCRIPT_NAME := SkyScriptLib-zoal-honeycomb
MAC_LIB_DIR    := $(SKYSCRIPT_DIR)/mac
MAC_LIB        := $(MAC_LIB_DIR)/lib$(SKYSCRIPT_NAME).dylib
LIN_LIB_DIR    := $(SKYSCRIPT_DIR)/lin
LIN_LIB        := $(LIN_LIB_DIR)/lib$(SKYSCRIPT_NAME).so
WIN_LIB_DIR    := $(SKYSCRIPT_DIR)/win
WIN_DLL        := $(SKYSCRIPT_NAME).dll
WIN_IMPLIB     := $(WIN_LIB_DIR)/lib$(SKYSCRIPT_NAME).dll.a

.PHONY: all release dev ui skyscript mac win lin package clean test msys2 FORCE

all: release

release: mac win lin package

clean:
	rm -rf build/zoal-honeycomb build/obj frontend/dist

$(SKYSCRIPT_STAMP):
	mkdir -p "$(SKYSCRIPT_DIR)"
	curl -fsSL -o "$(SKYSCRIPT_DIR)/lib.zip" \
		https://github.com/x-z7a/skyscript/releases/download/v$(SKYSCRIPT_VERSION)/SkyScript-lib-$(SKYSCRIPT_VERSION)-XP12.zip
	unzip -q -o "$(SKYSCRIPT_DIR)/lib.zip" -d "$(SKYSCRIPT_DIR)"
	touch "$@"

skyscript: $(SKYSCRIPT_STAMP)

$(MAC_LIB): $(SKYSCRIPT_STAMP)
	mkdir -p "$(MAC_LIB_DIR)"
	cp "$(SKYSCRIPT_DIST)/mac_x64/libSkyScriptLib.dylib" "$@"
	install_name_tool -id @rpath/lib$(SKYSCRIPT_NAME).dylib "$@"
	codesign -f -s - "$@"

$(LIN_LIB): $(SKYSCRIPT_STAMP)
	mkdir -p "$(LIN_LIB_DIR)"
	cp "$(SKYSCRIPT_DIST)/lin_x64/libSkyScriptLib.so" "$@"
	patchelf --set-soname lib$(SKYSCRIPT_NAME).so "$@"

# ---------------------------------------------------------------- frontend
ui:
	cd frontend && npm ci && npm run build

# ---------------------------------------------------------------- C++
# Object files go to build/obj/<mac|win|lin>/. Each platform sets its compilers
# and flags below; everything else is shared.

# X-Plane 12's own minimum macOS. Without it clang targets the build machine's
# OS version, and the .xpl may not load on anything older.
MACOSX_DEPLOYMENT_TARGET ?= 12.0
export MACOSX_DEPLOYMENT_TARGET

# Sources that need XPLM or SkyScript at link time. The test binaries link
# neither, so the tests leave these out (but still compile them).
SIM_SRCS  := src/main.cpp src/xplane_hooks.cpp src/configui.cpp
TEST_SRCS := $(wildcard src/*_test.cpp)
XPL_SRCS  := $(filter-out $(TEST_SRCS),$(wildcard src/*.cpp))

# Vendored libraries, compiled without our warning flags.
HIDAPI_DIR   := third_party/hidapi
YAMLCPP_DIR  := third_party/yaml-cpp
YAMLCPP_SRCS := $(wildcard $(YAMLCPP_DIR)/src/*.cpp)

INCLUDES := -Isrc -I$(HIDAPI_DIR) -I$(YAMLCPP_DIR)/include -I$(SKYSCRIPT_DIR)/SkyScript-lib/include
# Every plugin is loaded into X-Plane's one process. Symbols stay hidden except
# the XPlugin* entry points, so ours are never merged with another plugin's.
CFLAGS_ALL   := -O2 -g -fPIC -fvisibility=hidden -DYAML_CPP_STATIC_DEFINE -DHID_API_NO_EXPORT_DEFINE
CXXFLAGS_SRC := -std=c++17 -Wall -Wextra -Werror

mac_CC   := clang -arch arm64
mac_CXX  := clang++ -arch arm64
mac_HID  := hid_darwin.c
mac_LIBS := -framework IOKit -framework CoreFoundation -framework AppKit

WIN_CC   ?= x86_64-w64-mingw32-gcc
WIN_CXX  ?= x86_64-w64-mingw32-g++
win_CC   := $(WIN_CC)
win_CXX  := $(WIN_CXX)
win_HID  := hid_windows.c
# No MinGW runtime DLLs: they are not on users' machines.
win_LIBS := -static -static-libgcc -static-libstdc++

LIN_CC   ?= gcc
LIN_CXX  ?= g++
lin_CC   := $(LIN_CC)
lin_CXX  := $(LIN_CXX)
lin_HID  := hid_linux.c
lin_LIBS := -static-libgcc -static-libstdc++ -ludev -lpthread

# $(call platform_rules,<platform>)
define platform_rules
$(1)_SRC_OBJS := $$(XPL_SRCS:src/%.cpp=build/obj/$(1)/%.o)
$(1)_LIB_OBJS := $$($(1)_HID:%.c=build/obj/$(1)/hidapi/%.o) \
	$$(YAMLCPP_SRCS:$$(YAMLCPP_DIR)/src/%.cpp=build/obj/$(1)/yaml-cpp/%.o)

build/obj/$(1)/%.o: src/%.cpp $$(SKYSCRIPT_STAMP)
	@mkdir -p $$(dir $$@)
	$$($(1)_CXX) $$(CXXFLAGS_SRC) $$(CFLAGS_ALL) $$(INCLUDES) $$(DEFINES) -MMD -MP -c $$< -o $$@
build/obj/$(1)/hidapi/%.o: $$(HIDAPI_DIR)/%.c
	@mkdir -p $$(dir $$@)
	$$($(1)_CC) $$(CFLAGS_ALL) -I$$(HIDAPI_DIR) -c $$< -o $$@
build/obj/$(1)/yaml-cpp/%.o: $$(YAMLCPP_DIR)/src/%.cpp
	@mkdir -p $$(dir $$@)
	$$($(1)_CXX) -std=c++17 $$(CFLAGS_ALL) -I$$(YAMLCPP_DIR)/include -c $$< -o $$@

# The version is compiled in here, so always rebuild it.
build/obj/$(1)/main.o: DEFINES = -DZOAL_VERSION='"$$(VERSION)"'
build/obj/$(1)/main.o: FORCE

-include $$(wildcard build/obj/$(1)/*.d)
endef
$(foreach p,mac win lin,$(eval $(call platform_rules,$(p))))
FORCE:

# ---------------------------------------------------------------- platforms
# Apple Silicon only (SkyScript ships an arm64 dylib; Intel Macs stay on v1).
# XPLM resolves through X-Plane's own executable path; the @loader_path rpath is
# for the SkyScript dylib next to the .xpl.
mac: $(MAC_LIB) $(mac_SRC_OBJS) $(mac_LIB_OBJS)
	mkdir -p $(OUT)
	rm -f $(OUT)/mac.xpl
	$(mac_CXX) -dynamiclib -o $(OUT)/mac.xpl $(mac_SRC_OBJS) $(mac_LIB_OBJS) \
		-L$(MAC_LIB_DIR) -l$(SKYSCRIPT_NAME) -FLibraries/Mac -framework XPLM $(mac_LIBS) \
		-Wl,-rpath,@loader_path -Wl,-exported_symbol,'_XPlugin*'
	cp $(MAC_LIB) $(OUT)/

# Windows has no install name or SONAME to rewrite: the DLL name comes from
# the import library. So instead of linking SkyScript's SkyScriptLib.lib, build
# an import library from its export list (SkyScriptLib.def) that names the
# renamed DLL, and the .xpl links against that name directly.
WIN_DLLTOOL ?= $(shell $(WIN_CC) -print-prog-name=dlltool)
WIN_OBJDUMP ?= $(shell $(WIN_CC) -print-prog-name=objdump)

$(WIN_IMPLIB): $(SKYSCRIPT_STAMP)
	mkdir -p "$(WIN_LIB_DIR)"
	sed 's/^LIBRARY .*/LIBRARY "$(WIN_DLL)"/' "$(SKYSCRIPT_DIST)/win_x64/SkyScriptLib.def" > "$(WIN_LIB_DIR)/$(SKYSCRIPT_NAME).def"
	"$(WIN_DLLTOOL)" -d "$(WIN_LIB_DIR)/$(SKYSCRIPT_NAME).def" -l "$@"

win: $(WIN_IMPLIB) $(win_SRC_OBJS) $(win_LIB_OBJS)
	mkdir -p $(OUT)
	rm -f $(OUT)/win.xpl
	$(win_CXX) -shared -s -o $(OUT)/win.xpl $(win_SRC_OBJS) $(win_LIB_OBJS) \
		Libraries/Win/XPLM_64.lib $(WIN_IMPLIB) $(win_LIBS)
	cp "$(SKYSCRIPT_DIST)/win_x64/SkyScriptLib.dll" $(OUT)/$(WIN_DLL)
	OBJDUMP="$(WIN_OBJDUMP)" scripts/check-win-dlls.sh $(OUT) $(WIN_DLL)

# XPLM has no link library on Linux: its symbols come from the running X-Plane.
# The .xpl needs the build machine's glibc or newer, so CI builds in Debian 12,
# whose glibc (2.36) is what SkyScript's .so needs anyway.
# The C++ runtime comes first on the link line: SkyScript's .so exports its own
# copy, and listed earlier it would supply ours.
lin: $(LIN_LIB) $(lin_SRC_OBJS) $(lin_LIB_OBJS)
	mkdir -p $(OUT)
	rm -f $(OUT)/lin.xpl
	$(lin_CXX) -shared -s -o $(OUT)/lin.xpl $(lin_SRC_OBJS) $(lin_LIB_OBJS) \
		-l:libstdc++.a -l:libgcc_eh.a -L$(LIN_LIB_DIR) -l$(SKYSCRIPT_NAME) $(lin_LIBS) \
		-Wl,-rpath,'$$ORIGIN' -Wl,--version-script=scripts/lin-exports.map
	cp $(LIN_LIB) $(OUT)/

# UI bundle and shipped profiles. Never touches "user profiles".
package: ui
	mkdir -p $(OUT)
	rm -rf $(OUT)/ui $(OUT)/profiles
	cp -R frontend/dist $(OUT)/ui
	cp -R profiles $(OUT)/profiles
	cp Changelog.txt $(OUT)/

# Remove the old binaries before copying. macOS caches a file's code signature
# per inode, so `cp` over a binary that was loaded before leaves the old
# signature attached to the new bytes, and X-Plane is killed
# (KERN_CODESIGN_ERROR) as soon as it reads the plugin.
dev: VERSION = development
dev: mac package
	mkdir -p "$(XPLANE_PLUGIN_DIR)"
	rm -f "$(XPLANE_PLUGIN_DIR)/mac.xpl" "$(XPLANE_PLUGIN_DIR)/lib$(SKYSCRIPT_NAME).dylib"
	cp $(OUT)/mac.xpl $(OUT)/lib$(SKYSCRIPT_NAME).dylib "$(XPLANE_PLUGIN_DIR)/"
	rm -rf "$(XPLANE_PLUGIN_DIR)/ui"
	cp -R $(OUT)/ui "$(XPLANE_PLUGIN_DIR)/ui"
	cp -R $(OUT)/profiles/ "$(XPLANE_PLUGIN_DIR)/profiles/"

# ---------------------------------------------------------------- tests
# Every src/*_test.cpp is a plain-assert program, linked with the sources that
# do not need X-Plane. To cross-test, name the platform and a way to run it:
#   make test PLATFORM=win RUN=wine
UNAME_S  := $(shell uname -s)
PLATFORM ?= $(if $(filter Darwin,$(UNAME_S)),mac,$(if $(filter Linux,$(UNAME_S)),lin,win))
RUN      ?=
TEST_BINS := $(TEST_SRCS:src/%.cpp=build/obj/$(PLATFORM)/%.exe)
TEST_OBJS := $(filter-out $(SIM_SRCS:src/%.cpp=build/obj/$(PLATFORM)/%.o),$($(PLATFORM)_SRC_OBJS)) \
	$($(PLATFORM)_LIB_OBJS)

build/obj/$(PLATFORM)/%_test.exe: build/obj/$(PLATFORM)/%_test.o $(TEST_OBJS)
	$($(PLATFORM)_CXX) -o $@ $^ $($(PLATFORM)_LIBS)

.SECONDARY:
test: $(TEST_BINS) $($(PLATFORM)_SRC_OBJS)
	@set -e; for t in $(TEST_BINS); do $(RUN) ./$$t; done

# Windows msys2/mingw64 shell: build and install into $(XPL_ROOT).
PLUG_DIR = $(XPL_ROOT)/Resources/plugins/zoal-honeycomb

msys2:
	@if [ -z "$(XPL_ROOT)" ]; then echo "Environment is not setup"; exit 1; fi
	$(MAKE) win package
	[ -d "$(PLUG_DIR)" ] && cp -p $(OUT)/win.xpl $(OUT)/$(WIN_DLL) "$(PLUG_DIR)/." && cp -R $(OUT)/ui "$(PLUG_DIR)/."
