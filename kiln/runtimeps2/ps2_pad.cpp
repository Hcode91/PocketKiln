// PocketKiln PS2 runtime - the pads' state (set by the host)
// SPDX-License-Identifier: MIT
#include "ee_internal.h"
namespace ps2 {
uint16_t g_pad_buttons = 0xFFFF;
uint8_t g_pad_axes[4] = {0x80, 0x80, 0x80, 0x80};
}
