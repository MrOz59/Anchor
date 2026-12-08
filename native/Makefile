# Builds the in-game DLL with mingw-w64. Output: build/native/dinput8.dll
CXX = x86_64-w64-mingw32-g++
OUT = ../build/native
CXXFLAGS = -O2 -Wall -Wextra -std=c++17 -fno-exceptions -fno-rtti
LDFLAGS = -shared -static -s -Wl,--enable-stdcall-fixup

$(OUT)/dinput8.dll: coop.cpp dinput8.def
	mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) -o $@ coop.cpp dinput8.def $(LDFLAGS) -lws2_32 -lshell32

clean:
	rm -f $(OUT)/dinput8.dll
