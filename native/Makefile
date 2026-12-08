# Builds the in-game DLL with mingw-w64. Output: build/native/dinput8.dll
# Each module in src/ compiles on its own (make -j works); a change recompiles only what it touches.
CXX = x86_64-w64-mingw32-g++
OUT = ../build/native
OBJ = $(OUT)/obj
CXXFLAGS = -O2 -Wall -Wextra -std=c++17 -fno-exceptions -fno-rtti -MMD -MP
LDFLAGS = -shared -static -s -Wl,--enable-stdcall-fixup
LIBS = -lws2_32 -lshell32

SOURCES = $(wildcard src/*.cpp)
OBJECTS = $(SOURCES:src/%.cpp=$(OBJ)/%.o)

$(OUT)/dinput8.dll: $(OBJECTS) dinput8.def
	$(CXX) -o $@ $(OBJECTS) dinput8.def $(LDFLAGS) $(LIBS)

$(OBJ)/%.o: src/%.cpp
	@mkdir -p $(OBJ)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

clean:
	rm -rf $(OBJ) $(OUT)/dinput8.dll

.PHONY: clean

-include $(OBJECTS:.o=.d)
