# rk3568-camera-driver — 顶层 Makefile
#
# 用途: 在 RK3568 板上一键编译本仓库的板端工具。
# 内核侧 driver/ov8858_sm 在本 BSP 是内建(CONFIG_VIDEO_OV8858_SM=y),改动必须
# 重编 Image 刷 /boot —— 交叉编译流程见 tools/README.md,不在本文件覆盖范围。
#
# 常用:
#   make              # 全部板端目标(apps 要求 RGA/RKNN 头与库齐全)
#   make tools        # 板端工具组，不依赖 RGA/RKNN 开发包；rkcammon 使用 C++17
#   make apps         # evrec / camd(需 librockchip_mpp + RGA/RKNN;
#                     #   cam_rtsp 已删除(docs/38 H6), 产品入口=evrec --rtsp)
#   make spy          # ioctlspy(LD_PRELOAD 注入库,-shared)
#   make clean
#
# 例外(本 Makefile 有意不编,见 tools/README.md):
#   compat_test / hdr_cfg —— 需要 vendor UAPI 头(linux/rk-camera-module.h 等),
#   设计为 VM 交叉编译(32/64 两版),流程在 tools/README。
#
# 可覆盖: make RKNN_INC=/path/to/rknn/include

CC      ?= gcc
CXX     ?= g++
CFLAGS  ?= -O2 -Wall
CXXFLAGS ?= -O2 -Wall -Wextra -std=c++17

# Native RK builds use hardware frames when the FFmpeg development ABI is present.
# Cross builds can select the target pkg-config wrapper and force an explicit choice.
PKG_CONFIG ?= pkg-config
DRM_PRIME ?= auto
PRIME_PKGS := libavformat libavcodec libavutil
ifeq ($(DRM_PRIME),auto)
  PRIME_ENABLED := $(shell test "$$(uname -m)" = aarch64 && $(CXX) -dumpmachine | grep -q '^aarch64' && $(PKG_CONFIG) --exists $(PRIME_PKGS) && echo 1)
else ifeq ($(DRM_PRIME),0)
  PRIME_ENABLED := 0
else ifeq ($(DRM_PRIME),1)
  PRIME_ENABLED := $(DRM_PRIME)
else
  $(error DRM_PRIME must be auto, 0 or 1)
endif
ifeq ($(PRIME_ENABLED),1)
  PRIME_CFLAGS = -DCAMERA_DRM_PRIME $(shell $(PKG_CONFIG) --cflags $(PRIME_PKGS))
  PRIME_LIBS = $(shell $(PKG_CONFIG) --libs $(PRIME_PKGS))
endif
PTH     := -pthread

# ---- 依赖探测: 缺头文件时提示；apps 固定使用 RGA+RKNN 组合 ----
RGA_INC  ?= /usr/include/rga
RKNN_INC ?= /root/npu/3rdparty/rknpu2/include

HAVE_RGA  := $(shell test -f $(RGA_INC)/im2d.h      && echo 1)
HAVE_RKNN := $(shell test -f $(RKNN_INC)/rknn_api.h && echo 1)

DEFS := -DHAVE_RGA -DHAVE_RKNN   # apps 组专用; tools 组不依赖
INCS := -I$(RGA_INC) -I$(RKNN_INC)
APP_LIBS := -lrockchip_mpp -lrga -lrknnrt -lm

ifndef HAVE_RGA
$(warning RGA 头未找到: apps 将编译失败(可 make tools 先行))
endif
ifndef HAVE_RKNN
$(warning RKNN 头未找到($(RKNN_INC)): 可 make RKNN_INC=... 指定)
endif

# ---- 板端独立工具 ----
TOOLS := reg_switch fi_probe fi_test streamoff_test tryfmt_test \
         focus_score st_burn rkcammon

APP_BIN := evrec camd camera_demo camera_service camera_delivery camera_retention resolve_camera

.PHONY: all tools apps entrance spy clean

all: tools apps spy

tools: $(TOOLS) hdr_demo

