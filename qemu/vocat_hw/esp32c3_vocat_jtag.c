/*
 * ESP32-S3 USB-Serial/JTAG Console Emulation for ESP-VoCat v1.2
 *
 * Stock espressif/qemu leaves esp32c3_jtag as an empty stub returning 0,
 * causing any firmware with CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y (such as
 * official ESP-VoCat voice_chat firmware) to spin forever waiting for
 * SERIAL_IN_EP_DATA_FREE. This model drains TX bytes to stderr and keeps
 * the SOF frame counter advancing so USB-JTAG console works out of the box.
 */

#include "qemu/osdep.h"
#include "hw/sysbus.h"
#include "hw/misc/esp32c3_jtag.h"

#define R_JTAG_EP1          0x00
#define R_JTAG_EP1_CONF     0x04
#define R_JTAG_INT_RAW      0x08
#define R_JTAG_INT_ST       0x0C
#define R_JTAG_INT_ENA      0x10
#define R_JTAG_INT_CLR      0x14
#define R_JTAG_CONF0        0x18
#define R_JTAG_JFIFO_ST     0x20
#define R_JTAG_FRAM_NUM     0x24
#define R_JTAG_IN_EP0_ST    0x28
#define R_JTAG_IN_EP1_ST    0x2C
#define R_JTAG_OUT_EP0_ST   0x38
#define R_JTAG_OUT_EP1_ST   0x3C

static uint32_t s_sof_cnt = 1;
static uint32_t s_int_raw = 0;
static uint32_t s_int_ena = 0;
static uint32_t s_conf0   = 0;

static uint64_t esp32c3_jtag_read(void *opaque, hwaddr addr, unsigned int size)
{
    (void)opaque;
    (void)size;
    switch (addr) {
    case R_JTAG_EP1:
        return 0;
    case R_JTAG_EP1_CONF:
        /* BIT(1) = SERIAL_IN_EP_DATA_FREE (TX FIFO always ready),
         * BIT(2) = SERIAL_OUT_EP_DATA_AVAIL = 0 (no pending RX byte) */
        return (1U << 1);
    case R_JTAG_INT_RAW:
        return s_int_raw | (1U << 3); /* SOF_INT_RAW */
    case R_JTAG_INT_ST:
        return (s_int_raw | (1U << 3)) & s_int_ena;
    case R_JTAG_INT_ENA:
        return s_int_ena;
    case R_JTAG_CONF0:
        return s_conf0;
    case R_JTAG_JFIFO_ST:
        return (1U << 1) | (1U << 5); /* IN_FIFO_EMPTY | OUT_FIFO_EMPTY */
    case R_JTAG_FRAM_NUM:
        return (s_sof_cnt++) & 0x7FFU;
    default:
        return 0;
    }
}

static void esp32c3_jtag_write(void *opaque, hwaddr addr, uint64_t value, unsigned int size)
{
    (void)opaque;
    (void)size;
    uint32_t val = (uint32_t)value;
    switch (addr) {
    case R_JTAG_EP1:
        fputc((int)(val & 0xFFU), stderr);
        if ((val & 0xFFU) == '\n') {
            fflush(stderr);
        }
        break;
    case R_JTAG_EP1_CONF:
        if (val & 1U) { /* WR_DONE flush */
            fflush(stderr);
        }
        break;
    case R_JTAG_INT_ENA:
        s_int_ena = val;
        break;
    case R_JTAG_INT_CLR:
        s_int_raw &= ~val;
        break;
    case R_JTAG_CONF0:
        s_conf0 = val;
        break;
    default:
        break;
    }
}

static const MemoryRegionOps esp32c3_jtag_ops = {
    .read = esp32c3_jtag_read,
    .write = esp32c3_jtag_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void esp32c3_jtag_reset_hold(Object *obj, ResetType type)
{
    (void)obj;
    (void)type;
    s_sof_cnt = 1;
    s_int_raw = 0;
    s_int_ena = 0;
}

static void esp32c3_jtag_realize(DeviceState *dev, Error **errp)
{
    (void)dev;
    (void)errp;
}

static void esp32c3_jtag_init(Object *obj)
{
    ESP32C3UsbJtagState *s = ESP32C3_JTAG(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &esp32c3_jtag_ops, s,
                          TYPE_ESP32C3_JTAG, ESP32C3_JTAG_REGS_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);
}

static void esp32c3_jtag_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);
    rc->phases.hold = esp32c3_jtag_reset_hold;
    dc->realize = esp32c3_jtag_realize;
}

static const TypeInfo esp32c3_jtag_info = {
    .name = TYPE_ESP32C3_JTAG,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(ESP32C3UsbJtagState),
    .instance_init = esp32c3_jtag_init,
    .class_init = esp32c3_jtag_class_init,
};

static void esp32c3_jtag_types(void)
{
    type_register_static(&esp32c3_jtag_info);
}

type_init(esp32c3_jtag_types)
