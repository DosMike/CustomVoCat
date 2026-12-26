#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VOCAT_QR_SIZE 25 /* Version 2-L: 25x25 modules, up to 32 bytes payload */

/**
 * Encode an ASCII/UTF-8 string (up to 32 bytes, e.g. "http://192.168.1.42/")
 * into a 25x25 QR Version 2-L matrix.
 * out_modules must point to a 25*25 byte buffer (1 = dark, 0 = light).
 * Returns true on success.
 */
bool vocat_qr_encode_v2(const char *text, uint8_t out_modules[VOCAT_QR_SIZE * VOCAT_QR_SIZE]);

#ifdef __cplusplus
}
#endif
