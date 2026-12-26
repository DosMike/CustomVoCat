/*
 * ESP32-S3 GPIO emulation with ESP-VoCat v1.2 hooks:
 *   - GPIO 0..48 OUT / OUT1 / ENABLE / ENABLE1 / IN / IN1
 *   - GPIO 43 (OUT1 bit 11, active-LOW) -> MicBoard Green Status LED
 *   - GPIO 10 (BSP_LCD_TOUCH_INT, active-LOW) -> CST816S Touch IRQ on VoCat SHM updates
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "qemu/timer.h"
#include "hw/hw.h"
#include "hw/sysbus.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "hw/gpio/esp32s3_gpio.h"
#include "hw/misc/vocat_bridge.h"

#define R_GPIO_OUT          0x004
#define R_GPIO_OUT_W1TS     0x008
#define R_GPIO_OUT_W1TC     0x00C
#define R_GPIO_OUT1         0x010
#define R_GPIO_OUT1_W1TS    0x014
#define R_GPIO_OUT1_W1TC    0x018
#define R_GPIO_ENABLE       0x020
#define R_GPIO_ENABLE_W1TS  0x024
#define R_GPIO_ENABLE_W1TC  0x028
#define R_GPIO_ENABLE1      0x02C
#define R_GPIO_ENABLE1_W1TS 0x030
#define R_GPIO_ENABLE1_W1TC 0x034
#define R_GPIO_STRAP        0x038
#define R_GPIO_IN           0x03C
#define R_GPIO_IN1          0x040
#define R_GPIO_STATUS       0x044
#define R_GPIO_STATUS_W1TS  0x048
#define R_GPIO_STATUS_W1TC  0x04C
#define R_GPIO_STATUS1      0x050
#define R_GPIO_STATUS1_W1TS 0x054
#define R_GPIO_STATUS1_W1TC 0x058
#define R_GPIO_PCPU_INT     0x05C
#define R_GPIO_PCPU_NMI     0x060
#define R_GPIO_PCPU_INT1    0x068
#define R_GPIO_PCPU_NMI1    0x06C
#define R_GPIO_PIN0         0x074
#define R_GPIO_PIN_MAX      (R_GPIO_PIN0 + 49 * 4)

#define VOCAT_TOUCH_INT_PIN 10
#define VOCAT_LED_PIN_BIT   (1U << (43 - 32)) /* GPIO43 = bit 11 in OUT1 */

typedef struct {
    uint32_t out0;
    uint32_t out1;
    uint32_t enable0;
    uint32_t enable1;
    uint32_t status0;
    uint32_t status1;
    uint32_t pin_cfg[49];
    uint32_t last_touch_seq;
    bool     last_touch_pressed;
    QEMUTimer *touch_timer;
    Esp32GpioState *gpio;
} VocatGpioExtra;

static VocatGpioExtra s_extra;

static uint32_t vocat_gpio_pcpu_int0(void)
{
    uint32_t mask = 0;
    for (int i = 0; i < 32; ++i) {
        if ((s_extra.pin_cfg[i] >> 13) & 0x1FU) {
            mask |= (1U << i);
        }
    }
    return s_extra.status0 & mask;
}

static uint32_t vocat_gpio_pcpu_int1(void)
{
    uint32_t mask = 0;
    for (int i = 32; i < 49; ++i) {
        if ((s_extra.pin_cfg[i] >> 13) & 0x1FU) {
            mask |= (1U << (i - 32));
        }
    }
    return s_extra.status1 & mask;
}

static void vocat_gpio_update_irq(void)
{
    if (!s_extra.gpio) {
        return;
    }
    bool pending = (vocat_gpio_pcpu_int0() != 0) || (vocat_gpio_pcpu_int1() != 0);
    qemu_set_irq(s_extra.gpio->irq, pending ? 1 : 0);
}

static void vocat_touch_poll_cb(void *opaque)
{
    (void)opaque;
    vocat_shm_t *shm = vocat_bridge_get();
    uint32_t seq = atomic_load_explicit(&shm->touch_seq, memory_order_acquire);
    bool pressed = atomic_load_explicit(&shm->touch_pressed, memory_order_acquire) != 0;

    /* Fire CST816S Touch INT (GPIO10) on any state/position update, or periodically while held */
    if (seq != s_extra.last_touch_seq || pressed != s_extra.last_touch_pressed || pressed) {
        s_extra.last_touch_seq = seq;
        s_extra.last_touch_pressed = pressed;

        if ((s_extra.pin_cfg[VOCAT_TOUCH_INT_PIN] >> 13) & 0x1FU) {
            s_extra.status0 |= (1U << VOCAT_TOUCH_INT_PIN);
            vocat_gpio_update_irq();
        }
    }

    timer_mod(s_extra.touch_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 15 * SCALE_MS);
}

