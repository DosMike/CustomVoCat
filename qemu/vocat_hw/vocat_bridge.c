#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "hw/misc/vocat_bridge.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static vocat_shm_t *s_shm = NULL;

vocat_shm_t *vocat_bridge_get(void)
{
    if (s_shm != NULL) {
        return s_shm;
    }

    const char *path = getenv("VOCAT_SHM_PATH");
    if (!path || !path[0]) {
        path = VOCAT_SHM_DEFAULT_PATH;
    }

    int fd = open(path, O_RDWR | O_CREAT, 0666);
    if (fd < 0) {
        warn_report("[vocat_bridge] Failed to open SHM '%s': %s (using local RAM fallback)",
                    path, strerror(errno));
        s_shm = g_new0(vocat_shm_t, 1);
    } else {
        if (ftruncate(fd, (off_t)sizeof(vocat_shm_t)) != 0) {
            warn_report("[vocat_bridge] ftruncate failed on '%s': %s", path, strerror(errno));
        }
        void *mem = mmap(NULL, sizeof(vocat_shm_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        close(fd);
        if (mem == MAP_FAILED) {
            warn_report("[vocat_bridge] mmap failed: %s (using local RAM fallback)", strerror(errno));
            s_shm = g_new0(vocat_shm_t, 1);
        } else {
            s_shm = (vocat_shm_t *)mem;
        }
    }

    /* Initialize header if freshly created or incompatible */
    if (s_shm->magic != VOCAT_SHM_MAGIC || s_shm->version != VOCAT_SHM_VERSION) {
        memset(s_shm, 0, sizeof(vocat_shm_t));
        s_shm->magic = VOCAT_SHM_MAGIC;
        s_shm->version = VOCAT_SHM_VERSION;
        s_shm->disp_w = VOCAT_SHM_DISP_W;
        s_shm->disp_h = VOCAT_SHM_DISP_H;
        atomic_store(&s_shm->brightness, 100);
        atomic_store(&s_shm->speaker_vol, 75);
        atomic_store(&s_shm->audio_rate, 48000);
        atomic_store(&s_shm->audio_channels, 2);
    } else {
        /* Clear stale framebuffer and audio ringbuffers on fresh QEMU boot */
        memset(s_shm->fb, 0, sizeof(s_shm->fb));
        atomic_store(&s_shm->spk_head, 0);
        atomic_store(&s_shm->spk_tail, 0);
        atomic_store(&s_shm->mic_head, 0);
        atomic_store(&s_shm->mic_tail, 0);
        atomic_store(&s_shm->brightness, 100);
        atomic_fetch_add(&s_shm->frame_seq, 1);
    }

    return s_shm;
}

uint16_t *vocat_bridge_fb(void)
{
    return vocat_bridge_get()->fb;
}

void vocat_bridge_commit_frame(void)
{
    vocat_shm_t *shm = vocat_bridge_get();
    atomic_fetch_add_explicit(&shm->frame_seq, 1, memory_order_release);
}

void vocat_bridge_set_brightness(uint32_t percent)
{
    if (percent > 100) {
        percent = 100;
    }
    atomic_store_explicit(&vocat_bridge_get()->brightness, percent, memory_order_relaxed);
}

void vocat_bridge_set_led(bool on)
{
    atomic_store_explicit(&vocat_bridge_get()->led_green, on ? 1U : 0U, memory_order_relaxed);
}

bool vocat_bridge_get_touch(int *x, int *y)
{
    vocat_shm_t *shm = vocat_bridge_get();
    uint32_t pressed = atomic_load_explicit(&shm->touch_pressed, memory_order_acquire);
    int32_t tx = atomic_load_explicit(&shm->touch_x, memory_order_relaxed);
    int32_t ty = atomic_load_explicit(&shm->touch_y, memory_order_relaxed);
    if (tx < 0) tx = 0;
    if (tx >= (int32_t)VOCAT_SHM_DISP_W) tx = (int32_t)VOCAT_SHM_DISP_W - 1;
    if (ty < 0) ty = 0;
    if (ty >= (int32_t)VOCAT_SHM_DISP_H) ty = (int32_t)VOCAT_SHM_DISP_H - 1;
    if (x) *x = (int)tx;
    if (y) *y = (int)ty;
    return pressed != 0;
}

bool vocat_bridge_get_pad(int pad_idx)
{
    vocat_shm_t *shm = vocat_bridge_get();
    if (pad_idx == 0) {
        return atomic_load_explicit(&shm->pad1_pressed, memory_order_relaxed) != 0;
    }
    if (pad_idx == 1) {
        return atomic_load_explicit(&shm->pad2_pressed, memory_order_relaxed) != 0;
    }
    return false;
}

void vocat_bridge_audio_set_format(uint32_t rate, uint32_t channels)
{
    vocat_shm_t *shm = vocat_bridge_get();
    if (rate > 0) {
        atomic_store_explicit(&shm->audio_rate, rate, memory_order_relaxed);
    }
    if (channels == 1 || channels == 2) {
        atomic_store_explicit(&shm->audio_channels, channels, memory_order_relaxed);
    }
}

void vocat_bridge_audio_set_vol(uint32_t percent, bool muted)
{
    vocat_shm_t *shm = vocat_bridge_get();
    if (percent > 100) percent = 100;
    atomic_store_explicit(&shm->speaker_vol, percent, memory_order_relaxed);
    atomic_store_explicit(&shm->speaker_muted, muted ? 1U : 0U, memory_order_relaxed);
}

size_t vocat_bridge_speaker_push(const int16_t *samples, size_t count)
{
    vocat_shm_t *shm = vocat_bridge_get();
    uint32_t head = atomic_load_explicit(&shm->spk_head, memory_order_relaxed);
    uint32_t tail = atomic_load_explicit(&shm->spk_tail, memory_order_acquire);
    size_t free_space = (VOCAT_SHM_AUDIO_RB - 1U) - ((head - tail) & VOCAT_SHM_AUDIO_MASK);
    if (count > free_space) {
        count = free_space;
    }
    for (size_t i = 0; i < count; ++i) {
        shm->spk_rb[(head + i) & VOCAT_SHM_AUDIO_MASK] = samples[i];
    }
    atomic_store_explicit(&shm->spk_head, (head + (uint32_t)count) & VOCAT_SHM_AUDIO_MASK,
                          memory_order_release);
    return count;
}

size_t vocat_bridge_mic_pop(int16_t *samples, size_t max_count)
{
    vocat_shm_t *shm = vocat_bridge_get();
    uint32_t tail = atomic_load_explicit(&shm->mic_tail, memory_order_relaxed);
    uint32_t head = atomic_load_explicit(&shm->mic_head, memory_order_acquire);
    size_t avail = (head - tail) & VOCAT_SHM_AUDIO_MASK;
    if (max_count > avail) {
        max_count = avail;
    }
    for (size_t i = 0; i < max_count; ++i) {
        samples[i] = shm->mic_rb[(tail + i) & VOCAT_SHM_AUDIO_MASK];
    }
    atomic_store_explicit(&shm->mic_tail, (tail + (uint32_t)max_count) & VOCAT_SHM_AUDIO_MASK,
                          memory_order_release);
    return max_count;
}
