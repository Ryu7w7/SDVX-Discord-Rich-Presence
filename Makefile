CXX = C:/msys64/ucrt64/bin/g++
CXXFLAGS = -O3 -Wall -shared -static -static-libgcc -static-libstdc++
LDFLAGS = -Wl,--kill-at -s -lwinhttp -lws2_32

TARGET = sdvxrpc.dll
SOURCES = main.cpp

all: $(TARGET)

$(TARGET): $(SOURCES)
	$(CXX) $(CXXFLAGS) -o $(TARGET) $(SOURCES) $(LDFLAGS)

clean:
	rm -f $(TARGET)
