/* SPDX-License-Identifier: MIT */
/* exif.h: a minimal Exif block for the camera's photos (the APP1 payload for jpg_begin): make and model,
 * date and time, exposure time, ISO, flash, pixel size, sRGB. Little-endian TIFF. */
#ifndef E72_CAM_EXIF_H
#define E72_CAM_EXIF_H
#include <stdint.h>
#include <time.h>

/* flash: the Exif Flash value (bit 0 fired, bits 3-4 the mode, 0x20 no flash); returns the payload length (0 if
 * cap is too small) */
int exif_build(uint8_t *buf, int cap, int w, int h, const struct tm *t, double exposure_s, int iso, int flash);

#endif
