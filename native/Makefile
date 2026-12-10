# Builds the mod loader and the mods with mingw-w64, into build/native:
#   dinput8.dll              the loader (loader/): forwards DirectInput and loads mods\<Name>\<Name>.dll
#   mods/Anchor/Anchor.dll   LAN co-op (mods/anchor/)
#   mods/Helm/Helm.dll       gamepads through SDL3 (mods/helm/)
# Copy both into the game folder, keeping the mods folder. Every source compiles on its own (make -j
# works); a change recompiles only what it touches. shared/ is compiled into each mod.
CXX = x86_64-w64-mingw32-g++
OUT = ../build/native
OBJ = $(OUT)/obj
CXXFLAGS = -O2 -Wall -Wextra -std=c++17 -fno-exceptions -fno-rtti -MMD -MP
LDFLAGS = -shared -static -s -Wl,--enable-stdcall-fixup
LIBS = -lws2_32 -lshell32 -lbcrypt

CC = x86_64-w64-mingw32-gcc
CFLAGS = -O2 -Wall -Wextra -MMD -MP

LOADER = $(OUT)/dinput8.dll
ANCHOR = $(OUT)/mods/Anchor/Anchor.dll
HELM = $(OUT)/mods/Helm/Helm.dll

SHARED_OBJECTS = $(patsubst shared/%.cpp,$(OBJ)/shared/%.o,$(wildcard shared/*.cpp))
ANCHOR_OBJECTS = $(patsubst mods/anchor/%.cpp,$(OBJ)/anchor/%.o,$(wildcard mods/anchor/*.cpp)) $(OBJ)/monocypher.o
HELM_OBJECTS = $(patsubst mods/helm/%.cpp,$(OBJ)/helm/%.o,$(wildcard mods/helm/*.cpp))
OBJECTS = $(OBJ)/loader/loader.o $(SHARED_OBJECTS) $(ANCHOR_OBJECTS) $(HELM_OBJECTS)

all: $(LOADER) $(ANCHOR) $(HELM)

$(LOADER): $(OBJ)/loader/loader.o loader/dinput8.def
	$(CXX) -o $@ $^ $(LDFLAGS)

$(ANCHOR): $(ANCHOR_OBJECTS) $(SHARED_OBJECTS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $^ $(LDFLAGS) $(LIBS)

$(HELM): $(HELM_OBJECTS) $(SHARED_OBJECTS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $^ $(LDFLAGS) -lsetupapi -lhid

$(OBJ)/loader/%.o: loader/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

$(OBJ)/shared/%.o: shared/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

$(OBJ)/anchor/%.o: mods/anchor/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

$(OBJ)/helm/%.o: mods/helm/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

$(OBJ)/monocypher.o: vendor/monocypher/monocypher.c
	@mkdir -p $(OBJ)
	$(CC) $(CFLAGS) -c -o $@ $<

# Tests of the parts that need neither the game nor Windows, built for this machine. With the
# reference build's memory image (tools/re/img.py), scan_test also checks Anchor's signatures on it.
REFERENCE_IMAGE = ../build/dump/image.bin

test:
	@mkdir -p $(OUT)/tests
	c++ -O2 -Wall -Wextra -std=c++17 -o $(OUT)/tests/bounds_test tests/bounds_test.cpp
	cc -O2 -c -o $(OUT)/tests/monocypher.o vendor/monocypher/monocypher.c
	c++ -O2 -Wall -Wextra -std=c++17 -o $(OUT)/tests/seal_test tests/seal_test.cpp mods/anchor/seal.cpp $(OUT)/tests/monocypher.o
	c++ -O2 -Wall -Wextra -std=c++17 -o $(OUT)/tests/scan_test tests/scan_test.cpp shared/scan.cpp
	$(OUT)/tests/bounds_test
	$(OUT)/tests/seal_test
	$(OUT)/tests/scan_test $(REFERENCE_IMAGE)

clean:
	rm -rf $(OBJ) $(OUT)/dinput8.dll $(OUT)/mods $(OUT)/tests

.PHONY: all clean test

-include $(OBJECTS:.o=.d)