static uint64_t esp32s3_gpio_read(void *opaque, hwaddr addr, unsigned int size)
{
    Esp32GpioState *s = ESP32_GPIO(opaque);

    if (addr >= R_GPIO_PIN0 && addr < R_GPIO_PIN_MAX) {
        return s_extra.pin_cfg[(addr - R_GPIO_PIN0) / 4];
    }

    switch (addr) {
    case R_GPIO_OUT:      return s_extra.out0;
    case R_GPIO_OUT1:     return s_extra.out1;
    case R_GPIO_ENABLE:   return s_extra.enable0;
    case R_GPIO_ENABLE1:  return s_extra.enable1;
    case R_GPIO_STRAP:    return s->strap_mode;
    case R_GPIO_IN: {
        uint32_t in0 = (s_extra.out0 & s_extra.enable0) | (~s_extra.enable0);
        /* GPIO10 (CST816S Touch INT) is active-LOW */
        bool touched = vocat_bridge_get_touch(NULL, NULL);
        if (touched) {
            in0 &= ~(1U << VOCAT_TOUCH_INT_PIN);
        } else {
            in0 |= (1U << VOCAT_TOUCH_INT_PIN);
        }
        return in0;
    }
    case R_GPIO_IN1:      return (s_extra.out1 & s_extra.enable1) | (~s_extra.enable1 & 0x1FFFFU);
    case R_GPIO_STATUS:   return s_extra.status0;
    case R_GPIO_STATUS1:  return s_extra.status1;
    case R_GPIO_PCPU_INT:
    case R_GPIO_PCPU_NMI:
        return vocat_gpio_pcpu_int0();
    case R_GPIO_PCPU_INT1:
    case R_GPIO_PCPU_NMI1:
        return vocat_gpio_pcpu_int1();
    default:
        return 0;
    }
}

static void esp32s3_gpio_write(void *opaque, hwaddr addr, uint64_t value, unsigned int size)
{
    (void)opaque;
    uint32_t val = (uint32_t)value;

    if (addr >= R_GPIO_PIN0 && addr < R_GPIO_PIN_MAX) {
        s_extra.pin_cfg[(addr - R_GPIO_PIN0) / 4] = val;
        vocat_gpio_update_irq();
        return;
    }

    switch (addr) {
    case R_GPIO_OUT:          s_extra.out0 = val; break;
    case R_GPIO_OUT_W1TS:     s_extra.out0 |= val; break;
    case R_GPIO_OUT_W1TC:     s_extra.out0 &= ~val; break;
    case R_GPIO_OUT1:
        s_extra.out1 = val;
        vocat_bridge_set_led((s_extra.out1 & VOCAT_LED_PIN_BIT) == 0);
        break;
    case R_GPIO_OUT1_W1TS:
        s_extra.out1 |= val;
        vocat_bridge_set_led((s_extra.out1 & VOCAT_LED_PIN_BIT) == 0);
        break;
    case R_GPIO_OUT1_W1TC:
        s_extra.out1 &= ~val;
        vocat_bridge_set_led((s_extra.out1 & VOCAT_LED_PIN_BIT) == 0);
        break;
    case R_GPIO_ENABLE:       s_extra.enable0 = val; break;
    case R_GPIO_ENABLE_W1TS:  s_extra.enable0 |= val; break;
    case R_GPIO_ENABLE_W1TC:  s_extra.enable0 &= ~val; break;
    case R_GPIO_ENABLE1:      s_extra.enable1 = val; break;
    case R_GPIO_ENABLE1_W1TS: s_extra.enable1 |= val; break;
    case R_GPIO_ENABLE1_W1TC: s_extra.enable1 &= ~val; break;
    case R_GPIO_STATUS:
        s_extra.status0 = val;
        vocat_gpio_update_irq();
        break;
    case R_GPIO_STATUS_W1TS:
        s_extra.status0 |= val;
        vocat_gpio_update_irq();
        break;
    case R_GPIO_STATUS_W1TC:
        s_extra.status0 &= ~val;
        vocat_gpio_update_irq();
        break;
    case R_GPIO_STATUS1:
        s_extra.status1 = val;
        vocat_gpio_update_irq();
        break;
    case R_GPIO_STATUS1_W1TS:
        s_extra.status1 |= val;
        vocat_gpio_update_irq();
        break;
    case R_GPIO_STATUS1_W1TC:
        s_extra.status1 &= ~val;
        vocat_gpio_update_irq();
        break;
    default:
        break;
    }
}

static const MemoryRegionOps esp32s3_gpio_ops = {
    .read = esp32s3_gpio_read,
    .write = esp32s3_gpio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void esp32s3_gpio_realize(DeviceState *dev, Error **errp)
{
    Esp32GpioState *s = ESP32_GPIO(dev);
    memset(&s_extra, 0, sizeof(s_extra));
    s_extra.out1 = VOCAT_LED_PIN_BIT; /* LED off (HIGH) */
    s_extra.gpio = s;
    s_extra.touch_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, vocat_touch_poll_cb, s);
    timer_mod(s_extra.touch_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 50 * SCALE_MS);
}

static void esp32s3_gpio_init(Object *obj)
{
    Esp32GpioState *s = ESP32_GPIO(obj);
    object_property_set_int(obj, "strap_mode", ESP32S3_STRAP_MODE_FLASH_BOOT, &error_fatal);
    /* Override parent's iomem ops with full ESP32-S3 GPIO + Touch INT ops */
    s->iomem.ops = &esp32s3_gpio_ops;
}

static void esp32s3_gpio_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    dc->realize = esp32s3_gpio_realize;
}

static const TypeInfo esp32s3_gpio_info = {
    .name = TYPE_ESP32S3_GPIO,
    .parent = TYPE_ESP32_GPIO,
    .instance_size = sizeof(ESP32S3GPIOState),
    .instance_init = esp32s3_gpio_init,
    .class_init = esp32s3_gpio_class_init,
    .class_size = sizeof(ESP32S3GPIOClass),
};

static void esp32s3_gpio_register_types(void)
{
    type_register_static(&esp32s3_gpio_info);
}

type_init(esp32s3_gpio_register_types)
