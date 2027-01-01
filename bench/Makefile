# Builds build/reader_upstream, build/reader_fork and build/verify.
# MCAP_REPO: a checkout of https://github.com/foxglove/mcap, only for reader_upstream. The headers come from the commit
# MCAP_REF and not from the files on disk, because the checkout can be on another branch. verify does not need it: it
# uses the library of the converter, which verifies the checksums of LZ4 frames.
MCAP_REPO ?=
MCAP_REF  ?= main
BUILD     ?= build
CXXFLAGS  ?= -std=c++20 -O3 -DNDEBUG -Wall -Wextra
LIBS       = -lzstd -llz4 -pthread
UPSTREAM   = $(BUILD)/upstream/cpp/mcap/include
FORK       = third_party/mcap_fork
VENDORED   = ../third_party

all: $(BUILD)/reader_upstream $(BUILD)/reader_fork $(BUILD)/verify

$(BUILD)/upstream/COMMIT:
	$(if $(MCAP_REPO),,$(error MCAP_REPO is not set: set it to a checkout of https://github.com/foxglove/mcap))
	mkdir -p $(BUILD)/upstream
	git -C $(MCAP_REPO) archive $(MCAP_REF) cpp/mcap/include | tar -x -C $(BUILD)/upstream
	git -C $(MCAP_REPO) rev-parse $(MCAP_REF) > $@

$(BUILD)/reader_upstream: reader.cpp $(BUILD)/upstream/COMMIT
	$(CXX) $(CXXFLAGS) -isystem $(UPSTREAM) $< -o $@ $(LIBS)

$(BUILD)/reader_fork: reader.cpp $(wildcard $(FORK)/mcap/*)
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -DMCAP_FORK -isystem $(FORK) $< -o $@ $(LIBS)

$(BUILD)/verify: verify.cpp $(wildcard $(VENDORED)/mcap/*)
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -isystem $(VENDORED) $< -o $@ $(LIBS)

test: $(BUILD)/verify
	python3 test_verify.py $(BUILD)/verify
	python3 test_bench.py

clean:
	rm -rf $(BUILD)

.PHONY: all test clean