apps: $(APP_BIN)

# Single IMX415 service and its runtime helpers.
entrance: camera_demo resolve_camera camera_service camera_delivery camera_retention evrec

# The six target executables and their profiles travel as one directory.
# Rebuild the small candidate set on every release build, even when only
# the compiler, sysroot or external SDK headers changed.
NEXT := build/entrance-next
HOST_NEXT := build/host-next
NEXT_CXX := camera_demo resolve_camera camera_service camera_delivery camera_retention
NEXT_PROGRAMS := $(NEXT_CXX) evrec rkcammon camera_ready
MONITOR_HEADERS := tools/compat/preview.h tools/compat/rkcammon_memmon.h src/health/preview_live.h src/health/evrec_memstats.h src/resource/unique.h tools/rkcammon_journal.h tools/rkcammon_timing.h tools/rkcammon_phases.h tools/rkcammon_rtsp.h src/health/status.h src/health/channel.h
MONITOR_HEADERS += src/health/result_age.h src/detect/result_match.h
NEXT_PROFILES := config/final-demo.env config/imx415-isp.env config/imx415-isp-30.env config/ov8858-isp.env
EVENT_SRC := src/event/preroll.c src/event/policy.c
SESSION_SRC := src/capture/frame.c src/capture/session.c src/encode/mpp_session.c
DETECT_SRC := src/detect/result_match.c src/detect/selfpath.c src/detect/worker.c
WRITER_SRC := src/storage/segment_writer.c src/storage/segment_io.c src/storage/journal.c
DETECT_CPP := src/detect/yolo.cpp src/detect/rga_preprocess.cpp src/detect/rknn_session.cpp
SESSION_CPP := src/capture/device.cpp src/encode/setup.cpp
RECORDER_CPP := src/recorder/main.cpp $(SESSION_CPP) $(DETECT_CPP)
NEXT_RECORDER := tools/evrec.c src/recorder/dispatch.c tools/rtsp_hub.c src/health/progress_guard.c src/health/channel.c src/preview/rtsp_policy.c src/storage/volume.c $(EVENT_SRC) $(SESSION_SRC) $(DETECT_SRC) $(WRITER_SRC)
STORAGE_HEADERS := src/storage/names.h src/storage/volume.h src/storage/journal.h src/config/recorder_options.h
NEXT_HEADERS := tools/rtsp_hub.h $(wildcard tools/evrec*.h) src/health/progress_guard.h src/preview/rtsp_policy.h $(WRITER_SRC:.c=.h)
NEXT_CPP_HEADERS := src/resource/unique.h src/storage/target.h tools/camera_process.h tools/camera_json.h tools/camera_retention.h src/config/candidate.h src/detect/sampling.h
NEXT_HEADERS += src/detect/sampling.h
HOST_CC ?= cc
HOST_CXX ?= g++
HOST_FLAGS := -O2 -std=c++17 -Wall -Wextra -Werror -pthread

.PHONY: entrance-next test-entrance-next FORCE
FORCE:

$(NEXT) $(NEXT)/config $(HOST_NEXT):
	mkdir -p $@

$(NEXT)/volume.o: src/storage/volume.c $(STORAGE_HEADERS) FORCE | $(NEXT)
	$(CC) $(CFLAGS) $(PTH) -c -o $@ $<

$(NEXT)/journal.o: src/storage/journal.c $(STORAGE_HEADERS) FORCE | $(NEXT)
	$(CC) $(CFLAGS) $(PTH) -c -o $@ $<

$(NEXT)/camera_service $(NEXT)/camera_retention $(NEXT)/camera_delivery: $(NEXT)/volume.o $(NEXT)/journal.o
SUPERVISION := src/service/supervisor.cpp src/service/backlog.cpp
SUPERVISION_HEADERS := src/storage/target.h src/resource/unique.h src/service/supervisor.h src/service/backlog.h src/service/lease.h src/service/receipt.h src/health/channel.h src/health/status.h
$(NEXT)/channel.o: src/health/channel.c src/health/channel.h FORCE | $(NEXT)
	$(CC) $(CFLAGS) $(PTH) -c -o $@ $<
