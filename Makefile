# Makefile for the multithreaded web scraper (mwsv3).
#
#   make            build ./web_scraper
#   make test       build, then run the unit tests and the end-to-end test
#   make clean      remove build products
#
# Compiler and linker flags for libcurl, libxml2 and SQLite come from
# pkg-config when it is installed; otherwise the usual system locations are
# used. CXXFLAGS, CPPFLAGS and LDFLAGS can be overridden or extended from the
# command line, for example:
#   make CXXFLAGS="-O1 -g -fsanitize=thread"

CXX        ?= g++
CXXFLAGS   ?= -O2
PKG_CONFIG ?= pkg-config

WARNINGS := -Wall -Wextra -Wpedantic
PACKAGES := libcurl libxml-2.0 sqlite3

ifeq ($(shell $(PKG_CONFIG) --exists $(PACKAGES) 2>/dev/null && echo yes),yes)
PKG_CFLAGS := $(shell $(PKG_CONFIG) --cflags $(PACKAGES))
PKG_LIBS   := $(shell $(PKG_CONFIG) --libs $(PACKAGES))
else
PKG_CFLAGS := -I/usr/include/libxml2
PKG_LIBS   := -lcurl -lxml2 -lsqlite3
endif

COMPILE := $(CXX) -std=c++17 $(WARNINGS) -pthread $(CXXFLAGS) $(CPPFLAGS) $(PKG_CFLAGS)
LINK    := $(LDFLAGS) $(PKG_LIBS)

.PHONY: all test clean

all: web_scraper

web_scraper: mwsv3.cpp
	$(COMPILE) $< -o $@ $(LINK)

tests/unit_tests: tests/unit_tests.cpp mwsv3.cpp
	$(COMPILE) $< -o $@ $(LINK)

test: web_scraper tests/unit_tests
	./tests/unit_tests
	python3 tests/run_tests.py ./web_scraper

clean:
	rm -f web_scraper tests/unit_tests
