/*
 * ESP32-S3 I2S Controller + GDMA Circular Ring Audio Streaming
 * (Speaker TX -> VoCat SHM, Host Mic -> RX GDMA)
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "sysemu/dma.h"
#include "hw/audio/esp32s3_i2s.h"
#include "hw/misc/vocat_bridge.h"

/* ESP32-S3 I2S Register Offsets (from ESP-IDF v5.5 i2s_reg.h) */
#define R_I2S_INT_RAW       0x0C
#define R_I2S_INT_ST        0x10
#define R_I2S_INT_ENA       0x14
#define R_I2S_INT_CLR       0x18
#define R_I2S_RX_CONF       0x20
#define R_I2S_TX_CONF       0x24
#define R_I2S_RX_CONF1      0x28
#define R_I2S_TX_CONF1      0x2C
#define R_I2S_RX_CLKM_CONF  0x30
#define R_I2S_TX_CLKM_CONF  0x34
#define R_I2S_RX_CLKM_DIV   0x38
#define R_I2S_TX_CLKM_DIV   0x3C
#define R_I2S_RX_TDM_CTRL   0x50
#define R_I2S_TX_TDM_CTRL   0x54
#define R_I2S_RXEOF_NUM     0x64
#define R_I2S_STATE         0x6C

#define I2S_CONF_RESET      (1U << 0)
#define I2S_CONF_START      (1U << 2)
#define I2S_CONF_MONO       (1U << 5)
#define I2S_CONF_UPDATE     (1U << 8)
#define I2S_STATE_TX_IDLE   (1U << 0)

/* GDMA interrupt bits matching esp_gdma.h / esp32s3_gdma.h */
#define GDMA_IN_DONE_BIT     (1U << 0)
#define GDMA_IN_SUC_EOF_BIT  (1U << 1)
#define GDMA_OUT_DONE_BIT    (1U << 0)
#define GDMA_OUT_EOF_BIT     (1U << 1)
#define GDMA_OUT_TOT_EOF_BIT (1U << 3)

typedef struct {
    union {
        struct {
            uint32_t size    : 12;
            uint32_t length  : 12;
            uint32_t rsvd24  : 4;
            uint32_t err_eof : 1;
            uint32_t rsvd29  : 1;
            uint32_t suc_eof : 1;
            uint32_t owner   : 1;
        };
        uint32_t val;
    } cfg;
    uint32_t buf_addr;
    uint32_t next_addr;
} i2s_gdma_desc_t;

static void gdma_raise_irq(DmaIntState *ist, uint32_t mask)
{
    ist->raw |= mask;
    uint32_t prev = ist->st;
    ist->st = ist->raw & ist->ena;
    if (prev != ist->st) {
        qemu_set_irq(ist->irq, ist->st ? 1 : 0);
    }
}

static bool i2s_find_gdma_chan(ESP32S3I2SState *s, int dir, uint32_t *out_chan)
{
    if (!s->gdma) {
        return false;
    }
    GdmaPeripheral periph = (s->port_num == 0) ? GDMA_I2S0 : GDMA_I2S1;
    const ESPGdmaClass *cls = ESP_GDMA_GET_CLASS(s->gdma);
    uint32_t sel = cls->periph_sel ? cls->periph_sel(periph) : (uint32_t)periph;

    for (uint32_t i = 0; i < cls->m_channel_count; ++i) {
        DmaConfigState *st = &s->gdma->ch_conf[dir][i];
        uint32_t peri = FIELD_EX32(st->peripheral, GDMA_PERI_SEL, PERI_SEL);
        if (peri == sel) {
            *out_chan = i;
            return true;
        }
    }
    return false;
}