$(HOST_NEXT)/channel.o: src/health/channel.c src/health/channel.h | $(HOST_NEXT)
	$(HOST_CC) -O2 -Wall -Wextra -Werror -pthread -c -o $@ $<
$(NEXT)/camera_service: $(NEXT)/channel.o
$(HOST_NEXT)/camera_service: $(HOST_NEXT)/channel.o
$(NEXT)/camera_service $(HOST_NEXT)/camera_service: $(SUPERVISION) $(SUPERVISION_HEADERS)
$(NEXT)/camera_delivery $(HOST_NEXT)/camera_delivery: src/service/reconcile.cpp src/service/reconcile.h src/service/lease.h src/service/receipt.h src/resource/unique.h
$(NEXT)/camera_retention $(HOST_NEXT)/camera_retention: src/service/lease.h
$(NEXT)/camera_delivery: tools/camera_prime.hpp
$(addprefix $(NEXT)/,$(NEXT_CXX)): $(NEXT)/%: tools/%.cpp $(NEXT_CPP_HEADERS) $(STORAGE_HEADERS) FORCE | $(NEXT)
	$(CXX) $(CXXFLAGS) $(PTH) -DENTRANCE_NEXT $(if $(filter camera_delivery,$*),$(PRIME_CFLAGS)) -o $@ $(strip tools/$*.cpp $(filter src/%.cpp %.o,$^)) $(if $(filter camera_delivery,$*),$(PRIME_LIBS))

# Preserve the C ABI for SDK/task interfaces. Never compile .c as C++.
RECORDER_OBJ := $(addprefix $(NEXT)/obj/,$(NEXT_RECORDER:.c=.o) $(RECORDER_CPP:.cpp=.o))
$(NEXT)/obj/%.o: %.c FORCE | $(NEXT)
	mkdir -p $(@D)
	$(CC) $(CFLAGS) $(PTH) $(DEFS) $(INCS) -DENTRANCE_NEXT -c $< -o $@

$(NEXT)/obj/%.o: %.cpp FORCE | $(NEXT)
	mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(PTH) $(DEFS) $(INCS) -DENTRANCE_NEXT -c $< -o $@

$(NEXT)/evrec: $(RECORDER_OBJ)
	$(CXX) $(CXXFLAGS) $(PTH) $(filter -L%,$(CFLAGS)) $(LDFLAGS) -o $@ $^ $(APP_LIBS) -lcrypto

# Offline validation binary, never installed as part of the service.
$(NEXT)/replay_person: tests/integration/replay_person.cpp $(filter %/policy.o %/preroll.o %/rga_preprocess.o %/rknn_session.o %/yolo.o,$(RECORDER_OBJ))
	$(CXX) $(CXXFLAGS) -Werror $(PTH) $(filter -L%,$(CFLAGS)) $(LDFLAGS) -o $@ $^ $(APP_LIBS)

$(NEXT)/config/%.env: config/%.env FORCE | $(NEXT)/config
	cp --remove-destination $< $@

entrance-next: $(addprefix $(NEXT)/,$(NEXT_PROGRAMS) $(NEXT_PROFILES))
	sha256sum $(NEXT_PROFILES) > $(NEXT)/config.sha256
	cd $(NEXT) && sha256sum -c config.sha256
	cd $(NEXT) && sha256sum $(NEXT_PROGRAMS) $(NEXT_PROFILES) > SHA256SUMS
	$(CC) --version > $(NEXT)/build.txt
	$(CXX) --version >> $(NEXT)/build.txt
	$(CC) -print-sysroot >> $(NEXT)/build.txt
	cd $(NEXT) && readelf -h -d $(NEXT_PROGRAMS) >> build.txt

