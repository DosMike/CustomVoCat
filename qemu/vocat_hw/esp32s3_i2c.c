/*
 * ESP32-S3 I2C Master Controller + Virtual ESP-VoCat v1.2 I2C Peripherals:
 *   - 0x15: CST816S Capacitive Touchscreen (live from VoCat SHM)
 *   - 0x18: ES8311  Audio DAC Codec (volume & mute -> VoCat SHM)
 *   - 0x40: ES7210  4-Channel Microphone ADC
 *   - 0x55: BQ27220 Battery Fuel Gauge
 *   - 0x68/0x69: BMI270 6-Axis IMU
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "hw/i2c/esp32s3_i2c.h"
#include "hw/misc/vocat_bridge.h"

/* ESP32-S3 I2C Register Offsets (from ESP-IDF v5.5 i2c_reg.h) */
#define R_I2C_CTR         0x04
#define R_I2C_SR          0x08
#define R_I2C_TO          0x0C
#define R_I2C_FIFO_ST     0x14
#define R_I2C_FIFO_CONF   0x18
#define R_I2C_DATA        0x1C
#define R_I2C_INT_RAW     0x20
#define R_I2C_INT_CLR     0x24
#define R_I2C_INT_ENA     0x28
#define R_I2C_INT_STATUS  0x2C
#define R_I2C_COMD0       0x58
#define R_I2C_COMD7       0x74

#define I2C_CTR_TRANS_START     (1U << 5)
#define I2C_CTR_CONF_UPGATE     (1U << 11)
#define I2C_FIFO_RX_RST         (1U << 12)
#define I2C_FIFO_TX_RST         (1U << 13)

#define I2C_INT_RXFIFO_WM       (1U << 0)
#define I2C_INT_TXFIFO_WM       (1U << 1)
#define I2C_INT_END_DETECT      (1U << 3)
#define I2C_INT_TRANS_COMPLETE  (1U << 7)
#define I2C_INT_TRANS_START     (1U << 9)
#define I2C_INT_NACK            (1U << 10)

#define I2C_CMD_RESTART         6
#define I2C_CMD_WRITE           1
#define I2C_CMD_READ            3
#define I2C_CMD_STOP            2
#define I2C_CMD_END             4

/* Shared virtual VoCat board I2C device register banks */
static uint8_t s_es8311_regs[256];
static uint8_t s_es7210_regs[256];
static uint8_t s_bmi270_regs[256];
static bool    s_vocat_i2c_init = false;

static void vocat_i2c_devices_init(void)
{
    if (s_vocat_i2c_init) {
        return;
    }
    s_vocat_i2c_init = true;

    memset(s_es8311_regs, 0, sizeof(s_es8311_regs));
    s_es8311_regs[0xFD] = 0x83; /* Chip ID high */
    s_es8311_regs[0xFE] = 0x11; /* Chip ID low */
    s_es8311_regs[0x32] = 0xBF; /* Default DAC volume ~75% */

    memset(s_es7210_regs, 0, sizeof(s_es7210_regs));
    s_es7210_regs[0x3D] = 0x72;
    s_es7210_regs[0x3E] = 0x10;

    memset(s_bmi270_regs, 0, sizeof(s_bmi270_regs));
    s_bmi270_regs[0x00] = 0x24; /* BMI270 Chip ID */
    s_bmi270_regs[0x21] = 0x01; /* INTERNAL_STATUS: init_ok */
}

static bool vocat_i2c_addr_exists(uint8_t addr)
{
    switch (addr) {
    case 0x15: /* CST816S Touch */
    case 0x18: /* ES8311 Speaker Codec */
    case 0x40: /* ES7210 Mic ADC */
    case 0x41: /* ES7210 alternate addr */
    case 0x55: /* BQ27220 Fuel Gauge */
    case 0x68: /* BMI270 IMU */
    case 0x69: /* BMI270 IMU alt */
        return true;
    default:
        return false;
    }
}

static void vocat_i2c_dev_write(uint8_t addr, uint8_t reg, uint8_t val)
{
    vocat_i2c_devices_init();
    switch (addr) {
    case 0x18: /* ES8311 */
        s_es8311_regs[reg] = val;
        if (reg == 0x32 || reg == 0x31) {
            uint32_t vol_pct = ((uint32_t)s_es8311_regs[0x32] * 100U) / 255U;
            bool muted = (s_es8311_regs[0x31] & 0x60U) != 0;
            vocat_bridge_audio_set_vol(vol_pct, muted);
        }
        break;
    case 0x40:
    case 0x41: /* ES7210 */
        s_es7210_regs[reg] = val;
        break;
    case 0x68:
    case 0x69: /* BMI270 */
        s_bmi270_regs[reg] = val;
        break;
    default:
        break;
    }
}

