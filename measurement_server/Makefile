BUILD_DIR ?= build
CFLAGS ?= -O2 -g
CXXFLAGS ?= -O2 -g

TARGET := $(BUILD_DIR)/measurement_server
CXX_OBJECTS := $(addprefix $(BUILD_DIR)/,main.o cli.o controller.o logger.o)
C_OBJECTS := $(addprefix $(BUILD_DIR)/,server.o protocol.o)
OBJECTS := $(CXX_OBJECTS) $(C_OBJECTS)
DEPS := $(OBJECTS:.o=.d)

.PHONY: all clean

all: $(TARGET)

$(TARGET): $(OBJECTS)
	$(CXX) $(LDFLAGS) -pthread -o "$@" $^ $(LDLIBS)

$(CXX_OBJECTS): $(BUILD_DIR)/%.o: %.cpp | $(BUILD_DIR)
	$(CXX) $(CPPFLAGS) -I../protocol $(CXXFLAGS) -std=c++17 -pthread -MMD -MP -c "$<" -o "$@"

$(C_OBJECTS): $(BUILD_DIR)/%.o: ../protocol/%.c | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=c11 -MMD -MP -c "$<" -o "$@"

$(BUILD_DIR):
	mkdir -p "$@"

clean:
	rm -f -- $(TARGET) $(OBJECTS) $(DEPS)

-include $(DEPS)
