#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize the custom VoCat application. Called once after HAL init.
 */
void vocat_app_init(void);

/**
 * @brief Periodic application update (render frame, poll inputs, process audio).
 *        Called at ~30-60 Hz from the emulator UI loop or an ESP-IDF FreeRTOS task.
 */
void vocat_app_tick(void);

#ifdef __cplusplus
}
#endif
