/*
 * Clean-room MIT block-level transcoders:
 *   BC1 RGB/RGBA (UNORM/sRGB) -> ETC2 R8G8B8 / ETC2 R8G8B8A1
 *   BC4 UNORM/SNORM           -> EAC R11 UNORM/SNORM
 *   BC5 UNORM/SNORM           -> EAC R11G11 UNORM/SNORM
 *
 * Copyright 2026 Amphora Contributors
 * SPDX-License-Identifier: MIT
 */

#ifndef WRAPPER_BCN_ETC2_H
#define WRAPPER_BCN_ETC2_H

#include <stdbool.h>
#include <stdint.h>
#include <vulkan/vulkan.h>

#include "wrapper_bcn_etc2_lut.h"

void
wrapper_bcn_transcode_bc1_to_etc2_block(const uint8_t bc[8], uint8_t out[8],
                                        bool punchthrough);

void
wrapper_bcn_transcode_bc4_to_eac_block(const uint8_t bc[8], uint8_t out[8],
                                       bool is_signed);

void
wrapper_bcn_transcode_bc5_to_eac_block(const uint8_t bc[16], uint8_t out[16],
                                       bool is_signed);

void
wrapper_bcn_transcode_etc2_rows(const uint8_t *src, uint8_t *dst,
                                int block_x, int block_x_src,
                                int by0, int by1, VkFormat format);

#endif
