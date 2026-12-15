CXX      := clang++
CXXFLAGS := -std=c++17 -pthread -O2 -Wall -Wextra
INCLUDES := -I. -Icore -Ihelpers
LDLIBS   :=
ifeq ($(shell uname),Darwin)
LDLIBS   += -framework CoreServices
endif

MFIND_SRCS := mfind.cpp helpers/ignoreRules.cpp
TEST_SRCS  := tests/tests_main.cpp tests/test_ahoCorasick.cpp tests/test_tokenizers.cpp tests/test_search.cpp helpers/ignoreRules.cpp

.PHONY: all build test clean

all: build

build: mfind

HEADERS := $(wildcard core/*.h helpers/*.h tests/*.h)

mfind: $(MFIND_SRCS) $(HEADERS) Makefile
	$(CXX) $(CXXFLAGS) $(INCLUDES) $(MFIND_SRCS) $(LDLIBS) -o mfind

test: run_tests mfind
	./run_tests
	@for test in tests/test_*.py; do python3 "$$test" ./mfind || exit $$?; done

run_tests: $(TEST_SRCS) $(HEADERS) Makefile
	$(CXX) $(CXXFLAGS) $(INCLUDES) $(TEST_SRCS) $(LDLIBS) -o run_tests

clean:
	rm -f mfind run_tests .match_index
	rm -rf .cache
