// Copyright (c) 2014-2016 Sungeun K. Jeon for Gnea Research LLC
// Copyright (c) 2018 -	Bart Dring
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#ifndef UNIT_TEST

#    include "Main.h"
#    include "Machine/MachineConfig.h"

#    include "Config.h"
#    include "Report.h"
#    include "Settings.h"
#    include "SettingsDefinitions.h"
#    include "Limits.h"
#    include "Protocol.h"
#    include "System.h"
#    include "UartChannel.h"
#    include "MotionControl.h"
#    include "Platform.h"
#    include "StartupLog.h"
#    include "RingLog.h"  // RingLog::saveCrash() after the localfs mount
#    include "SandApi.h"  // SandApi::checkSd() boot probe
#    include "Module.h"

#    include <cstdio>  // stdout lock priming in setup()
#    include "HeapReserve.h"

#    include "Driver/localfs.h"
#    include "esp32-hal.h"     // disableCore0WDT
#    include <esp_task_wdt.h>  // esp_task_wdt_init: hang -> panic -> coredump + reboot

#    include "src/ToolChangers/atc.h"

extern void make_user_commands();
extern "C" void dw_prime_eh_globals(void);

void setup() {
    disableCore0WDT();
    // Task WDT: 120s, panic=true.  The poller and protocol tasks subscribe
    // (Protocol.cpp); a wedged task then panics -> coredump partition captures
    // the backtrace -> reboot -> last_reset:"task_wdt", instead of the table
    // sitting dead until someone pulls power (18h of that, once).  120s is
    // far above any legitimate stall (homing feeds via protocol_exec_rt_system).
    esp_task_wdt_init(120, true);
    // Create the console's stdio locks now, while the heap is full.  newlib and
    // the UART VFS make them lazily on the first stdout write, and nothing here
    // writes to stdout until IDF logs an error -- typically an allocation
    // failure.  At zero heap that write's mutex allocation fails too and
    // lock_init_generic() answers with abort(): a survivable OOM became a panic
    // reboot into Test Drive (_udp_recv -> esp_log_write -> uart_write ->
    // lock_init_generic -> abort).
    fputs("\n", stdout);
    fflush(stdout);
    dw_prime_eh_globals();  // loopTask's C++ exception state (FluidNC/esp32/eh_pool.c)
    dw_heap_reserve_init();  // 4 KB freed on the first failed allocation (FluidNC/esp32/heap_reserve.c)
    try {
        timing_init();
        uartInit();  // Setup serial port

        StartupLog::init();

        // Setup input polling loop after loading the configuration,
        // because the polling may depend on the config
        allChannels.init();

        // WebUI::WiFiConfig::reset();

        protocol_init();

        // Load settings from non-volatile storage
        settings_init();  // requires config

        // "Dune Weaver Firmware <ver>" — the web installer parses this banner
        // for version/variant detection (it also still accepts the old
        // "FluidNC <ver>" form printed by boards on <= v0.1.4).
        log_info("Dune Weaver Firmware " << git_info << " " << git_url);
        log_info("Compiled with ESP32 SDK:" << esp_get_idf_version());

        if (localfs_mount()) {
            log_error("Cannot mount a local filesystem");
        } else {
            log_info("Local filesystem type is " << localfsName);
            RingLog::saveCrash();  // pre-crash log -> crash-0.log, before any motion
        }

        config->load();

        make_user_commands();

        log_info("Machine " << config->_name);
        log_info("Board " << config->_board);

        // The initialization order reflects dependencies between the subsystems
        for (size_t i = 1; i < MAX_N_UARTS; i++) {
            if (config->_uarts[i]) {
                config->_uarts[i]->begin();
            }
        }
        for (size_t i = 1; i < MAX_N_UARTS; i++) {
            if (config->_uart_channels[i]) {
                config->_uart_channels[i]->init();
            }
        }

        if (config->_i2so) {
            config->_i2so->init();
        }
        if (config->_spi) {
            config->_spi->init();

            if (config->_sdCard != nullptr) {
                config->_sdCard->init();
                // Readability probe: verdict goes to the startup log (hence
                // /sand_bootlog) and is cached for /sand_status "sd_ok".
                SandApi::checkSd();
            }
        }
        for (size_t i = 0; i < MAX_N_I2C; i++) {
            if (config->_i2c[i]) {
                config->_i2c[i]->init();
            }
        }

        Stepping::init();  // Configure stepper interrupt timers

        plan_init();

        config->_userOutputs->init();

        config->_userInputs->init();

        Axes::init();

        config->_control->init();

        config->_kinematics->init();

        limits_init();

        // Initialize system state.
        for (auto const& module : Modules()) {
            module->init();
        }
        for (auto const& module : ConfigurableModules()) {
            module->init();
        }

        auto atcs = ATCs::ATCFactory::objects();
        for (auto const& atc : atcs) {
            atc->init();
        }

        if (!state_is(State::ConfigAlarm)) {
            auto spindles = Spindles::SpindleFactory::objects();
            for (auto const& spindle : spindles) {
                spindle->init();
            }
            bool stopped_spindle, new_spindle; 
            Spindles::Spindle::switchSpindle(0, spindles, spindle, stopped_spindle, new_spindle);

            config->_coolant->init();
            config->_probe->init();
        }

    } catch (const AssertionFailed& ex) {
        // This means something is terribly broken:
        log_config_error("Critical error in main_init: " << ex.what());
    }

    allChannels.ready();
    allChannels.deregistration(&startupLog);
    protocol_send_event(&startEvent);
}

void loop() {
    vTaskPrioritySet(NULL, 2);
    static int tries = 0;
    try {
        // Start the main loop. Processes program inputs and executes them.
        // This can exit on a system abort condition, in which case run_once()
        // is re-executed by an enclosing loop.  It can also exit via a
        // throw that is caught and handled below.
        protocol_main_loop();
    } catch (const AssertionFailed& ex) {
        // If an assertion fails, we display a message and restart.
        // This could result in repeated restarts if the assertion
        // happens before waiting for input, but that is unlikely
        // because the code in reset_variables() and the code
        // that precedes the input loop has few configuration
        // dependencies.  The safest approach would be to set
        // a "reconfiguration" flag and redo the configuration
        // step, but that would require combining main_init()
        // and run_once into a single control flow, and it would
        // require careful teardown of the existing configuration
        // to avoid memory leaks. It is probably worth doing eventually.
        log_config_error("Critical error in run_once: " << ex.msg);
        log_error("Stacktrace: " << ex.stackTrace);
    } catch (const std::bad_alloc&) {
        // Zero heap mid-loop (throwable thanks to FluidNC/esp32/eh_pool.c).
        // Restart the loop like an assertion instead of terminate -> panic ->
        // Test Drive; no logging here, the heap may still be empty.
    }
    // sys.abort is a user-initiated exit via ^x so we don't limit the number of occurrences
    if (!sys.abort && ++tries > 1) {
        log_info("Stalling due to too many failures");
        while (1) {}
    }
}

void WEAK_LINK machine_init() {}

#    if 0
int main() {
    setup();  // setup()
    while (1) {   // loop()
        loop();
    }
    return 0;
}
#    endif

#endif