static uint8_t vocat_i2c_dev_read(uint8_t addr, uint8_t reg)
{
    vocat_i2c_devices_init();
    switch (addr) {
    case 0x15: { /* CST816S Touch */
        int tx = 0, ty = 0;
        bool pressed = vocat_bridge_get_touch(&tx, &ty);
        switch (reg) {
        case 0x01: return 0x00; /* Gesture ID */
        case 0x02: return pressed ? 1 : 0;
        case 0x03: return (uint8_t)((tx >> 8) & 0x0F);
        case 0x04: return (uint8_t)(tx & 0xFF);
        case 0x05: return (uint8_t)((ty >> 8) & 0x0F);
        case 0x06: return (uint8_t)(ty & 0xFF);
        case 0xA7: return 0xB4; /* CST816S Chip ID */
        case 0xA8: return 0x01; /* Proj ID */
        case 0xA9: return 0x01; /* FW Version */
        default:   return 0x00;
        }
    }
    case 0x18: /* ES8311 */
        return s_es8311_regs[reg];
    case 0x40:
    case 0x41: /* ES7210 */
        return s_es7210_regs[reg];
    case 0x55: /* BQ27220 Fuel Gauge */
        switch (reg) {
        case 0x08: return 0x6E; /* Voltage low  (3950 mV = 0x0F6E) */
        case 0x09: return 0x0F; /* Voltage high */
        case 0x2C: return 0x55; /* Relative SoC = 85% */
        case 0x2D: return 0x00;
        default:   return 0x00;
        }
    case 0x68:
    case 0x69: /* BMI270 */
        return s_bmi270_regs[reg];
    default:
        return 0xFF;
    }
}

static void i2c_update_irq(ESP32S3I2CState *s)
{
    uint32_t raw = s->regs[R_I2C_INT_RAW / 4];
    uint32_t ena = s->regs[R_I2C_INT_ENA / 4];
    uint32_t st  = raw & ena;
    s->regs[R_I2C_INT_STATUS / 4] = st;
    qemu_set_irq(s->irq, st != 0 ? 1 : 0);
}

static void i2c_run_commands(ESP32S3I2CState *s)
{
    bool stop = false;
    for (int i = 0; i < 8 && !stop; ++i) {
        uint32_t cmd = s->regs[(R_I2C_COMD0 / 4) + i];
        if (cmd & (1U << 31)) {
            /* Already completed */
            continue;
        }
        uint32_t opcode   = (cmd >> 11) & 0x7U;
        uint32_t byte_num = cmd & 0xFFU;
        bool     ack_en   = ((cmd >> 8) & 0x1U) != 0;

        switch (opcode) {
        case I2C_CMD_RESTART:
            s->trans_active = false;
            s->cur_is_read = false;
            /* Preserve reg_ptr across repeated-start write->read sequence! */
            break;

        case I2C_CMD_WRITE: {
            uint32_t remain = byte_num;
            if (!s->trans_active) {
                if (fifo8_is_empty(&s->tx_fifo)) {
                    stop = true;
                    break;
                }
                uint8_t addr_byte = fifo8_pop(&s->tx_fifo);
                uint8_t new_addr  = addr_byte >> 1;
                bool    is_read   = (addr_byte & 0x1U) != 0;
                remain = (remain > 0) ? (remain - 1) : 0;

                if (!vocat_i2c_addr_exists(new_addr)) {
                    if (ack_en) {
                        s->regs[R_I2C_INT_RAW / 4] |= I2C_INT_NACK;
                    }
                    s->trans_active = false;
                    s->regs[(R_I2C_COMD0 / 4) + i] = cmd | (1U << 31);
                    stop = true;
                    break;
                }

                if (new_addr != s->cur_addr) {
                    s->reg_ptr_set = false;
                    s->reg_ptr = 0;
                }
                s->cur_addr = new_addr;
                s->cur_is_read = is_read;
                s->trans_active = true;
                if (!is_read) {
                    s->reg_ptr_set = false;
                }
            }

            for (uint32_t b = 0; b < remain; ++b) {
                if (fifo8_is_empty(&s->tx_fifo)) {
                    break;
                }
                uint8_t data = fifo8_pop(&s->tx_fifo);
                if (!s->reg_ptr_set) {
                    s->reg_ptr = data;
                    s->reg_ptr_set = true;
                } else {
                    vocat_i2c_dev_write(s->cur_addr, s->reg_ptr, data);
                    s->reg_ptr++;
                }
            }
            break;
        }

        case I2C_CMD_READ:
            for (uint32_t b = 0; b < byte_num; ++b) {
                uint8_t data = vocat_i2c_dev_read(s->cur_addr, s->reg_ptr);
                s->reg_ptr++;
                if (!fifo8_is_full(&s->rx_fifo)) {
                    fifo8_push(&s->rx_fifo, data);
                }
            }
            if (fifo8_num_used(&s->rx_fifo) > 0) {
                s->regs[R_I2C_INT_RAW / 4] |= I2C_INT_RXFIFO_WM;
            }
            break;

        case I2C_CMD_STOP:
            s->trans_active = false;
            s->reg_ptr_set = false;
            s->regs[R_I2C_INT_RAW / 4] |= I2C_INT_TRANS_COMPLETE;
            stop = true;
            break;

        case I2C_CMD_END:
            s->regs[R_I2C_INT_RAW / 4] |= I2C_INT_END_DETECT;
            stop = true;
            break;

        default:
            stop = true;
            break;
        }

        s->regs[(R_I2C_COMD0 / 4) + i] = cmd | (1U << 31);
    }

    if (fifo8_is_empty(&s->tx_fifo)) {
        s->regs[R_I2C_INT_RAW / 4] |= I2C_INT_TXFIFO_WM;
    }

    i2c_update_irq(s);
}

