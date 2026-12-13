# memoriation - build with `make`. No dependencies beyond a C++20 compiler and make.
#
#   make               optimised build  -> bin/memoriation-server
#   make test          unit tests + integration tests (both I/O backends)
#   make asan          ASan/UBSan build -> bin-asan/
#   make asan-test     run all tests against the sanitizer build
#   make clean
#
# Override freely: make CXX=clang++ CXXFLAGS="-O3 -march=native"

CXX      ?= g++
BUILD    ?= release
OPT      ?= -O2
WARN     := -Wall -Wextra -Wpedantic -Wshadow -Wconversion
CXXFLAGS ?= $(OPT)
STD      := -std=c++20
SAN      := -fsanitize=address,undefined -fno-omit-frame-pointer -g -O1

ifeq ($(BUILD),asan)
  EXTRA   := $(SAN)
  OUT     := bin-asan
  OBJ     := build-asan
else
  EXTRA   :=
  OUT     := bin
  OBJ     := build
endif

ALL_FLAGS := $(STD) $(WARN) $(CXXFLAGS) $(EXTRA) -Isrc -MMD -MP
LDLIBS    := -lpthread

LIB_SRCS := $(filter-out src/main.cpp,$(shell find src -name '*.cpp'))
LIB_OBJS := $(LIB_SRCS:src/%.cpp=$(OBJ)/%.o)
MAIN_OBJ := $(OBJ)/main.o

all: $(OUT)/memoriation-server

$(OBJ)/%.o: src/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(ALL_FLAGS) -c $< -o $@

$(OUT)/memoriation-server: $(LIB_OBJS) $(MAIN_OBJ)
	@mkdir -p $(OUT)
	$(CXX) $(ALL_FLAGS) $^ -o $@ $(LDLIBS)

$(OUT)/memoriation-unit: tests/unit.cpp $(LIB_OBJS)
	@mkdir -p $(OUT)
	$(CXX) $(ALL_FLAGS) $^ -o $@ $(LDLIBS)

test: $(OUT)/memoriation-server $(OUT)/memoriation-unit
	./$(OUT)/memoriation-unit
	python3 tests/integration.py --server ./$(OUT)/memoriation-server

asan:
	$(MAKE) BUILD=asan all

asan-test:
	$(MAKE) BUILD=asan test

clean:
	rm -rf bin bin-asan build build-asan

-include $(shell find $(OBJ) -name '*.d' 2>/dev/null)

.PHONY: all test asan asan-test clean
