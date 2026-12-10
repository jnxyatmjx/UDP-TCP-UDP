CXX ?= c++
CPPFLAGS += -DASIO_STANDALONE
ifneq ($(ASIO_INCLUDE),)
CPPFLAGS += -I$(ASIO_INCLUDE)
endif
CXXFLAGS ?= -O2 -g
CXXFLAGS += -std=c++20 -pthread -Wall -Wextra -Wpedantic
LDLIBS += -lzstd -pthread
SOURCES := $(wildcard src/*.cpp)
OBJECTS := $(patsubst src/%.cpp,build/%.o,$(SOURCES))

all: build/mdrelay

build/%.o: src/%.cpp
	@mkdir -p build
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -MMD -MP -c $< -o $@

build/mdrelay: $(OBJECTS)
	$(CXX) $(CXXFLAGS) $^ $(LDLIBS) -o $@

build/unit: tests/unit.cpp build/protocol.o build/journal.o
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -Isrc $^ $(LDLIBS) -o $@

test: build/mdrelay build/unit
	./build/unit
	python3 tests/integration.py ./build/mdrelay

clean:
	rm -rf build

-include $(OBJECTS:.o=.d)
.PHONY: all test clean
