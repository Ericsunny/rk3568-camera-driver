# Use the real host-side segment delivery helper.
.PHONY: test
test:
	$(MAKE) build/host-next/camera_delivery
	$(CC) -std=c11 -Wall -Wextra -Werror tests/events/metrics.c -o build/host-next/events_metrics
	python3 tests/events/test_events.py
	python3 tools/tests/test_frame_metrics.py
