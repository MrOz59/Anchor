# Builds the in-game DLL with mingw-w64. Output: build/native/dinput8.dll
# Each module in src/ compiles on its own (make -j works); a change recompiles only what it touches.
CXX = x86_64-w64-mingw32-g++
OUT = ../build/native
OBJ = $(OUT)/obj
CXXFLAGS = -O2 -Wall -Wextra -std=c++17 -fno-exceptions -fno-rtti -MMD -MP
LDFLAGS = -shared -static -s -Wl,--enable-stdcall-fixup
LIBS = -lws2_32 -lshell32 -lbcrypt

CC = x86_64-w64-mingw32-gcc
CFLAGS = -O2 -Wall -Wextra -MMD -MP

SOURCES = $(wildcard src/*.cpp)
OBJECTS = $(SOURCES:src/%.cpp=$(OBJ)/%.o) $(OBJ)/monocypher.o

$(OUT)/dinput8.dll: $(OBJECTS) dinput8.def
	$(CXX) -o $@ $(OBJECTS) dinput8.def $(LDFLAGS) $(LIBS)

$(OBJ)/%.o: src/%.cpp
	@mkdir -p $(OBJ)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

$(OBJ)/monocypher.o: vendor/monocypher/monocypher.c
	@mkdir -p $(OBJ)
	$(CC) $(CFLAGS) -c -o $@ $<

# Tests of the parts that need neither the game nor Windows, built for this machine.
test:
	@mkdir -p $(OUT)/tests
	c++ -O2 -Wall -Wextra -std=c++17 -o $(OUT)/tests/bounds_test tests/bounds_test.cpp
	cc -O2 -c -o $(OUT)/tests/monocypher.o vendor/monocypher/monocypher.c
	c++ -O2 -Wall -Wextra -std=c++17 -o $(OUT)/tests/seal_test tests/seal_test.cpp src/seal.cpp $(OUT)/tests/monocypher.o
	$(OUT)/tests/bounds_test
	$(OUT)/tests/seal_test

clean:
	rm -rf $(OBJ) $(OUT)/dinput8.dll $(OUT)/tests

.PHONY: clean test

-include $(OBJECTS:.o=.d)
