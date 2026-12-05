BUILD_DIR ?= build
CFLAGS ?= -O2 -g
HOST_CFLAGS := -std=c11 -Wall -Wextra -Wpedantic
TESTS := $(BUILD_DIR)/test_codec $(BUILD_DIR)/test_client

.PHONY: test clean

test: $(TESTS)
	$(BUILD_DIR)/test_codec
	$(BUILD_DIR)/test_client

$(BUILD_DIR)/test_codec: protocol.c protocol.h tests/test_codec.c | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(HOST_CFLAGS) $(CFLAGS) -I. protocol.c tests/test_codec.c $(LDFLAGS) $(LDLIBS) -o $@

$(BUILD_DIR)/test_client: client.c client.h protocol.c protocol.h tests/test_client.c | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(HOST_CFLAGS) $(CFLAGS) -I. client.c protocol.c tests/test_client.c $(LDFLAGS) $(LDLIBS) -o $@

$(BUILD_DIR):
	mkdir -p $@

clean:
	rm -f $(TESTS)
