#include "Driver/restart.h"
#include "esp_system.h"
#include "esp_attr.h"
#include "esp_timer.h"

// esp_reset_reason() distinguishes crashes (panic/watchdog/brownout) from a
// normal power-up; this is the app's only reboot witness on a headless table.
const char* restart_reason_name() {
    switch (esp_reset_reason()) {
        case ESP_RST_POWERON:
            return "power_on";
        case ESP_RST_EXT:
            return "external";
        case ESP_RST_SW:
            return "software";
        case ESP_RST_PANIC:
            return "panic";
        case ESP_RST_INT_WDT:
            return "int_wdt";
        case ESP_RST_TASK_WDT:
            return "task_wdt";
        case ESP_RST_WDT:
            return "wdt";
        case ESP_RST_DEEPSLEEP:
            return "deepsleep";
        case ESP_RST_BROWNOUT:
            return "brownout";
        case ESP_RST_SDIO:
            return "sdio";
        default:
            return "unknown";
    }
}

void restart() {
    esp_restart();
    while (1) {}
}

// Upstream skipped config.yaml after ANY panic (crash-loop safety), which left
// a sand table in "Default (Test Drive)" -- app shows the 49 bundled G-code
// patterns, nothing plays -- until someone restarted it by hand.  A single
// panic now reboots into the real config; only a SECOND panic in a row (no
// healthy 10 minutes in between) falls back to Test Drive.  The streak lives
// in RTC memory, which survives a panic reset but not a power cycle.
static const uint32_t        kPanicMagic = 0x44575043;  // "DWPC"
static RTC_NOINIT_ATTR uint32_t s_panic_magic;
static RTC_NOINIT_ATTR uint32_t s_panic_streak;

bool restart_was_panic() {
    static int verdict = -1;  // evaluate once per boot
    if (verdict < 0) {
        if (esp_reset_reason() != ESP_RST_PANIC) {
            s_panic_streak = 0;
        } else {
            if (s_panic_magic != kPanicMagic) {
                s_panic_streak = 0;
            }
            ++s_panic_streak;
        }
        s_panic_magic = kPanicMagic;
        verdict       = s_panic_streak >= 2;
    }
    return verdict;
}

bool restart_was_single_panic() {
    return esp_reset_reason() == ESP_RST_PANIC && !restart_was_panic();
}

void restart_note_uptime() {
    static bool cleared = false;
    if (!cleared && esp_timer_get_time() > 10LL * 60 * 1000 * 1000) {
        s_panic_streak = 0;
        cleared        = true;
    }
}
