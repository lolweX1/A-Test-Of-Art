CXX      := g++
CXXFLAGS := -std=c++17 -O2 -Wall $(shell sdl2-config --cflags)
LDLIBS   := $(shell sdl2-config --libs)
TARGET   := synth

all: $(TARGET)

$(TARGET): main.cpp
	$(CXX) $(CXXFLAGS) $< -o $@ $(LDLIBS)

run: $(TARGET)
	./$(TARGET)

clean:
	rm -f $(TARGET)

.PHONY: all run clean