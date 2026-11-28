// Copyright (c) 2026 Dune Weaver
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.
// Last-ditch heap headroom + emergency window: see FluidNC/esp32/heap_reserve.c.
#pragma once
#include <stdint.h>

extern "C" {
void     dw_heap_reserve_init(void);
int      dw_heap_emergency(void);
uint32_t dw_heap_reserve_rearm(void);
uint32_t dw_heap_alloc_failures(void);
}
