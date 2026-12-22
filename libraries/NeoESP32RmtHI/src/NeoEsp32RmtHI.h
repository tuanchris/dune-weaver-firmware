/*-------------------------------------------------------------------------
NeoPixel driver for ESP32 RMTs using High-priority Interrupt

(NB. This cannot be mixed with the non-HI driver.)

Written by Will M. Miles.

I invest time and resources providing this open source code,
please support me by donating (see https://github.com/Makuna/NeoPixelBus)

-------------------------------------------------------------------------
This file is part of the Makuna/NeoPixelBus library.

NeoPixelBus is free software: you can redistribute it and/or modify
it under the terms of the GNU Lesser General Public License as
published by the Free Software Foundation, either version 3 of
the License, or (at your option) any later version.

NeoPixelBus is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU Lesser General Public License for more details.

You should have received a copy of the GNU Lesser General Public
License along with NeoPixel.  If not, see
<http://www.gnu.org/licenses/>.
-------------------------------------------------------------------------*/

// DW fork: the driver API from WLED's lib/NeoESP32RmtHI/include/
// NeoEsp32RmtHIMethod.h, without the NeoPixelBus method templates (and so
// without NeoPixelBus).  See ../README.md.

#pragma once

#include <driver/rmt.h>
#include <esp_err.h>
#include <freertos/FreeRTOS.h>

namespace NeoEsp32RmtHiMethodDriver {
    // Install the driver for a specific channel, specifying timing properties
    esp_err_t Install(rmt_channel_t channel, uint32_t rmtBit0, uint32_t rmtBit1, uint32_t resetDuration);

    // Remove the driver on a specific channel
    esp_err_t Uninstall(rmt_channel_t channel);

    // Write a buffer of data to a specific channel.
    // Buffer reference is held until write completes.
    esp_err_t Write(rmt_channel_t channel, const uint8_t *src, size_t src_size);

    // Wait until transaction is complete.
    esp_err_t WaitForTxDone(rmt_channel_t channel, TickType_t wait_time);
};