$(HOST_NEXT)/volume.o: src/storage/volume.c $(STORAGE_HEADERS) | $(HOST_NEXT)
	$(HOST_CC) -O2 -Wall -Wextra -Werror -pthread -c -o $@ $<

$(HOST_NEXT)/journal.o: src/storage/journal.c $(STORAGE_HEADERS) | $(HOST_NEXT)
	$(HOST_CC) -O2 -Wall -Wextra -Werror -pthread -c -o $@ $<

$(HOST_NEXT)/camera_service $(HOST_NEXT)/camera_retention $(HOST_NEXT)/camera_delivery: $(HOST_NEXT)/volume.o $(HOST_NEXT)/journal.o
$(HOST_NEXT)/camera_demo $(HOST_NEXT)/camera_service $(HOST_NEXT)/camera_retention $(HOST_NEXT)/camera_delivery: $(HOST_NEXT)/%: tools/%.cpp $(NEXT_CPP_HEADERS) $(STORAGE_HEADERS) | $(HOST_NEXT)
	$(HOST_CXX) $(HOST_FLAGS) -DENTRANCE_NEXT -o $@ $(strip tools/$*.cpp $(filter src/%.cpp %.o,$^))

$(HOST_NEXT)/test_launcher: tests/unit/test_launcher.cpp tools/camera_process.h src/storage/target.h src/resource/unique.h | $(HOST_NEXT)
	$(HOST_CXX) $(HOST_FLAGS) -Itools -o $@ $<

$(HOST_NEXT)/test_progress_guard: tests/unit/test_progress_guard.c src/health/progress_guard.c src/health/progress_guard.h | $(HOST_NEXT)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -Isrc/health -o $@ $(filter %.c,$^)

test-entrance-next: test-ownership $(addprefix $(HOST_NEXT)/,camera_demo camera_service camera_retention test_launcher test_progress_guard) test-rtsp-next test-volume test-event-next test-frame test-selfpath test-segment-writer
	$(HOST_NEXT)/test_launcher
	$(HOST_NEXT)/test_ready
	$(HOST_NEXT)/test_progress_guard

.PHONY: test-ownership
test-ownership: | $(HOST_NEXT)
	$(HOST_CXX) $(HOST_FLAGS) tests/unit/test_ownership.cpp -o $(HOST_NEXT)/test_ownership
	$(HOST_NEXT)/test_ownership

.PHONY: test-segment-writer
test-segment-writer: | $(HOST_NEXT)
	$(HOST_CC) -O2 -Wall -Wextra -Werror tests/unit/test_packet_integrity.c -lcrypto -o $(HOST_NEXT)/test_packet_integrity
	$(HOST_NEXT)/test_packet_integrity
	$(HOST_CC) -O1 -g -Wall -Wextra -Werror -pthread tests/unit/test_segment_writer.c \
		$(WRITER_SRC) src/storage/volume.c src/event/preroll.c \
		-Wl,--wrap=fdatasync,--wrap=fwrite,--wrap=malloc -lcrypto -o $(HOST_NEXT)/test_segment_writer
	timeout 15 $(HOST_NEXT)/test_segment_writer

.PHONY: test-selfpath
test-selfpath: | $(HOST_NEXT)
	$(HOST_CC) -std=c11 -O2 -g -Wall -Wextra -Werror tests/unit/test_result_match.c src/detect/result_match.c -o $(HOST_NEXT)/test_result_match
	$(HOST_NEXT)/test_result_match
	$(HOST_CC) -O1 -g -Wall -Wextra -Werror -pthread tests/unit/test_selfpath.c src/detect/result_match.c src/detect/selfpath.c src/event/policy.c \
		-Wl,--wrap=clock_gettime -o $(HOST_NEXT)/test_selfpath
	timeout 15 $(HOST_NEXT)/test_selfpath

.PHONY: test-frame
test-frame: | $(HOST_NEXT)
	$(HOST_CC) -std=c11 -O2 -g -Wall -Wextra -Werror tests/unit/test_frame.c src/capture/frame.c -o $(HOST_NEXT)/test_frame
	$(HOST_NEXT)/test_frame

