# Standalone Linux host tests. None of these tools enter the target package.
OUT := build/host-next
.PHONY: test sd
test: sd

sd:
	mkdir -p $(OUT)
	$(CXX) -std=c++17 -O2 -Wall -Wextra -Werror tools/recording_sd_check.cpp -o $(OUT)/recording_sd_check
	python3 tests/recording/test_sd.py $(OUT)/recording_sd_check
	$(MAKE) test-volume
	$(MAKE) $(OUT)/test_launcher $(OUT)/camera_demo $(OUT)/camera_service
	$(OUT)/test_launcher