static uint32_t i2s_estimate_sample_rate(ESP32S3I2SState *s, bool is_tx)
{
    uint32_t conf  = s->regs[(is_tx ? R_I2S_TX_CONF : R_I2S_RX_CONF) / 4];
    uint32_t clkm  = s->regs[(is_tx ? R_I2S_TX_CLKM_CONF : R_I2S_RX_CLKM_CONF) / 4];
    uint32_t divc  = s->regs[(is_tx ? R_I2S_TX_CLKM_DIV : R_I2S_RX_CLKM_DIV) / 4];
    uint32_t conf1 = s->regs[(is_tx ? R_I2S_TX_CONF1 : R_I2S_RX_CONF1) / 4];
    uint32_t tdm   = s->regs[(is_tx ? R_I2S_TX_TDM_CTRL : R_I2S_RX_TDM_CTRL) / 4];

    uint32_t clk_sel = (clkm >> 27) & 0x3U;
    uint32_t div_num = clkm & 0xFFU;
    if (div_num == 0) div_num = 2;

    /* Fractional MCLK divider (ESP32-S3 TRM: N + b/a) */
    uint32_t z   = divc & 0x1FFU;
    uint32_t y   = (divc >> 9) & 0x1FFU;
    uint32_t x   = (divc >> 18) & 0x1FFU;
    uint32_t yn1 = (divc >> 27) & 0x1U;
    double frac = 0.0;
    if (x > 0 && (x * z + y) > 0) {
        double ratio = (double)z / (double)(x * z + y);
        frac = yn1 ? (1.0 - ratio) : ratio;
    }
    double mclk_div = (double)div_num + frac;

    uint32_t bck_div = ((conf1 >> 7) & 0x3FU) + 1U;
    uint32_t slot_bits = ((conf1 >> 24) & 0x1FU) + 1U;
    if (slot_bits < 8) {
        slot_bits = ((conf1 >> 13) & 0x1FU) + 1U;
    }
    uint32_t tot_slots = ((tdm >> 16) & 0xFU) + 1U;
    if (tot_slots < 1 || tot_slots > 4) tot_slots = 2;

    /* clk_sel: 2 = PLL_160M, 1 = XTAL_40M, 3 = PLL_240M */
    double src_hz = 160000000.0;
    if (clk_sel == 1) src_hz = 40000000.0;
    else if (clk_sel == 3) src_hz = 240000000.0;

    double denom = mclk_div * (double)bck_div * (double)slot_bits * (double)tot_slots;
    uint32_t rate = (denom > 0.0) ? (uint32_t)(src_hz / denom + 0.5) : 48000U;

    /* Snap to nearest standard audio sample rate */
    static const uint32_t std_rates[] = { 8000, 11025, 16000, 22050, 24000, 32000, 44100, 48000 };
    uint32_t best = 48000;
    uint32_t best_diff = UINT32_MAX;
    for (size_t i = 0; i < ARRAY_SIZE(std_rates); ++i) {
        uint32_t d = (rate > std_rates[i]) ? (rate - std_rates[i]) : (std_rates[i] - rate);
        if (d < best_diff) {
            best_diff = d;
            best = std_rates[i];
        }
    }

    /* Logical DMA channel count: check TX_MONO/RX_MONO bit OR active TDM slot mask (bits 0..15) */
    uint32_t active_slots = __builtin_popcount(tdm & 0xFFFFU);
    if ((conf & I2S_CONF_MONO) || active_slots == 1U) {
        s->channels = 1U;
    } else {
        s->channels = 2U;
    }
    return best;
}

static uint32_t gdma_link_full_addr(ESPGdmaState *gdma, uint32_t link_reg)
{
    uint32_t base = (ESP_GDMA_GET_CLASS(gdma)->ram_addr >> 20) << 20;
    return base | (link_reg & 0xFFFFFU);
}