.PHONY: test-event-next
test-event-next: | $(HOST_NEXT)
	$(HOST_CC) -std=c11 -O2 -g -Wall -Wextra -Werror tests/unit/test_preroll_next.c src/event/preroll.c -o $(HOST_NEXT)/preroll
	$(HOST_NEXT)/preroll
	$(HOST_CC) -std=c11 -O2 -g -Wall -Wextra -Werror tests/unit/test_event_policy.c src/event/policy.c -o $(HOST_NEXT)/test_event_policy
	$(HOST_NEXT)/test_event_policy

.PHONY: test-volume
test-volume: | $(HOST_NEXT)
	$(HOST_CC) -O2 -g -Wall -Wextra -Werror -pthread tests/unit/test_volume.c \
		src/storage/volume.c -Wl,--wrap=fstatvfs,--wrap=statvfs,--wrap=fdatasync -o $(HOST_NEXT)/test_volume
	$(HOST_NEXT)/test_volume

.PHONY: test-rtsp-next
test-rtsp-next: | $(HOST_NEXT)
	$(HOST_CC) -O1 -g -Wall -Wextra -Werror -pthread -DENTRANCE_NEXT \
		tests/unit/test_rtsp_next.c src/preview/rtsp_policy.c \
		-Wl,--wrap=send,--wrap=pthread_mutex_lock,--wrap=pthread_cond_wait -o $(HOST_NEXT)/test_rtsp_next
	timeout 90 $(HOST_NEXT)/test_rtsp_next
	$(HOST_CC) -O1 -g -Wall -Wextra -Werror -pthread -DENTRANCE_NEXT \
		tools/tests/rtsp_shutdown_test.c src/preview/rtsp_policy.c -o $(HOST_NEXT)/test_fua_next
	timeout 8 $(HOST_NEXT)/test_fua_next
	$(HOST_CC) -O1 -g -Wall -Wextra -Werror -pthread -DENTRANCE_NEXT \
		tools/tests/rtsp_wire_test.c src/preview/rtsp_policy.c -o $(HOST_NEXT)/test_wire_next
	$(HOST_NEXT)/test_wire_next

.PHONY: test-rtsp-clients
test-rtsp-clients: | $(HOST_NEXT)
	$(HOST_CC) -O1 -g -Wall -Wextra -Werror -pthread -DENTRANCE_NEXT \
		tests/unit/test_rtsp_clients.c src/preview/rtsp_policy.c -Wl,--wrap=send -o $(HOST_NEXT)/test_rtsp_clients
	ffmpeg -nostdin -loglevel error -y -f lavfi -i testsrc2=size=1280x720:rate=15 \
		-frames:v 1 -c:v libx264 -preset ultrafast -qp 16 -f h264 $(HOST_NEXT)/sample.h264
	timeout 25 $(HOST_NEXT)/test_rtsp_clients $(HOST_NEXT)/sample.h264 $(HOST_NEXT)/decoded.frames

SDK_HOST_FLAGS := -O1 -g -Wall -Werror -ffunction-sections -fdata-sections $(PTH) $(DEFS) $(INCS)
.PHONY: test-media-lifetime
test-media-lifetime: | $(HOST_NEXT)
	$(HOST_CC) $(SDK_HOST_FLAGS) -c src/capture/frame.c -o $(HOST_NEXT)/layout.o
	$(HOST_CC) $(SDK_HOST_FLAGS) -c src/encode/mpp_session.c -o $(HOST_NEXT)/encoder_tasks.o
	$(HOST_CXX) -std=c++17 $(SDK_HOST_FLAGS) -Dmain=scoped_main -c src/recorder/main.cpp -o $(HOST_NEXT)/scoped_main.o
	$(HOST_CXX) -std=c++17 $(SDK_HOST_FLAGS) -Wextra tests/unit/test_media_lifetime.cpp $(SESSION_CPP) \
		$(HOST_NEXT)/scoped_main.o $(HOST_NEXT)/layout.o $(HOST_NEXT)/encoder_tasks.o -Wl,--gc-sections -o $(HOST_NEXT)/test_media_lifetime
	$(HOST_NEXT)/test_media_lifetime

