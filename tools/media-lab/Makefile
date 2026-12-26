# Default host tests need no camera, encoder, display or USB gadget.
SHELL := /bin/bash
.SHELLFLAGS := -eo pipefail -c
CFLAGS := -std=gnu11 -Wall -Wextra -Werror -O2
CXXFLAGS := -std=c++17 -Wall -Wextra -Werror -O2
SRC := ../../src
CAP := $(SRC)/capture
VINC := -I$(CAP) -Immap-only
.PHONY: check vivid
check: vivid
vivid: out/vivid-lab
	$< --selftest
	@rc=0; $< --vivid /dev/null 1 || rc=$$?; test $$rc -eq 2
out:
	mkdir -p $@
out/vivid-lab: vivid.cpp $(CAP)/device.cpp $(CAP)/frame.c $(CAP)/session.c $(CAP)/session.h $(CAP)/frame.h mmap-only/rockchip/mpp_buffer.h $(SRC)/resource/unique.h Makefile | out
	$(CC) $(CFLAGS) $(VINC) -c $(CAP)/frame.c -o out/frame.o
	$(CC) $(CFLAGS) $(VINC) -c $(CAP)/session.c -o out/session.o
	$(CXX) $(CXXFLAGS) $(VINC) -static vivid.cpp $(CAP)/device.cpp out/frame.o out/session.o -o $@

ENC := $(SRC)/encode
.PHONY: roi roi-mpp
check: roi
roi: out/roi
	python3 roi_compare.py --selftest
	$< --selftest
	$< --source 2 | $< --score 2 | grep '^1,0,0$$'
	@rc=0; $< --score 1 </dev/null || rc=$$?; test $$rc -eq 1
out/roi: roi.cpp Makefile | out
	$(CXX) $(CXXFLAGS) $< -o $@

MPP_INC = -I$(ENC) -I$(MPP_ROOT)/usr/include
MPP_LIB = $(MPP_ROOT)/lib/aarch64-linux-gnu/librockchip_mpp.so.1
roi-mpp: out/roi-mpp
out/roi-mpp: roi.cpp $(ENC)/setup.cpp $(ENC)/mpp_session.c $(ENC)/mpp_session.h Makefile $(MPP_LIB) | out
	test -n "$(MPP_ROOT)"
	$(CROSS_COMPILE)gcc $(CFLAGS) $(MPP_INC) -c $(ENC)/mpp_session.c -o out/roi-session.o
	$(CROSS_COMPILE)g++ $(CXXFLAGS) $(MPP_INC) -DUSE_MPP $< $(ENC)/setup.cpp out/roi-session.o $(MPP_LIB) -o $@

DRM_CFLAGS ?= $(shell pkg-config --cflags libdrm)
DRM_LIBS ?= $(shell pkg-config --libs libdrm)
.PHONY: kms
kms: out/kms
	$< --selftest
	@rc=0; $< --test-only 0 1 2 3 || rc=$$?; test $$rc -eq 2
out/kms: kms.cpp Makefile | out
	$(CXX) $(CXXFLAGS) $(DRM_CFLAGS) $< $(DRM_LIBS) -o $@

.PHONY: uvc
check: uvc
uvc: out/uvc
	$< --selftest
	$< --replay 1 26 < uvc.events
	@rc=0; $< --replay 1 26 </dev/null || rc=$$?; test $$rc -eq 1
	@rc=0; $< --replay 2 26 < uvc.events || rc=$$?; test $$rc -eq 1
	@rc=0; $< --replay 1 34 < uvc.events || rc=$$?; test $$rc -eq 1
	@rc=0; sed '$$d' uvc.events | $< --replay 1 26 >/dev/null || rc=$$?; test $$rc -eq 1
out/uvc: uvc.cpp Makefile | out
	$(CXX) $(CXXFLAGS) $< -o $@

.PHONY: exposure
check: exposure
exposure:
	python3 -B test_exposure.py
	python3 -B test_exposure.py --demo | python3 -B exposure.py > /dev/null
	@rc=0; echo '{}' | python3 -B exposure.py >/dev/null || rc=$$?; test $$rc -eq 1
