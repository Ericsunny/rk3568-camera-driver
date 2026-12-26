# Independent experiments. No root, service, device or module operations.
CFLAGS := -std=gnu11 -Wall -Wextra -Werror -O2
CXXFLAGS := -std=c++17 -Wall -Wextra -Werror -O2
SRC := ../../src
CAP := $(SRC)/capture
VINC := -I$(CAP) -Immap-only
.PHONY: check vivid
check: vivid
vivid: out/vivid-lab
	$< --selftest
	@! $< --vivid /dev/null 1
out:
	mkdir -p $@
out/vivid-lab: vivid.cpp $(CAP)/device.cpp $(CAP)/frame.c $(CAP)/session.c $(CAP)/session.h $(CAP)/frame.h mmap-only/rockchip/mpp_buffer.h $(SRC)/resource/unique.h Makefile | out
	$(CC) $(CFLAGS) $(VINC) -c $(CAP)/frame.c -o out/frame.o
	$(CC) $(CFLAGS) $(VINC) -c $(CAP)/session.c -o out/session.o
	$(CXX) $(CXXFLAGS) $(VINC) -static vivid.cpp $(CAP)/device.cpp out/frame.o out/session.o -o $@
