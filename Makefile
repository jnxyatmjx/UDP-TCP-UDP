.DEFAULT_GOAL := all

DEPS ?= system
ifeq ($(DEPS),system)
BUILD_DIR ?= build
ZSTD_LIBS := -lzstd
else ifeq ($(DEPS),source)
BUILD_DIR ?= build/source
ASIO_DIR ?= .deps/asio
ZSTD_DIR ?= .deps/zstd
# Git checkout: asio/include. Standalone release archive: include.
ASIO_INCLUDE ?= $(if $(wildcard $(ASIO_DIR)/asio/include/asio.hpp),$(ASIO_DIR)/asio/include,$(ASIO_DIR)/include)
ZSTD_SRC := $(abspath $(ZSTD_DIR)/lib)
ZSTD_ARCHIVE := $(BUILD_DIR)/zstd/libzstd.a
ZSTD_LIBS := $(ZSTD_ARCHIVE)
ZSTD_INPUTS := $(wildcard $(ZSTD_SRC)/*.h $(ZSTD_SRC)/*.mk $(ZSTD_SRC)/*/*.c $(ZSTD_SRC)/*/*.h $(ZSTD_SRC)/*/*.S)
CPPFLAGS += -I$(ZSTD_SRC)

ifneq ($(filter-out clean,$(or $(MAKECMDGOALS),all)),)
ifeq ($(wildcard $(ASIO_INCLUDE)/asio.hpp),)
$(error Asio source header not found: $(ASIO_INCLUDE)/asio.hpp. Set ASIO_DIR or ASIO_INCLUDE; see README.md)
endif
ifneq ($(words $(wildcard $(ZSTD_SRC)/Makefile $(ZSTD_SRC)/zstd.h)),2)
$(error Zstandard sources not found under $(ZSTD_SRC). Set ZSTD_DIR; see README.md)
endif
endif
else
$(error DEPS must be system or source)
endif

CXX ?= c++
PYTHON ?= python3
CPPFLAGS += -DASIO_STANDALONE
ifneq ($(ASIO_INCLUDE),)
CPPFLAGS += -I$(ASIO_INCLUDE)
endif
CXXFLAGS ?= -O2 -g
CXXFLAGS += -std=c++20 -pthread -Wall -Wextra -Wpedantic
LDLIBS += -pthread
ifeq ($(STATIC_CXX),1)
CXX_RUNTIME_FLAGS := -static-libstdc++ -static-libgcc
endif

SOURCES := $(wildcard src/*.cpp)
OBJECTS := $(patsubst src/%.cpp,$(BUILD_DIR)/%.o,$(SOURCES))

all: $(BUILD_DIR)/mdrelay

ifeq ($(DEPS),source)
$(ZSTD_ARCHIVE): $(ZSTD_SRC)/Makefile $(ZSTD_INPUTS)
	@mkdir -p "$(@D)"
	+$(MAKE) -C "$(@D)" -f "$(ZSTD_SRC)/Makefile" -I "$(ZSTD_SRC)" \
		BUILD_DIR=obj LIB_SRCDIR="$(ZSTD_SRC)" CC="$(CC)" AR="$(AR)" libzstd.a
endif

$(BUILD_DIR)/%.o: src/%.cpp
	@mkdir -p "$(@D)"
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(EXTRA_CXXFLAGS) -MMD -MP -c $< -o $@

$(BUILD_DIR)/mdrelay: $(OBJECTS) $(ZSTD_ARCHIVE)
	$(CXX) $(CXXFLAGS) $(EXTRA_CXXFLAGS) $(LDFLAGS) $(CXX_RUNTIME_FLAGS) $(OBJECTS) $(ZSTD_LIBS) $(LDLIBS) -o $@

$(BUILD_DIR)/unit: tests/unit.cpp $(BUILD_DIR)/protocol.o $(BUILD_DIR)/journal.o $(ZSTD_ARCHIVE)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(EXTRA_CXXFLAGS) -Isrc $(LDFLAGS) $(CXX_RUNTIME_FLAGS) $(filter-out $(ZSTD_ARCHIVE),$^) $(ZSTD_LIBS) $(LDLIBS) -o $@

test: $(BUILD_DIR)/mdrelay $(BUILD_DIR)/unit
	$(abspath $(BUILD_DIR)/unit)
	$(PYTHON) tests/integration.py $(abspath $(BUILD_DIR)/mdrelay)

clean:
	rm -rf -- "$(BUILD_DIR)"

-include $(OBJECTS:.o=.d)
.PHONY: all test clean
