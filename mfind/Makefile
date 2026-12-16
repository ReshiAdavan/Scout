CXX      := clang++
CXXFLAGS := -std=c++17 -pthread -O2 -Wall -Wextra
INCLUDES := -I. -Icore -Ihelpers
LDLIBS   :=
PREFIX   ?= /usr/local
# Release builds pass VERSION=1.2.3 (from the tag); otherwise git describe, else "dev".
VERSION  ?= $(shell git describe --tags --always --dirty 2>/dev/null | sed 's/^v//' || echo dev)
ifeq ($(strip $(VERSION)),)
VERSION  := dev
endif
VERSION_FLAGS := -DSCOUT_VERSION='"$(VERSION)"'
ifeq ($(shell uname),Darwin)
LDLIBS   += -framework CoreServices
endif

MFIND_SRCS := mfind.cpp helpers/ignoreRules.cpp
TEST_SRCS  := tests/tests_main.cpp tests/test_ahoCorasick.cpp tests/test_tokenizers.cpp tests/test_search.cpp helpers/ignoreRules.cpp

.PHONY: all build test clean install uninstall FORCE

all: build

build: mfind

HEADERS := $(wildcard core/*.h helpers/*.h tests/*.h)

# Rebuild when the version changes (for example after tagging), not on every make.
.version: FORCE
	@echo '$(VERSION)' | cmp -s - $@ || echo '$(VERSION)' > $@
FORCE:

mfind: $(MFIND_SRCS) $(HEADERS) Makefile .version
	$(CXX) $(CXXFLAGS) $(VERSION_FLAGS) $(INCLUDES) $(MFIND_SRCS) $(LDFLAGS) $(LDLIBS) -o mfind

test: run_tests mfind
	./run_tests
	@for test in tests/test_*.py; do python3 "$$test" ./mfind || exit $$?; done

run_tests: $(TEST_SRCS) $(HEADERS) Makefile
	$(CXX) $(CXXFLAGS) $(INCLUDES) $(TEST_SRCS) $(LDLIBS) -o run_tests

install: mfind
	install -d $(DESTDIR)$(PREFIX)/bin
	install -m 755 mfind $(DESTDIR)$(PREFIX)/bin/mfind

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/mfind

clean:
	rm -f mfind run_tests .match_index .version
	rm -rf .cache
