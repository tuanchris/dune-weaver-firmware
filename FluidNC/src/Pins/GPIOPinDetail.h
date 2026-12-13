// Copyright (c) 2021 -  Stefan de Bruijn
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#pragma once

#include <sdkconfig.h>  // CONFIG_IDF_TARGET_*

#include "PinDetail.h"
#include "Driver/PwmPin.h"

namespace Pins {
    class GPIOPinDetail : public PinDetail {
        PinCapabilities _capabilities;
        PinAttributes   _attributes;

        static PinCapabilities GetDefaultCapabilities(pinnum_t index);

        static std::vector<bool> _claimed;

        bool _lastWrittenValue = false;

        static void gpioAction(int, void*, int);
        PwmPin*     _pwm;

    public:
#ifdef CONFIG_IDF_TARGET_ESP32S3
        static const int nGPIOPins = 49;  // GPIO0..GPIO48
#else
        static const int nGPIOPins = 40;  // GPIO0..GPIO39
#endif

        GPIOPinDetail(pinnum_t index, PinOptionsParser options);

        // DW fork: a native output GPIO that nothing in the config has claimed
        // (what $LED/Pin may move the strip to).
        static bool freeOutput(pinnum_t index);

        PinCapabilities capabilities() const override;

        // I/O:
        void          write(int high) override;
        int IRAM_ATTR read() override;
        void          setAttr(PinAttributes value, uint32_t frequency) override;
        PinAttributes getAttr() const override;

        void     setDuty(uint32_t duty) override;
        uint32_t maxDuty() override { return _pwm->period(); };

        bool canStep() override { return true; }

        void registerEvent(EventPin* obj) override;

        std::string toString() override;

        ~GPIOPinDetail() override { _claimed[_index] = false; }
    };

}
