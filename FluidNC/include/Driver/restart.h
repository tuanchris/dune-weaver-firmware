// true when config.yaml must be skipped: the SECOND panic reset in a row
// (see FluidNC/esp32/restart.cpp).  A single panic boots the real config.
bool restart_was_panic();
// true on the first panic boot of a streak (config loads normally).
bool restart_was_single_panic();
// Call regularly: after 10 healthy minutes the panic streak is cleared.
void restart_note_uptime();
void restart();
// esp_reset_reason() as a short name ("panic", "task_wdt", "power_on", ...).
const char* restart_reason_name();