static void i2s_tx_timer_cb(void *opaque)
{
    ESP32S3I2SState *s = ESP32S3_I2S(opaque);
    if (!s->tx_running || !s->gdma) {
        return;
    }

    uint32_t chan = 0;
    if (!i2s_find_gdma_chan(s, ESP_GDMA_OUT_IDX, &chan)) {
        timer_mod(s->tx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 10 * SCALE_MS);
        return;
    }

    DmaConfigState *st = &s->gdma->ch_conf[ESP_GDMA_OUT_IDX][chan];
    if (s->tx_desc_addr == 0) {
        s->tx_desc_addr = gdma_link_full_addr(s->gdma, st->link);
    }

    i2s_gdma_desc_t desc;
    if (dma_memory_read(&s->gdma->dma_as, s->tx_desc_addr, &desc, sizeof(desc),
                        MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
        timer_mod(s->tx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 10 * SCALE_MS);
        return;
    }

    uint32_t len = desc.cfg.length;
    if (len > 4096) len = 4096;
    if (len > 0 && desc.buf_addr != 0) {
        uint8_t buf[4096];
        if (dma_memory_read(&s->gdma->dma_as, desc.buf_addr, buf, len,
                            MEMTXATTRS_UNSPECIFIED) == MEMTX_OK) {
            vocat_bridge_speaker_push((const int16_t *)buf, len / sizeof(int16_t));
        }
    }

    uint32_t cur_desc = s->tx_desc_addr;
    st->suc_eof_desc_addr = cur_desc;
    st->desc_addr = desc.next_addr;
    s->tx_desc_addr = desc.next_addr;

    gdma_raise_irq(&st->int_state, GDMA_OUT_DONE_BIT | GDMA_OUT_EOF_BIT | GDMA_OUT_TOT_EOF_BIT);

    /* Schedule next descriptor tick at real-time audio duration */
    uint32_t bytes_per_sec = s->sample_rate * s->channels * 2U;
    uint64_t period_ns = (bytes_per_sec && len > 0)
        ? ((uint64_t)len * 1000000000ULL) / bytes_per_sec
        : 10ULL * SCALE_MS;
    if (period_ns < 2ULL * SCALE_MS) period_ns = 2ULL * SCALE_MS;
    if (period_ns > 50ULL * SCALE_MS) period_ns = 50ULL * SCALE_MS;

    timer_mod(s->tx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + period_ns);
}

static void i2s_rx_timer_cb(void *opaque)
{
    ESP32S3I2SState *s = ESP32S3_I2S(opaque);
    if (!s->rx_running || !s->gdma) {
        return;
    }

    uint32_t chan = 0;
    if (!i2s_find_gdma_chan(s, ESP_GDMA_IN_IDX, &chan)) {
        timer_mod(s->rx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 10 * SCALE_MS);
        return;
    }

    DmaConfigState *st = &s->gdma->ch_conf[ESP_GDMA_IN_IDX][chan];
    if (s->rx_desc_addr == 0) {
        s->rx_desc_addr = gdma_link_full_addr(s->gdma, st->link);
    }

    i2s_gdma_desc_t desc;
    if (dma_memory_read(&s->gdma->dma_as, s->rx_desc_addr, &desc, sizeof(desc),
                        MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
        timer_mod(s->rx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 10 * SCALE_MS);
        return;
    }

    uint32_t raw_eof = s->regs[R_I2S_RXEOF_NUM / 4] & 0xFFFU;
    uint32_t len = desc.cfg.size;
    if (raw_eof > 0) {
        uint32_t eof_bytes = (raw_eof + 1U) * 4U;
        if (eof_bytes < len) {
            len = eof_bytes;
        }
    }
    if (len > 4096) len = 4096;

    if (len > 0 && desc.buf_addr != 0) {
        int16_t buf[2048];
        size_t need = len / sizeof(int16_t);
        size_t got = vocat_bridge_mic_pop(buf, need);
        if (got < need) {
            memset(buf + got, 0, (need - got) * sizeof(int16_t));
        }
        dma_memory_write(&s->gdma->dma_as, desc.buf_addr, buf, len, MEMTXATTRS_UNSPECIFIED);
    }

    desc.cfg.length = len;
    desc.cfg.suc_eof = 1;
    desc.cfg.owner = 0;
    dma_memory_write(&s->gdma->dma_as, s->rx_desc_addr, &desc, sizeof(desc), MEMTXATTRS_UNSPECIFIED);

    uint32_t cur_desc = s->rx_desc_addr;
    st->suc_eof_desc_addr = cur_desc;
    st->desc_addr = desc.next_addr;
    s->rx_desc_addr = desc.next_addr;

    gdma_raise_irq(&st->int_state, GDMA_IN_DONE_BIT | GDMA_IN_SUC_EOF_BIT);

    uint32_t bytes_per_sec = s->sample_rate * s->channels * 2U;
    uint64_t period_ns = (bytes_per_sec && len > 0)
        ? ((uint64_t)len * 1000000000ULL) / bytes_per_sec
        : 10ULL * SCALE_MS;
    if (period_ns < 2ULL * SCALE_MS) period_ns = 2ULL * SCALE_MS;
    if (period_ns > 50ULL * SCALE_MS) period_ns = 50ULL * SCALE_MS;

    timer_mod(s->rx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + period_ns);
}

static uint64_t i2s_read(void *opaque, hwaddr addr, unsigned int size)
{
    ESP32S3I2SState *s = ESP32S3_I2S(opaque);
    if (addr >= sizeof(s->regs)) {
        return 0;
    }
    if (addr == R_I2S_STATE) {
        return s->tx_running ? 0U : I2S_STATE_TX_IDLE;
    }
    if (addr == R_I2S_INT_ST) {
        return s->regs[R_I2S_INT_RAW / 4] & s->regs[R_I2S_INT_ENA / 4];
    }
    return s->regs[addr / 4];
}

static void i2s_write(void *opaque, hwaddr addr, uint64_t value, unsigned int size)
{
    ESP32S3I2SState *s = ESP32S3_I2S(opaque);
    if (addr >= sizeof(s->regs)) {
        return;
    }
    uint32_t val = (uint32_t)value;

    switch (addr) {
    case R_I2S_TX_CONF:
        s->regs[R_I2S_TX_CONF / 4] = val & ~(I2S_CONF_UPDATE | I2S_CONF_RESET);
        if (val & I2S_CONF_RESET) {
            s->tx_desc_addr = 0;
        }
        if (val & I2S_CONF_START) {
            s->sample_rate = i2s_estimate_sample_rate(s, true);
            vocat_bridge_audio_set_format(s->sample_rate, s->channels);
            if (!s->tx_running) {
                s->tx_running = true;
                s->tx_desc_addr = 0;
                timer_mod(s->tx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 5 * SCALE_MS);
            }
        } else if (s->tx_running) {
            s->tx_running = false;
            timer_del(s->tx_timer);
        }
        break;

    case R_I2S_RX_CONF:
        s->regs[R_I2S_RX_CONF / 4] = val & ~(I2S_CONF_UPDATE | I2S_CONF_RESET);
        if (val & I2S_CONF_RESET) {
            s->rx_desc_addr = 0;
        }
        if (val & I2S_CONF_START) {
            s->sample_rate = i2s_estimate_sample_rate(s, false);
            vocat_bridge_audio_set_format(s->sample_rate, s->channels);
            if (!s->rx_running) {
                s->rx_running = true;
                s->rx_desc_addr = 0;
                timer_mod(s->rx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 5 * SCALE_MS);
            }
        } else if (s->rx_running) {
            s->rx_running = false;
            timer_del(s->rx_timer);
        }
        break;

    case R_I2S_INT_CLR:
        s->regs[R_I2S_INT_RAW / 4] &= ~val;
        break;

    default:
        s->regs[addr / 4] = val;
        break;
    }
}

static const MemoryRegionOps i2s_ops = {
    .read = i2s_read,
    .write = i2s_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void i2s_reset_hold(Object *obj, ResetType type)
{
    ESP32S3I2SState *s = ESP32S3_I2S(obj);
    memset(s->regs, 0, sizeof(s->regs));
    s->tx_running = false;
    s->rx_running = false;
    s->tx_desc_addr = 0;
    s->rx_desc_addr = 0;
    s->sample_rate = 48000;
    s->channels = 2;
    if (s->tx_timer) timer_del(s->tx_timer);
    if (s->rx_timer) timer_del(s->rx_timer);
}

static void i2s_realize(DeviceState *dev, Error **errp)
{
    ESP32S3I2SState *s = ESP32S3_I2S(dev);
    s->tx_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, i2s_tx_timer_cb, s);
    s->rx_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, i2s_rx_timer_cb, s);
}

static void i2s_init(Object *obj)
{
    ESP32S3I2SState *s = ESP32S3_I2S(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &i2s_ops, s, TYPE_ESP32S3_I2S, 0x1000);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);
}

static void i2s_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);
    dc->realize = i2s_realize;
    rc->phases.hold = i2s_reset_hold;
}

static const TypeInfo i2s_info = {
    .name = TYPE_ESP32S3_I2S,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(ESP32S3I2SState),
    .instance_init = i2s_init,
    .class_init = i2s_class_init,
};

static void i2s_register_types(void)
{
    type_register_static(&i2s_info);
}

type_init(i2s_register_types)
