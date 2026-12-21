SDK ?= $(shell xcrun --show-sdk-path)
BUILD_DIR := ../../build
TOOL_BIN := $(BUILD_DIR)/AcerBatteryForceTool

.PHONY: all clean

all: $(TOOL_BIN)

$(TOOL_BIN): main.swift BridgingHeader.h ../../shared/AcerBatteryProtocol.h
	mkdir -p $(BUILD_DIR)
	swiftc \
		-O \
		-target x86_64-apple-macosx13.0 \
		-sdk $(SDK) \
		-import-objc-header BridgingHeader.h \
		-framework IOKit \
		main.swift \
		-o $(TOOL_BIN)

clean:
	rm -f $(TOOL_BIN)