static uint64_t i2c_read(void *opaque, hwaddr addr, unsigned int size)
{
    ESP32S3I2CState *s = ESP32S3_I2C(opaque);
    if (addr >= sizeof(s->regs)) {
        return 0;
    }

    switch (addr) {
    case R_I2C_SR: {
        uint32_t sr = 0;
        sr |= ((uint32_t)fifo8_num_used(&s->rx_fifo) & 0x3FU) << 8;
        sr |= ((uint32_t)fifo8_num_used(&s->tx_fifo) & 0x3FU) << 18;
        return sr;
    }
    case R_I2C_DATA:
        if (!fifo8_is_empty(&s->rx_fifo)) {
            return fifo8_pop(&s->rx_fifo);
        }
        return 0;
    case R_I2C_INT_STATUS:
        return s->regs[R_I2C_INT_RAW / 4] & s->regs[R_I2C_INT_ENA / 4];
    default:
        return s->regs[addr / 4];
    }
}

static void i2c_write(void *opaque, hwaddr addr, uint64_t value, unsigned int size)
{
    ESP32S3I2CState *s = ESP32S3_I2C(opaque);
    if (addr >= sizeof(s->regs)) {
        return;
    }
    uint32_t val = (uint32_t)value;

    switch (addr) {
    case R_I2C_CTR:
        /* CONF_UPGATE & TRANS_START are self-clearing */
        s->regs[R_I2C_CTR / 4] = val & ~(I2C_CTR_TRANS_START | I2C_CTR_CONF_UPGATE);
        if (val & I2C_CTR_TRANS_START) {
            i2c_run_commands(s);
        }
        break;
    case R_I2C_FIFO_CONF:
        s->regs[R_I2C_FIFO_CONF / 4] = val;
        if (val & I2C_FIFO_RX_RST) {
            fifo8_reset(&s->rx_fifo);
        }
        if (val & I2C_FIFO_TX_RST) {
            fifo8_reset(&s->tx_fifo);
        }
        break;
    case R_I2C_DATA:
        if (!fifo8_is_full(&s->tx_fifo)) {
            fifo8_push(&s->tx_fifo, (uint8_t)(val & 0xFFU));
        }
        break;
    case R_I2C_INT_CLR:
        s->regs[R_I2C_INT_RAW / 4] &= ~val;
        i2c_update_irq(s);
        break;
    case R_I2C_INT_ENA:
        s->regs[R_I2C_INT_ENA / 4] = val;
        i2c_update_irq(s);
        break;
    default:
        s->regs[addr / 4] = val;
        break;
    }
}

static const MemoryRegionOps i2c_ops = {
    .read = i2c_read,
    .write = i2c_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void i2c_reset_hold(Object *obj, ResetType type)
{
    ESP32S3I2CState *s = ESP32S3_I2C(obj);
    memset(s->regs, 0, sizeof(s->regs));
    fifo8_reset(&s->tx_fifo);
    fifo8_reset(&s->rx_fifo);
    s->trans_active = false;
    s->cur_addr = 0;
    s->cur_is_read = false;
    s->reg_ptr_set = false;
    s->reg_ptr = 0;
}

static void i2c_init(Object *obj)
{
    ESP32S3I2CState *s = ESP32S3_I2C(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &i2c_ops, s, TYPE_ESP32S3_I2C, 0x1000);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);

    fifo8_create(&s->tx_fifo, 64);
    fifo8_create(&s->rx_fifo, 64);
}

static void i2c_class_init(ObjectClass *klass, void *data)
{
    ResettableClass *rc = RESETTABLE_CLASS(klass);
    rc->phases.hold = i2c_reset_hold;
}

static const TypeInfo i2c_info = {
    .name = TYPE_ESP32S3_I2C,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(ESP32S3I2CState),
    .instance_init = i2c_init,
    .class_init = i2c_class_init,
};

static void i2c_register_types(void)
{
    type_register_static(&i2c_info);
}

type_init(i2c_register_types)
