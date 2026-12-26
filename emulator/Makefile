CC      ?= gcc
CFLAGS  := -std=c11 -O2 -Wall -Wextra -fPIC -I../hal/include -I../app/include -I../qemu/vocat_hw
LDFLAGS := -shared -lm -lpthread

# Auto-detect PortAudio for real speaker + microphone support
PA_CFLAGS := $(shell pkg-config --cflags portaudio-2.0 2>/dev/null)
PA_LIBS   := $(shell pkg-config --libs portaudio-2.0 2>/dev/null)

ifneq ($(PA_LIBS),)
    CFLAGS  += -DVOCAT_EMU_PORTAUDIO $(PA_CFLAGS)
    LDFLAGS += $(PA_LIBS)
else
    $(warning PortAudio not found via pkg-config — building emulator with silent audio stub)
endif

BUILD_DIR   := build
HAL_TARGET  := $(BUILD_DIR)/libvocat_emu.so
QEMU_TARGET := $(BUILD_DIR)/libvocat_qemu_bridge.so
APP_SRCS    := $(wildcard ../app/src/*.c)

.PHONY: all clean run test

all: $(HAL_TARGET) $(QEMU_TARGET)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(HAL_TARGET): $(APP_SRCS) src/hal_emulator.c ../hal/include/vocat_hal.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(APP_SRCS) src/hal_emulator.c -o $@ $(LDFLAGS)

$(QEMU_TARGET): src/qemu_shm_client.c ../qemu/vocat_hw/vocat_shm.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) src/qemu_shm_client.c -o $@ $(LDFLAGS)

run: $(HAL_TARGET)
	python3 ui/vocat_emu.py

test: $(HAL_TARGET)
	python3 ui/vocat_emu.py --headless-test

clean:
	rm -rf $(BUILD_DIR)