.PHONY: test-detector
test-detector: | $(HOST_NEXT)
	$(HOST_CXX) -std=c++17 $(SDK_HOST_FLAGS) -Wextra tests/unit/test_detector.cpp $(DETECT_CPP) -o $(HOST_NEXT)/test_detector
	$(HOST_NEXT)/test_detector
	$(HOST_CC) $(SDK_HOST_FLAGS) -c tests/unit/test_yolo_equivalence.c -o $(HOST_NEXT)/legacy_yolo.o
	$(HOST_CXX) -std=c++17 $(SDK_HOST_FLAGS) $(HOST_NEXT)/legacy_yolo.o src/detect/yolo.cpp -Wl,--gc-sections -lm -o $(HOST_NEXT)/test_yolo
	$(HOST_NEXT)/test_yolo

# Native Linux, with the same SDK headers but no board or vendor libraries.
.PHONY: test-entrance-sdk
test-entrance-sdk: test-detector test-media-lifetime | $(HOST_NEXT)
	$(HOST_CXX) -std=c++17 $(SDK_HOST_FLAGS) -Wextra -c src/capture/device.cpp -o $(HOST_NEXT)/capture_device.o
	$(HOST_CC) -O1 -g -Wall -Werror -ffunction-sections -fdata-sections $(PTH) \
		$(DEFS) $(INCS) -DENTRANCE_NEXT tests/unit/test_capture_wait.c src/health/progress_guard.c $(EVENT_SRC) $(SESSION_SRC) $(HOST_NEXT)/capture_device.o -lstdc++ \
		-Wl,--gc-sections,--wrap=clock_gettime,--wrap=poll,--wrap=ioctl -lm -o $(HOST_NEXT)/test_capture_wait
	$(HOST_NEXT)/test_capture_wait
	$(HOST_CC) -O1 -g -Wall -Werror -ffunction-sections -fdata-sections $(PTH) \
		$(DEFS) $(INCS) -DENTRANCE_NEXT tests/unit/test_frame_dispatch.c src/recorder/dispatch.c $(SESSION_SRC) src/event/preroll.c \
		-Wl,--gc-sections -lm -o $(HOST_NEXT)/test_frame_dispatch
	$(HOST_NEXT)/test_frame_dispatch
	$(HOST_CC) -O1 -g -Wall -Werror $(PTH) $(INCS) tests/unit/test_selfpath_worker.c \
		src/detect/worker.c src/capture/session.c src/capture/frame.c $(HOST_NEXT)/capture_device.o -lstdc++ -o $(HOST_NEXT)/test_selfpath_worker
	timeout 15 $(HOST_NEXT)/test_selfpath_worker
	$(HOST_CC) -O1 -g -Wall -Werror -ffunction-sections -fdata-sections $(PTH) \
		$(DEFS) $(INCS) -DENTRANCE_NEXT tests/unit/test_event_output.c src/storage/volume.c $(EVENT_SRC) $(WRITER_SRC) \
		-Wl,--gc-sections,--wrap=fdatasync -lm -lcrypto -o $(HOST_NEXT)/test_event_output
	$(HOST_CXX) $(HOST_FLAGS) -Itools tests/unit/test_event_json.cpp -o $(HOST_NEXT)/test_event_json
	$(HOST_NEXT)/test_event_json

.PHONY: test-event-media
.PHONY: test-supervision test-delivery-queue
SUPERVISION_OBJ := $(addprefix $(HOST_NEXT)/,volume.o journal.o channel.o)
$(HOST_NEXT)/test_service: tools/camera_service.cpp $(SUPERVISION) $(SUPERVISION_HEADERS) $(SUPERVISION_OBJ)
	$(HOST_CXX) $(HOST_FLAGS) -DENTRANCE_NEXT -DENTRANCE_TEST_SUPERVISOR $(filter %.cpp %.o,$^) -o $@

