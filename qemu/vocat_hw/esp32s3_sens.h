#pragma once

#include "hw/sysbus.h"

#define TYPE_ESP32S3_SENS "esp32s3.sens"
#define ESP32S3_SENS(obj) OBJECT_CHECK(ESP32S3SensState, (obj), TYPE_ESP32S3_SENS)

typedef struct ESP32S3SensState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    uint32_t regs[0x200 / 4];
} ESP32S3SensState;
