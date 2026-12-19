# Newer ESP32 WiFi driver libraries

Espressif's closed WiFi libraries for the ESP32, newer than the ones in the
Arduino framework. `vtable_in_dram.py` puts `FluidNC/ld/<mcu>/<env>` first on the
linker path, so `env:sandtable` links these and no build setting names them.

- Source: `espressif/esp32-wifi-lib` commit
  `bf71ef7b29d94eef917388c5daa7bdd05ee6f9fc`, folder `esp32/` (Apache 2.0,
  `LICENSE`), unmodified. It is what ESP-IDF `release/v4.4` used at `b8477e02`
  (2024-05-28).
- Why: the framework carries the IDF v4.4.7 set. Field tables panic on a double
  free of a WiFi transmit buffer inside it (`ppTask` > `ppProcTxDone` >
  `esf_buf_recycle` > `free`). The later set fixes transmit-queue bugs. None of
  its notes names this crash, so treat it as a candidate fix until the field
  says otherwise.
- Why this commit and not IDF v4.4.8: `esp_wifi.h`, `esp_wifi_types.h` and
  `wifi_os_adapter.h` are identical to v4.4.7's up to here. v4.4.8 changes them,
  and the framework's prebuilt IDF code is compiled against the old ones.
- ESP32 only: on the S3 the same update also needs new ROM linker scripts.
- Keep the files as one set. Delete this folder to go back to the framework's.