$(HOST_NEXT)/test_supervisor: tests/integration/test_supervisor.cpp $(SUPERVISION_OBJ) src/health/status.h src/health/channel.h
	$(HOST_CXX) $(HOST_FLAGS) -DENTRANCE_NEXT $(filter %.cpp %.o,$^) -lcrypto -o $@

test-supervision: $(HOST_NEXT)/test_service $(HOST_NEXT)/test_supervisor $(HOST_NEXT)/rkcammon
	timeout 60 $(HOST_NEXT)/test_supervisor $(HOST_NEXT)/test_service doubles

test-delivery-queue: $(HOST_NEXT)/camera_service $(HOST_NEXT)/camera_delivery $(HOST_NEXT)/test_supervisor
	ffmpeg -nostdin -loglevel error -y -f lavfi -i testsrc2=size=192x128:rate=25 -frames:v 1 -c:v libx264 -preset ultrafast -f h264 $(HOST_NEXT)/queue.h264
	timeout 90 $(HOST_NEXT)/test_supervisor $(HOST_NEXT)/camera_service real

.PHONY: test-journal
test-journal: $(HOST_NEXT)/volume.o $(HOST_NEXT)/journal.o
	$(HOST_CC) -O1 -Wall -Wextra -Werror -DENTRANCE_TEST_CRASH -c src/storage/segment_io.c -o $(HOST_NEXT)/test-commit.o
	$(HOST_CXX) $(HOST_FLAGS) -DENTRANCE_NEXT -DENTRANCE_TEST_CRASH tools/camera_delivery.cpp src/service/reconcile.cpp $^ -o $(HOST_NEXT)/delivery-crash
	$(HOST_CXX) $(HOST_FLAGS) -DENTRANCE_NEXT -DENTRANCE_TEST_CRASH tools/camera_retention.cpp $^ -o $(HOST_NEXT)/retention-crash
	$(HOST_CXX) $(HOST_FLAGS) -DENTRANCE_NEXT -DENTRANCE_TEST_CRASH tests/integration/test_journal.cpp src/service/backlog.cpp $(HOST_NEXT)/test-commit.o $^ -lcrypto -o $(HOST_NEXT)/test_journal
	ffmpeg -nostdin -loglevel error -y -f lavfi -i testsrc2=size=192x128:rate=25 -frames:v 1 -c:v libx264 -preset ultrafast -f h264 $(HOST_NEXT)/tiny.h264
	timeout 180 $(HOST_NEXT)/test_journal $(HOST_NEXT)/delivery-crash $(HOST_NEXT)/retention-crash $(HOST_NEXT)/tiny.h264

test-event-media: test-entrance-sdk $(HOST_NEXT)/camera_delivery
	ffmpeg -nostdin -loglevel error -y -f lavfi -i testsrc2=size=1280x720:rate=15 \
		-frames:v 1 -c:v libx264 -preset ultrafast -qp 16 -f h264 $(HOST_NEXT)/event-idr.h264
	$(HOST_NEXT)/test_event_json $(HOST_NEXT)/event-idr.h264
	$(HOST_CC) $(SDK_HOST_FLAGS) -DENTRANCE_NEXT tests/unit/test_confirmation.c src/storage/volume.c \
		$(EVENT_SRC) $(WRITER_SRC) src/detect/selfpath.c src/detect/result_match.c \
		-Wl,--gc-sections,--wrap=clock_gettime -lm -lcrypto -o $(HOST_NEXT)/test_confirmation
	for mode in 0 1 2 3 4 5 6 7 8 9; do timeout 10 $(HOST_NEXT)/test_confirmation $(HOST_NEXT)/event-idr.h264 $$mode || exit 1; done

spy: ioctlspy.so

# ---- 规则 ----
reg_switch: tools/regression/reg_switch.c
	$(CC) $(CFLAGS) $(PTH) -o $@ $< -lm

