// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU / SM8650P IRIS33 VPU hardware & firmware constants (verified against kirby dtb_6.dts & vpu33_4v.mbn).
#pragma once

#define PAD_IRIS_PATH "/private/var/ngpu/firmware/qcom/sm8650/tb321fu/vpu33_4v.mbn"
#define PAD_IRIS_FILE_BYTES 0x23b2c8u
#define PAD_IRIS_SHA256 { \
    0x66, 0x34, 0xe0, 0x73, 0x13, 0x0d, 0x44, 0x4d, 0xbd, 0xdb, 0x3f, 0x1e, 0x8b, 0x8f, 0xcc, 0x58, \
    0xb0, 0x01, 0xe1, 0xa5, 0x76, 0x95, 0xa4, 0x0d, 0x6f, 0x05, 0xc2, 0xc9, 0x91, 0x03, 0xa1, 0x14 \
}
#define PAD_IRIS_REGION_BASE 0x9bb00000u
#define PAD_IRIS_REGION_BYTES 0x00800000u
#define PAD_IRIS_VPU_BASE 0x0aa00000u
#define PAD_IRIS_VPU_BYTES 0x000f0000u
#define PAD_IRIS_CP_BASE 0x01000000u
#define PAD_IRIS_CP_BYTES 0x24800000u
#define PAD_IRIS_COMMAND_SID 0x1940u
#define PAD_IRIS_COMMAND_IOVA 0x25800000u
#define PAD_IRIS_COMMAND_BYTES 0xba800000u
#define PAD_IRIS_PIXEL_SID 0x1947u
#define PAD_IRIS_PIXEL_IOVA 0x00100000u
#define PAD_IRIS_PIXEL_BYTES 0xdff00000u
#define PAD_IRIS_CB_INTIDS { \
    129, 130, 131, 132, 133, 134, 135, 136, 137, 138, 139, 140, 141, 142, 143, 144, \
    145, 146, 147, 148, 149, 150, 213, 214, 215, 216, 217, 218, 219, 220, 221, 222, \
    223, 224, 347, 348, 349, 350, 351, 352, 353, 354, 355, 356, 357, 358, 359, 360, \
    361, 362, 363, 364, 365, 366, 367, 368, 369, 370, 371, 372, 373, 374, 375, 376, \
    377, 427, 428, 429, 430, 431, 432, 433, 434, 435, 436, 437, 438, 439, 440, 441, \
    450, 451, 444, 453, 738, 455, 456, 457, 721, 722, 723, 724, 725, 726, 727, 728 \
}
