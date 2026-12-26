# Independent host target. Run at the repository root.
OUT := build/host-next
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -Werror
IQ := $(OUT)/camera_iq

.PHONY: test
test: $(IQ)
	python3 tests/iq/test_iq.py $(IQ)

$(IQ): tools/iq/camera_iq.cpp tools/iq/metrics.h tools/iq/samples.h
	mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) $< -o $@