fi_probe fi_test streamoff_test tryfmt_test focus_score st_burn: %: tools/%.c
	$(CC) $(CFLAGS) $(PTH) -o $@ $< -lm

hdr_demo: tools/hdr_demo.c
	$(CC) $(CFLAGS) -std=gnu99 -o $@ $< -lm

$(NEXT)/camera_ready: tools/camera_ready.cpp tools/camera_process.h src/health/readiness.h $(MONITOR_HEADERS) src/storage/volume.h src/detect/result_match.h FORCE | $(NEXT)
	$(CXX) $(CXXFLAGS) $(PTH) -o $@ $<

$(HOST_NEXT)/test_ready: tests/unit/test_ready.cpp src/health/readiness.h $(MONITOR_HEADERS) src/storage/volume.h src/detect/result_match.h | $(HOST_NEXT)
	$(HOST_CXX) $(HOST_FLAGS) -o $@ $<

$(HOST_NEXT)/camera_ready: tools/camera_ready.cpp tools/camera_process.h src/health/readiness.h $(MONITOR_HEADERS) src/storage/volume.h src/detect/result_match.h | $(HOST_NEXT)
	$(HOST_CXX) $(HOST_FLAGS) -o $@ $<

.PHONY: test-ready-exec
test-ready-exec: $(HOST_NEXT)/camera_ready
	$(HOST_CXX) $(HOST_FLAGS) tests/integration/test_ready_exec.cpp -o $(HOST_NEXT)/test_ready_exec
	timeout 10 $(HOST_NEXT)/test_ready_exec $(HOST_NEXT)/camera_ready

test-entrance-next: $(HOST_NEXT)/test_ready test-ready-exec

$(NEXT)/rkcammon: tools/rkcammon.cpp $(MONITOR_HEADERS) FORCE | $(NEXT)
	$(CXX) $(CXXFLAGS) -o $@ $<

$(HOST_NEXT)/rkcammon: tools/rkcammon.cpp $(MONITOR_HEADERS) | $(HOST_NEXT)
	$(HOST_CXX) $(HOST_FLAGS) -o $@ $<

rkcammon: tools/rkcammon.cpp $(MONITOR_HEADERS)
	$(CXX) $(CXXFLAGS) -o $@ $<

evrec: tools/evrec.c tools/evrec_writer.h tools/evrec_metrics.h tools/evrec_pipeline.h src/detect/detection.h tools/evrec_detect_pipeline.h tools/evrec_selfpath.h tools/rtsp_hub.c tools/rtsp_hub.h
	$(CC) $(CFLAGS) $(PTH) $(DEFS) $(INCS) -o $@ tools/evrec.c tools/rtsp_hub.c $(APP_LIBS)

camd: tools/camd.c
	$(CC) $(CFLAGS) $(PTH) $(DEFS) $(INCS) -o $@ $< $(APP_LIBS)

# Re-evaluate DRM_PRIME and SDK availability when switching build modes.
.PHONY: force-delivery
force-delivery:
camera_delivery: tools/camera_delivery.cpp tools/camera_prime.hpp tools/camera_process.h tools/camera_json.h Makefile force-delivery
	$(CXX) $(CXXFLAGS) -pthread $(PRIME_CFLAGS) -o $@ $< $(PRIME_LIBS)

camera_demo camera_service camera_retention: %: tools/%.cpp tools/camera_process.h tools/camera_json.h
	$(CXX) $(CXXFLAGS) -pthread -o $@ $<

camera_demo camera_service camera_retention: tools/camera_retention.h

resolve_camera: tools/resolve_camera.cpp
	$(CXX) $(CXXFLAGS) -pthread -o $@ $<

# LD_PRELOAD 注入库(无 main)
ioctlspy.so: tools/ioctlspy.c
	$(CC) $(CFLAGS) -shared -fPIC -o $@ $< -ldl

clean:
	rm -f $(TOOLS) $(APP_BIN) hdr_demo ioctlspy.so
