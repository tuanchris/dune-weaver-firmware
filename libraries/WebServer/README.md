# WebServer (DW fork)

Vendored from `framework-arduinoespressif32@3.20017.241212` (arduino-esp32 v2.0.17)
`libraries/WebServer`, examples dropped. Lives here so it shadows the framework copy
via `lib_extra_dirs = libraries`.

Local changes (all tagged `DW fork:` in the sources):

- `WebServer.h`: `HTTP_MAX_DATA_WAIT` 5000 → 1000 ms, `HTTP_MAX_CLOSE_WAIT` 2000 →
  250 ms. The server handles one client at a time, so these waits are head-of-line
  blocking — under an aborted-request storm (e.g. a status poller racing an async
  WiFi scan) the 5 s waits serialize into minutes of outage.
- `WebServer.cpp`: ABORTED clients get `SO_LINGER {1,0}` (`_lingerAbort()` — close
  sends RST, no TIME_WAIT), so abort storms can't exhaust the lwIP PCB pool. Only on
  the no-request-completed paths (data-wait expiry, unparseable request, watchdog
  drain) — a served response keeps the orderly FIN close, because linger-0 close is
  `tcp_abort` and would discard response bytes still in the send buffer.
- `WebServer.{h,cpp}`: `lastHandledMillis()` + `hasPendingClient()` liveness
  accessors for the self-heal watchdog in `Web_Server::poll()`
  (`FluidNC/src/WebUI/WebServer.cpp`).
- `WebServer.{h,cpp}`: `setLowHeapGuard(floorBytes, exempt)` — when the largest
  free BLOCK (`ESP.getMaxAllocHeap()`, not total free) is under the floor,
  `_handleRequest()` answers **503 "busy: low memory"** before the route handler
  runs. A handler whose allocations fail mid-flight stalls the single-threaded
  server and the queued clients pin even more memory (observed as a total HTTP
  outage at ~7 KB free while pings still answered). Gauging on the largest block,
  not total free, is deliberate: a weak-link manifest storm sat at 11–14 KB free
  while the largest block collapsed to ~5.6 KB and the SD remount died with
  NO_MEM, all *above* the old total-free floor so nothing shed. The exempt
  callback keeps must-work routes live; registration (floor 12 KB since v0.2.10, exempting
  `/sand_status` + stop/pause/resume and a `/sand_patterns` conditional GET) is
  in `Web_Server::init()`.
- `WebServer.{h,cpp}`: `_currentClientWrite{,_P}()` check the write result and
  RST+stop the client on a short write (`_abortDeadClient()`). A client that
  stalls or vanishes mid-response (the app cancelling a preview download)
  otherwise costs a full `HTTP_MAX_SEND_WAIT` per REMAINING chunk of the
  response — a 50 KB chunked reply = minutes of poller blockage (observed as
  repeating 30 s HTTP deaf spells via the stall watchdog, and one 120 s
  task-WDT panic with the heap staircasing down as blocked clients piled up).
  RST mid-response is safe: the response is already broken.
- `WebServer.{h,cpp}`: `onRequestTrace(fn)` — optional per-request hook (uri)
  called at the top of `_handleRequest()`, before the low-heap guard. Used for
  heap-drain diagnosis from the FluidNC side; no-op unless registered.
- `WebServer.{h,cpp}`: `setHardHeapFloor(bytes)` — below the floor (again the
  largest free BLOCK, not total free), a newly accepted connection is RST-closed
  in `handleClient()` before its request is read. The 503 guard still costs an
  accept + parse (~2 KB of lwIP buffers per waiting client); when connection
  pileups have already cratered the heap (measured 3.3 KB free behind a multi-MB
  `/sd/` transfer), shedding at the socket is the only affordable answer.
  Registration (8 KB since v0.2.10) is in `Web_Server::init()`. Also RSTs during the 2 s
  emergency window after any failed allocation (`dw_heap_emergency()`).
- `Parsing.cpp`, `WebServer.{h,cpp}`: `setUploadGate(refuse)` — when `refuse(uri)`
  is true, a multipart request is answered **409 "busy: the table is running"**
  without reading its body (`_uploadRefused`). The body is read whole inside one
  `handleClient()` on the FluidNC poller task, which also feeds the running job its
  lines, so an upload mid-pattern stopped the ball until it ended. Refusing in the
  upload callback instead still drains the body. The unread body makes the close an
  RST, so a client still sending may see a reset rather than the 409. Registration
  (`/upload`, `/files` while `Web_Server::updateBlocked()`) is in `Web_Server::init()`.

- `WebServer.{h,cpp}`, `Parsing.cpp`: chunked responses are coalesced. Upstream
  wrote each `sendContent()` chunk as three writes (size line, data, CRLF), and
  with Nagle off (`setNoDelay(true)`) each became its own TCP segment pinning a
  pbuf and a WiFi TX buffer until ACKed. The 8 KB `/sand_log` left as ~25 segments
  and took DWMP from 14080 to 3164 bytes free in 17 ms (2026-11-28); `/sand_bootlog`
  wrote one chunk per character. Chunk data now collects in `_chunkBuf` (one MSS)
  and leaves as one write per full buffer; the terminator flushes it, and
  `_parseRequest` drops whatever an aborted response left behind.

- `WebServer.h`, `Parsing.cpp`: write backpressure. Under 14 KB free, `_currentClientWrite`
  waits in 5 ms steps (at most 200 ms per write, 1 s per request) for TX buffers to drain
  before queueing more, rather than digging the trough deeper.

When bumping the Arduino framework, re-vendor from the new version and re-apply the
`DW fork:` blocks.
