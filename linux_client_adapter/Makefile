BUILD_DIR ?= build
CFLAGS ?= -O2 -g
CXXFLAGS ?= -O2 -g

TARGET := $(BUILD_DIR)/linux_client_adapter
CXX_OBJECTS := $(addprefix $(BUILD_DIR)/,main.o client_adapter.o)
C_OBJECTS := $(addprefix $(BUILD_DIR)/,client.o protocol.o)
OBJECTS := $(CXX_OBJECTS) $(C_OBJECTS)
DEPS := $(OBJECTS:.o=.d)

.PHONY: all test clean

all: $(TARGET)

test: $(TARGET)
	python3 tests/test_loopback.py "$(TARGET)"

$(TARGET): $(OBJECTS)
	$(CXX) $(LDFLAGS) -o "$@" $^ $(LDLIBS)

$(CXX_OBJECTS): $(BUILD_DIR)/%.o: %.cpp | $(BUILD_DIR)
	$(CXX) $(CPPFLAGS) -I../protocol $(CXXFLAGS) -std=c++17 -Wall -Wextra -Wpedantic -MMD -MP -c "$<" -o "$@"

$(C_OBJECTS): $(BUILD_DIR)/%.o: ../protocol/%.c | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=c11 -Wall -Wextra -Wpedantic -MMD -MP -c "$<" -o "$@"

$(BUILD_DIR):
	mkdir -p "$@"

clean:
	rm -f -- $(TARGET) $(OBJECTS) $(DEPS)

-include $(DEPS)
