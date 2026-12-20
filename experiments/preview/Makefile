# From the top of a disposable unpacked tree. Never patch the development checkout.
LAB := experiments/preview
INC := -I. -I$(DEP)/usr/include -I$(DEP)/usr/include/aarch64-linux-gnu
LIB := -L$(DEP)/lib -Wl,--allow-shlib-undefined
.PHONY: test prepare board player
test:
	$(CC) -std=gnu11 -Wall -Wextra -Werror $(LAB)/test_policy.c -o test_policy
	./test_policy
	$(CXX) -std=c++17 -Wall -Wextra -Werror $(LAB)/test_rate.cpp -o test_rate
	./test_rate

prepare:
	test ! -e .git && test -f .preview-sandbox
	patch --dry-run --fuzz=0 -p1 < $(LAB)/hooks.patch
	patch --fuzz=0 -p1 < $(LAB)/hooks.patch

board:
	test -f .preview-sandbox && grep -q lab_init src/detect/worker.c
	test -n "$(CROSS_COMPILE)" && test -d "$(DEP)/lib" && test -n "$(PREVIEW_DIR)"
	$(CROSS_COMPILE)gcc -std=gnu11 -O2 -Wall -Wextra -Werror -pthread -DENTRANCE_NEXT -I. $(LAB)/viewer.c src/preview/rtsp_policy.c -o viewer
	$(MAKE) CC=$(CROSS_COMPILE)gcc CXX=$(CROSS_COMPILE)g++ \
	  RKNN_INC="$(DEP)/root/npu/3rdparty/rknpu2/include" RGA_INC="$(DEP)/usr/include/rga" \
	  CFLAGS="-O2 -Wall $(INC) $(LIB)" CXXFLAGS="-O2 -std=c++17 -Wall -Wextra $(INC) -DPREVIEW_DIR='\"$(PREVIEW_DIR)\"'" \
	  LDFLAGS="$(LIB)" DEFS="-DHAVE_RGA -DHAVE_RKNN" APP_LIBS="-lrockchip_mpp -lrga -lrknnrt -lm" \
	  RECORDER_CPP="src/recorder/main.cpp src/capture/device.cpp src/encode/setup.cpp src/detect/yolo.cpp src/detect/rga_preprocess.cpp src/detect/rknn_session.cpp $(LAB)/preview.cpp" \
	  DRM_PRIME=1 PRIME_CFLAGS="-DCAMERA_DRM_PRIME" PRIME_LIBS="$(LIB) -lavformat -lavcodec -lavutil" \
	  build/entrance-next/evrec build/entrance-next/camera_delivery

player:
	$(CC) -O2 -Wall -Wextra -Werror -fPIC -shared $(LAB)/render_probe.c -ldl -o render_probe.so
	$(CC) -O2 -Wall -Wextra -Werror $(LAB)/replay.c -o replay

.PHONY: replay-ts
TS_FLAGS ?= $(shell pkg-config --cflags --libs libavformat libavcodec libavutil)
replay-ts:
	$(CC) -O2 -Wall -Wextra -Werror -DREPLAY_TS $(LAB)/replay.c $(TS_FLAGS) -o replay-ts
