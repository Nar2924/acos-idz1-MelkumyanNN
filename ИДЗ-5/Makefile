# Совместимый SDK для установленной версии Apple Clang.
ifeq ($(shell uname -s),Darwin)
ifneq ($(wildcard /Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk),)
SDKROOT ?= /Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk
export SDKROOT
endif
endif

CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra -Wpedantic
CPPFLAGS += -D_POSIX_C_SOURCE=200809L

BUILD = .build
PROGRAMS = garden_app gardener_app monitor_app
SERVER_OBJECTS = $(addprefix $(BUILD)/,garden/main.o garden/garden.o garden/server.o common/config.o common/net.o)
GARDENER_OBJECTS = $(addprefix $(BUILD)/,gardener/main.o common/client.o common/net.o)
MONITOR_OBJECTS = $(addprefix $(BUILD)/,monitor/main.o common/client.o common/net.o)
OBJECTS = $(sort $(SERVER_OBJECTS) $(GARDENER_OBJECTS) $(MONITOR_OBJECTS))

.PHONY: all test clean
all: $(PROGRAMS)

garden_app: $(SERVER_OBJECTS)
gardener_app: $(GARDENER_OBJECTS)
monitor_app: $(MONITOR_OBJECTS)

$(PROGRAMS):
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD)/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

test: all $(BUILD)/model_test
	$(BUILD)/model_test
	sh tests/roles.sh
	sh tests/integration.sh

clean:
	rm -rf $(BUILD) $(PROGRAMS)

-include $(OBJECTS:.o=.d)

.PHONY: test-protocol
test-protocol: all
	python3 tests/protocol.py

MODEL_OBJECTS = $(addprefix $(BUILD)/,tests/model.o garden/garden.o common/config.o common/net.o)
$(BUILD)/model_test: $(MODEL_OBJECTS)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

-include $(BUILD)/tests/model.d

.PHONY: test-network
test-network:
	sh tests/network.sh
