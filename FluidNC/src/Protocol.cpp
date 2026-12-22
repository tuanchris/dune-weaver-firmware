// Copyright (c) 2011-2016 Sungeun K. Jeon for Gnea Research LLC
// Copyright (c) 2009-2011 Simen Svale Skogsrud
// Copyright (c) 2018 -	Bart Dring
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

/*
  Protocol.cpp - execution state machine
*/

#include "Protocol.h"
#include "Event.h"

#include "Machine/MachineConfig.h"
#include "Machine/Homing.h"
#include "Report.h"         // report_feedback_message
#include "Limits.h"         // limits_get_state, soft_limit
#include "Planner.h"        // plan_get_current_block
#include "MotionControl.h"  // PARKING_MOTION_LINE_NUMBER

#include "SettingsDefinitions.h"  // gcode_echo, homing_mode
#include "System.h"               // set_motor_steps_from_mpos (crash home)
#include "Kinematics/ThetaRho.h"  // active(): $Sand/Home's crash/offset logic is polar-only
#include "Machine/LimitPin.h"
#include "Job.h"
#include "Driver/restart.h"
#include "HeapReserve.h"
#include "CrashRecord.h"  // poller breadcrumbs + WDT feed stamps for the crash record

// Web_Server::heapContext shim (WebUI/WebServer.cpp).  Declared here instead
// of including WebUI/WebServer.h: that header drags in Arduino.h, whose
// DEG_TO_RAD macro collides with the motion core's constant.
extern void sand_http_heap_context(char* out, size_t outlen);

#include <freertos/semphr.h>
#include <esp_task_wdt.h>  // task watchdog: a hung poller/protocol task panics (-> coredump + reboot) instead of bricking the table
#include <mutex>

volatile ExecAlarm lastAlarm;  // The most recent alarm code

volatile const char* unwind_cause = nullptr;

const std::map<ExecAlarm, const char*> AlarmNames = {
    { ExecAlarm::None, "None" },
    { ExecAlarm::HardLimit, "Hard Limit" },
    { ExecAlarm::SoftLimit, "Soft Limit" },
    { ExecAlarm::AbortCycle, "Abort Cycle" },
    { ExecAlarm::ProbeFailInitial, "Probe Fail Initial" },
    { ExecAlarm::ProbeFailContact, "Probe Fail Contact" },
    { ExecAlarm::HomingFailReset, "Homing Fail Reset" },
    { ExecAlarm::HomingFailDoor, "Homing Fail Door" },
    { ExecAlarm::HomingFailPulloff, "Homing Fail Pulloff" },
    { ExecAlarm::HomingFailApproach, "Homing Fail Approach" },
    { ExecAlarm::SpindleControl, "Spindle Control" },
    { ExecAlarm::ControlPin, "Control Pin Initially On" },
    { ExecAlarm::HomingAmbiguousSwitch, "Ambiguous Switch" },
    { ExecAlarm::HardStop, "Hard Stop" },
    { ExecAlarm::Unhomed, "Unhomed" },
    { ExecAlarm::Init, "Init" },
};

const char* alarmString(ExecAlarm alarmNumber) {
    auto it = AlarmNames.find(alarmNumber);
    return it == AlarmNames.end() ? NULL : it->second;
}

static volatile bool rtSafetyDoor;

// Set by a clean pattern stop (Cmd::StopJob); the main loop normalizes
// theta once the machine has settled at Idle.
static volatile bool rtStopJob = false;

// Set by a web-requested home (/sand_home -> startHomeEvent); the main loop
// runs the actual $H.  Homing MUST run in protocol_main_loop (the main task):
// the $H handler blocks in a "while (Homing) protocol_execute_realtime()" loop
// that pumps Stepper::prep_buffer().  Run inline from Web_Server::poll() (the
// polling_loop task) it would pump prep_buffer concurrently with the main
// loop's own prep_buffer call, racing the segment buffer and starving homing
// to a crawl - which is why UI homing was extremely slow while serial $H
// (main task only) ran at full speed.
static volatile bool rtStartHome = false;

// Set by /sand_goto -> protocol_request_goto; the main loop runs the jog to an
// absolute theta/rho.  Like homing, jog planning runs in the main task (not the
// web/polling task) to avoid racing the planner / segment prep.
static volatile bool  rtStartGoto  = false;
static volatile bool  gotoHasTheta = false;
static volatile bool  gotoHasRho   = false;
static volatile float gotoTheta    = 0.0f;
static volatile float gotoRho      = 0.0f;
static volatile float gotoFeed     = 0.0f;

volatile bool runLimitLoop;  // Interface to show_limits()

// Feed (mm/min) for the crash-home jog into the rho stop -- slow enough to be
// gentle on the mechanism, matching a typical homing seek rate.
static constexpr int CRASH_HOME_FEED_MM_MIN = 200;

static constexpr float DEG_TO_RAD = 0.0174532925199432957f;

static void protocol_exec_rt_suspend();
static void protocol_run_crash_home(float theta_offset_rad);

static char line[LINE_BUFFER_SIZE];     // Line to be executed. Zero-terminated.
static char comment[LINE_BUFFER_SIZE];  // Line to be executed. Zero-terminated.

// Spindle stop override control states.
struct SpindleStopBits {
    uint8_t enabled : 1;
    uint8_t initiate : 1;
    uint8_t restore : 1;
    uint8_t restoreCycle : 1;
};
union SpindleStop {
    uint8_t         value;
    SpindleStopBits bit;
};

static SpindleStop spindle_stop_ovr;

void protocol_reset() {
    probing                = false;
    soft_limit             = false;
    rtSafetyDoor           = false;
    spindle_stop_ovr.value = 0;
}

static int32_t idleEndTime = 0;

/*
  PRIMARY LOOP:
*/
static void request_safety_door() {
    rtSafetyDoor = true;
}

TaskHandle_t outputTask = nullptr;

xQueueHandle message_queue;

// Block until output_loop has fully processed every message currently queued.
// We enqueue a sentinel (channel == nullptr) and wait for output_loop to reach
// it: because the queue is FIFO, once the sentinel is consumed every message
// ahead of it has been completely printed.  This is stronger than polling the
// queue depth, which races -- output_loop pops the last message (depth hits 0)
// BEFORE it finishes calling channel->print_msg(), so a caller that deletes a
// channel on a zero-depth queue can free it mid-print (use-after-free / abort).
void drain_messages() {
    static std::mutex        drain_mtx;  // one sentinel round-trip at a time
    static SemaphoreHandle_t drained = nullptr;
    std::lock_guard<std::mutex> lock(drain_mtx);
    if (!drained) {
        drained = xSemaphoreCreateBinary();
    }
    LogMessage sentinel { nullptr, drained, MsgLevelNone, false };
    while (!xQueueSend(message_queue, &sentinel, 10)) {}
    xSemaphoreTake(drained, portMAX_DELAY);
}

extern "C" void dw_prime_eh_globals(void);  // FluidNC/esp32/eh_pool.c

void output_loop(void* unused) {
    dw_prime_eh_globals();
    while (true) {
        // Block until a message is received
        LogMessage message;
        if (xQueueReceive(message_queue, &message, portMAX_DELAY)) {
            // Sentinel from drain_messages(): channel == nullptr, line holds the
            // semaphore to release.  Reaching it means everything before it is done.
            if (message.channel == nullptr) {
                xSemaphoreGive(static_cast<SemaphoreHandle_t>(message.line));
                continue;
            }
            // A channel that cannot allocate at zero heap drops this one line
            // instead of terminating the task (the board).
            if (message.isString) {
                std::string* s = static_cast<std::string*>(message.line);
                try {
                    message.channel->print_msg(message.level, s->c_str());
                } catch (...) {}
                delete s;
            } else {
                const char* cp = static_cast<const char*>(message.line);
                try {
                    message.channel->print_msg(message.level, cp);
                } catch (...) {}
            }
        }
    }
}

Channel* activeChannel = nullptr;  // Channel associated with the input line

TaskHandle_t pollingTask = nullptr;

char activeLine[Channel::maxLine];

bool pollingPaused = false;
void polling_loop(void* unused) {
    dw_prime_eh_globals();  // so a bad_alloc here can be thrown at zero heap
    // Watched by the task WDT: this task runs the web server and
    // playlist sequencing; when it wedged (HTTP refused, table dead until a
    // power cycle) nothing recovered it.  A WDT panic self-reboots and, with
    // the coredump partition, records where it hung.
    esp_task_wdt_add(NULL);
    // Poll the input sources waiting for a complete line to arrive
    for (; true; /*feedLoopWDT(), */ vTaskDelay(0)) {
        esp_task_wdt_reset();
        CrashRecord::fed();

        // Every operation the poller performs each pass -- channel input +
        // realtime dispatch, the whole web server,
        // playlist sequencing, mDNS -- runs inside this try.  A std::bad_alloc
        // from a heap crater (network scan burst), or any other escaping throw,
        // would otherwise be an uncaught exception = terminate() = abort() = an
        // instant reboot.  Catching it here sheds just that one operation and
        // keeps the table alive.  The handler stays allocation-light and
        // LogStream is nothrow, so logging the recovery cannot re-throw.
        try {
            // Polling is paused when xmodem is using a channel for binary upload
            if (pollingPaused) {
                vTaskDelay(100);
                continue;
            }

            // NOTE: the Cmd::StopJob theta normalize used to run HERE, in the
            // poller task.  It calls config->_kinematics->stop() ->
            // normalize_theta() -> protocol_buffer_synchronize(), which pumps
            // the realtime engine and Stepper::prep_buffer() -- running that
            // from the poller raced the main loop's own prep_buffer and a
            // concurrent reset, faulting the stepper ISR.  It now lives in
            // protocol_main_loop() (the main task), where all other deferred
            // motion (rtStartHome/rtStartGoto) runs.

            // Polling without an argument checks for realtime characters
            // Polling with an argument both checks for realtime characters and
            // returns a line-oriented command if one is ready.
            CrashRecord::stage("pollChannels");
            pollChannels();
            for (auto const& module : Modules()) {
                CrashRecord::stage(module->name());
                module->poll();
            }
            CrashRecord::stage("lines");
            CrashRecord::poll();

            // If activeChannel is non-null, it means that we have recieved a line
            // but the task running protocol_main_loop() has not yet picked it up.
            // activeChannel is thus a form of flow control between the protocol
            // task that processes GCode lines and other events and this task that
            // handles IO from channels.
            if (!activeChannel) {
                // Job channels have priority
                if (!Job::active()) {
                    unwind_cause = nullptr;
                    // No job channel is active, so poll all of the serial-style
                    // channels to see if one has a line ready.
                    activeChannel = pollChannels(activeLine);
                } else {
                    if (state_is(State::Alarm) || state_is(State::ConfigAlarm) || state_is(State::Critical)) {
                        log_debug("Unwinding from Alarm");
                        Job::abort();
                        unwind_cause = nullptr;
                        continue;
                    }
                    if (unwind_cause) {
                        Job::abort();
                        unwind_cause = nullptr;
                        continue;
                    }
                    // A job channel is active, so accept line-oriented input only
                    // from the job channel on top of the job stack.
                    auto channel = Job::channel();
                    if (!channel) {
                        // The job was aborted by another task between the
                        // Job::active() check above and here (the job-stack
                        // check-then-use is two separate lock acquisitions).
                        // Treat it as "no active job" this pass instead of
                        // dereferencing a null channel.
                        continue;
                    }
                    auto status = channel->pollLine(activeLine);
                    switch (status) {
                        case Error::Ok:
                            activeChannel = channel;
                            break;
                        case Error::NoData:
                            break;
                        case Error::Eof:
                            notifyf("Job done", "%s job sent", channel->name());
                            log_debug(channel->name() << " job sent");
                            Job::unnest();
                            break;
                        default:
                            if (Job::leader) {
                                log_error_to(*Job::leader,
                                             static_cast<int>(status) << " (" << errorString(status) << ") in " << channel->name()
                                                                      << " at line " << channel->lineNumber());
                            }
                            Job::abort();
                            break;
                    }
                }
            }
        } catch (const std::exception& ex) {
            log_error("poller recovered from exception: " << ex.what());
        } catch (...) {
            log_error("poller recovered from exception");
        }
    }
}

void stop_polling() {
    if (pollingTask) {
        // Unsubscribe from the WDT first: a suspended task cannot feed it,
        // and a long xmodem transfer must not trip a panic.
        esp_task_wdt_delete(pollingTask);
        vTaskSuspend(pollingTask);
    }
}

void start_polling() {
    if (pollingTask) {
        esp_task_wdt_add(pollingTask);  // re-watch after a stop_polling pause
        vTaskResume(pollingTask);
    } else {
        xTaskCreatePinnedToCore(polling_loop,      // task
                                "poller",          // name for task
                                8192,              // size of task stack
                                0,                 // parameters
                                1,                 // priority
                                &pollingTask,      // task handle
                                SUPPORT_TASK_CORE  // core
        );
        xTaskCreatePinnedToCore(output_loop,  // task
                                "output",     // name for task
                                16000,
                                // 8192,              // size of task stack
                                0,                 // parameters
                                2,                 // priority
                                &outputTask,       // task handle
                                SUPPORT_TASK_CORE  // core
        );
    }
}

static void alarm_msg(ExecAlarm alarm_code) {
    log_info_to(allChannels, "ALARM: " << alarmString(alarm_code));
    log_stream(allChannels, "ALARM:" << static_cast<int>(alarm_code));
    delay_ms(500);  // Force delay to ensure message clears serial write buffer.
}

#if 0
// XXX This is not used!
static void check_startup_state() {
    // Check for and report alarm state after a reset, error, or an initial power up.
    // NOTE: Sleep mode disables the stepper drivers and position can't be guaranteed.
    // Re-initialize the sleep state as an ALARM mode to ensure user homes or acknowledges.
    if (sys.state == State::ConfigAlarm) {
        report_error_message(Message::ConfigAlarmLock);
    } else {
        // Perform some machine checks to make sure everything is good to go.
        if (config->_start->_checkLimits && Axes::hasHardLimits()) {
            if (limits_get_state()) {
                sys.state = State::Alarm;  // Ensure alarm state is active.
                report_error_message(Message::CheckLimits);
            }
        }
        if (config->_control->startup_check()) {
            send_alarm(ExecAlarm::ControlPin);
        }

        if (sys.state == State::Alarm || sys.state == State::Sleep) {
            report_feedback_message(Message::AlarmLock);
            sys.state = State::Alarm;  // Ensure alarm state is set.
        } else {
            // Wait for the safety door to close
            sys.state = State::Idle;
            while (config->_control->safety_door_ajar()) {
                request_safety_door();
                protocol_execute_realtime();  // Enter safety door mode. Should return as IDLE state.
            }
            protocol_run_startup_lines();
        }
    }
}
#endif

const uint32_t heapWarnThreshold = 15000;

// Free heap at which a dip is considered over and the warning re-arms.  Without
// this the report is once-per-boot: heapLowWater only ever decreases, so a table
// that craters to 2 KB every five minutes logs the FIRST crater and then goes
// silent forever, which reads in the log exactly like "it dipped once and never
// recovered".  Hysteresis is 2x the warn threshold so the re-arm can never
// interact with the reporting rate limit below.
const uint32_t heapRearmThreshold = 2 * heapWarnThreshold;

// Boot-lifetime minimum.  Never reset -- /sand_status reports it as heap_min and
// the soak harness trends it across releases, so its meaning must not change.
uint32_t heapLowWater           = UINT_MAX;
uint32_t heapLowWaterReported   = UINT_MAX;
int32_t  heapLowWaterReportTime = 0;

// Per-DIP state, cleared once the heap climbs back over heapRearmThreshold, so
// each crater reports its own trough instead of being masked by a deeper one
// that happened hours earlier.
static uint32_t heapDipLow     = UINT_MAX;  // min free heap seen in this dip
static uint32_t heapDipLargest = 0;         // largest free block AT that trough
static uint32_t heapDipSampled = 0;         // free level when heapDipLargest was taken
// Formatting a log line allocates (LogStream builds a std::string), and at
// zero heap that allocation cannot even throw: __cxa_allocate_exception fails
// -> std::terminate -> abort -> PANIC.  Forced exhaustion on DWMP crashed
// exactly here (2026-11-28 coredump), so the warning WAITS until a block this
// big is free and reports the dip after the fact.  The in-flight request is
// captured at the trough (allocation-free) so the late report still names it.
const uint32_t  heapLogSafeBlock = 4096;
static char     heapDipCtx[80]   = "";

void protocol_main_loop() {
    start_polling();

    // Watched by the task WDT (see polling_loop): this task runs motion and
    // the playlist-injected jobs; a deadlock here silently freezes the table.
    // Long blocking waits (homing, buffer sync) feed it via
    // protocol_exec_rt_system, which everything pumps while waiting.
    esp_task_wdt_add(NULL);
    CrashRecord::watchMain();

    // ---------------------------------------------------------------------------------
    // Primary loop! Upon a system abort, this exits back to main() to reset the system.
    // This is also where the system idles while waiting for something to do.
    // ---------------------------------------------------------------------------------
    for (;; vTaskDelay(0)) {
        esp_task_wdt_reset();
        CrashRecord::fed();
        if (activeChannel) {
            // The input polling task has collected a line of input
            if (gcode_echo->get()) {
                report_echo_line_received(activeLine, allChannels);
            }

            Channel* out_channel = Job::leader ? Job::leader : activeChannel;
            // Let the kinematic system translate raw lines from the source
            // channel, such as sand-table .thr "theta rho" pairs, into
            // G-code before parsing.  activeChannel, not out_channel, is
            // the channel the line came from; for job lines it is the file.
            Error status_code = config->_kinematics->translate_line(activeLine, Channel::maxLine, *activeChannel) ?
                                    Error::Ok :
                                    execute_line(activeLine, *out_channel, AuthenticationLevel::LEVEL_GUEST);

            // Tell the channel that the line has been processed.
            // If the line was aborted, the channel could be invalid
            if (!sys.abort) {
                activeChannel->ack(status_code);
            }

            // Tell the input polling task that the line has been processed,
            // so it can give us another one when available
            activeChannel = nullptr;
        }

        // Auto-cycle start any queued moves.
        protocol_auto_cycle_start();
        protocol_execute_realtime();  // Runtime command check point.
        if (sys.abort) {
            sys.abort = false;
        }

        // A clean pattern stop (Cmd::StopJob) flagged a theta normalize.  This
        // MUST run in the main task, not the poller: config->_kinematics->stop()
        // -> normalize_theta() calls protocol_buffer_synchronize(), which pumps
        // the realtime engine and Stepper::prep_buffer().  Run from the poller it
        // raced the main loop's prep_buffer / a concurrent reset and faulted the
        // stepper ISR.  Fires once the stopped job has aborted and settled Idle.
        if (rtStopJob && !Job::active() && state_is(State::Idle)) {
            rtStopJob = false;
            if (config && config->_kinematics) {
                config->_kinematics->stop();
            }
        }

        // Run a web-requested home (/sand_home) here in the main task so its
        // blocking homing loop is the only thing pumping segment prep.
        if (rtStartHome && (state_is(State::Idle) || state_is(State::Alarm))) {
            rtStartHome = false;
            // Crash homing and the theta offset are polar concepts: on a
            // cartesian (CoreXY) gantry a blind crash drive or an X-mpos
            // override would fight the switch-homed machine envelope, so
            // $Sand/Home degrades to a plain $H there.
            // Theta zero offset (UI "Sensor Offset"): pattern theta=0 sits this
            // many radians from the home reference.  Applied to both polar modes.
            float theta_offset_rad = theta_offset ? (theta_offset->get() * DEG_TO_RAD) : 0.0f;
            if (Kinematics::ThetaRho::active() && homing_mode && homing_mode->get() == HomingCrash) {
                protocol_run_crash_home(theta_offset_rad);
            } else {
                // Set the theta limit-switch home position so $H (and any
                // after_homing recenter to X0) land theta=0 the offset away
                // from the switch.  In-memory only; reloaded from config each
                // boot, re-applied on every home.  Polar only: on a cartesian
                // gantry X's homing mpos_mm comes from the config.
                if (Kinematics::ThetaRho::active() && config && config->_axes && config->_axes->_numberAxis > X_AXIS &&
                    config->_axes->_axis[X_AXIS] && config->_axes->_axis[X_AXIS]->_homing) {
                    config->_axes->_axis[X_AXIS]->_homing->_mpos = theta_offset_rad;
                }
                char line[] = "$H";
                execute_line(line, allChannels, AuthenticationLevel::LEVEL_GUEST);
            }
        }

        // Run a web-requested goto (/sand_goto) here in the main task: build an
        // absolute G1 move to the target theta/rho and let the gcode parser /
        // planner run in this task only.  We use G1 (not $J= jog) because jog
        // applies X/Y in motor units, bypassing the ThetaRho cartesian->motor
        // transform; G1 goes through kinematics exactly like a .thr move, so
        // theta is in radians and rho in 0..1.  Dropped (not latched) unless
        // Idle, so it never fires after a pattern that was running at request.
        if (rtStartGoto) {
            rtStartGoto = false;
            if (state_is(State::Idle)) {
                char gline[LINE_BUFFER_SIZE];
                int  n = snprintf(gline, sizeof(gline), "G90G1");
                if (gotoHasTheta) {
                    n += snprintf(gline + n, sizeof(gline) - n, "X%.5f", gotoTheta);
                }
                if (gotoHasRho) {
                    n += snprintf(gline + n, sizeof(gline) - n, "Y%.5f", gotoRho);
                }
                n += snprintf(gline + n, sizeof(gline) - n, "F%.1f", gotoFeed);
                if (n > 0 && static_cast<size_t>(n) < sizeof(gline)) {
                    execute_line(gline, allChannels, AuthenticationLevel::LEVEL_GUEST);
                }
            }
        }

        // check to see if we should disable the stepper drivers
        // If idleEndTime is 0, no disable is pending.

        // "(ticks() - EndTime) > 0" is a twos-complement arithmetic trick
        // for avoiding problems when the number space wraps around from
        // negative to positive or vice-versa.  It always works if EndTime
        // is set to "timer() + N" where N is less than half the number
        // space.  Using "timer() > EndTime" fails across the positive to
        // negative transition using signed comparison, and across the
        // negative to positive transition using unsigned.

        if (idleEndTime && (getCpuTicks() - idleEndTime) > 0) {
            idleEndTime = 0;  //
            Axes::set_disable(true);
        }
        restart_note_uptime();
        {
            // Re-arm the heap reserve once healthy; report a spend after the
            // fact (logging allocates, so never from inside the crater).
            static uint32_t reserveSeen = 0;
            uint32_t        spent       = dw_heap_reserve_rearm();
            if (spent != reserveSeen && xPortGetFreeHeapSize() > 32000) {
                log_warn("Heap reserve was spent (" << spent << " times, " << dw_heap_alloc_failures()
                                                    << " failed allocations since boot): load was shed and the allocation retried");
                reserveSeen = spent;
            }
        }
        uint32_t newHeapSize = xPortGetFreeHeapSize();
        if (newHeapSize < heapLowWater) {
            heapLowWater = newHeapSize;
        }

        // Out of the woods: end this dip so the next one reports independently.
        // Gated on a dip deep enough to have been worth reporting, so an ordinary
        // healthy loop never touches any of this state.
        // ...but never end a dip whose deepest point has not been reported yet.
        if (newHeapSize >= heapRearmThreshold && heapDipLow < heapWarnThreshold && heapDipLow >= heapLowWaterReported) {
            heapDipLow           = UINT_MAX;
            heapDipLargest       = 0;
            heapDipSampled       = 0;
            heapLowWaterReported = UINT_MAX;
        }

        if (newHeapSize < heapDipLow) {
            // Sample the largest free block AT the trough rather than when the
            // warning is finally printed.  Pairing a historical minimum with a
            // live largest-block is what produced log lines like "Low memory:
            // 2452 bytes, largest 65524" -- arithmetically impossible for one
            // instant, and read in the field as a dying board when in fact the
            // heap had already recovered.
            //
            // Walking the free list is not free, so only sample in the danger
            // zone and only when the trough moves 256+ bytes past the last
            // sample: that bounds a whole dip to ~60 walks no matter how slowly
            // it drains, and costs nothing at all above the threshold.
            if (newHeapSize < heapWarnThreshold && (!heapDipSampled || heapDipSampled - newHeapSize >= 256)) {
                heapDipLargest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
                heapDipSampled = newHeapSize;
                sand_http_heap_context(heapDipCtx, sizeof(heapDipCtx));
            }
            heapDipLow = newHeapSize;
        }

        // Consider reporting when this dip's minimum has not yet been reported and it is low enough.
        if (heapDipLow < heapLowWaterReported && heapDipLow < heapWarnThreshold) {
            // typecast to uint32_t handles roll-over for this case
            uint32_t ticksSinceReported = (getCpuTicks() - heapLowWaterReportTime);
            uint32_t tickLimit          = usToCpuTicks(200000);
            // Report only if it has been a while since the last report or if the memory has
            // dropped significantly (2k bytes) since the last report.
            // This prevents a cycle where the reporting itself consumes some heap and triggers another
            // report, but the true minimum is reported eventually, and large drops are reported immediately.
            // While the report waits, walk the free list at most every 20 ms,
            // and not at all while total free is under the safe block.
            static uint32_t lastSafeWalk = 0;
            uint32_t        largestNow   = 0;
            if (((heapDipLow < heapLowWaterReported - 2048) || (ticksSinceReported > tickLimit)) &&
                xPortGetFreeHeapSize() >= heapLogSafeBlock && (getCpuTicks() - lastSafeWalk) > usToCpuTicks(20000) &&
                (lastSafeWalk = getCpuTicks(), largestNow = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)) >= heapLogSafeBlock) {
                // Name the traffic in flight: heap craters have always come
                // from connection pileups behind whatever the single-threaded
                // web server was serving, and the low-water mark alone can't
                // say what that was after the fact.
                // "dipped to X (largest Y)" is the trough; "now" is this instant.
                // Both pairs are internally consistent, and the gap between them
                // is what says whether the board is still in trouble.
                log_warn("Low memory: dipped to " << heapDipLow << " bytes (largest " << heapDipLargest << "), now " << xPortGetFreeHeapSize()
                                                  << " free/" << largestNow << " largest, " << heapDipCtx);
                heapLowWaterReported   = heapDipLow;
                heapLowWaterReportTime = getCpuTicks();
            }
        }
    }
    return; /* Never reached */
}

// Block until all buffered steps are executed or in a cycle state. Works with feed hold
// during a synchronize call, if it should happen. Also, waits for clean cycle end.
void protocol_buffer_synchronize() {
    do {
        // Restart motion if there are blocks in the planner queue
        protocol_auto_cycle_start();
        protocol_execute_realtime();  // Check and execute run-time commands
        if (sys.abort) {
            return;  // Check for system abort
        }
    } while (plan_get_current_block() || state_is(State::Cycle));
}

// Auto-cycle start triggers when there is a motion ready to execute and if the main program is not
// actively parsing commands.
// NOTE: This function is called from the main loop, buffer sync, and mc_move_motors() only and executes
// when one of these conditions exist respectively: There are no more blocks sent (i.e. streaming// is finished, single commands), a command that needs to wait for the motions in the buffer to
// execute calls a buffer sync, or the planner buffer is full and ready to go.
void protocol_auto_cycle_start() {
    if (plan_get_current_block() != NULL && !state_is(State::Cycle) && !state_is(State::Hold)) {  // Check if there are any blocks in the buffer.
        protocol_send_event(&cycleStartEvent);                                                    // If so, execute them
    }
}

// This function is the general interface to the real-time command execution system. It is called
// from various check points in the main program, primarily where there may be a while loop waiting
// for a buffer to clear space or any point where the execution time from the last check point may
// be more than a fraction of a second. This is a way to execute realtime commands asynchronously
// (aka multitasking) with g-code parsing and planning functions. This function also serves
// as an interface for the interrupts to set the system realtime flags, where only the main program
// handles them, removing the need to define more computationally-expensive volatile variables. This
// also provides a controlled way to execute certain tasks without having two or more instances of
// the same task, such as the planner recalculating the buffer upon a feedhold or overrides.
// NOTE: The sys_rt_exec_state.bit variable flags are set by any process, step or serial interrupts, pinouts,
// limit switches, or the main program.
void protocol_execute_realtime() {
    protocol_exec_rt_system();
    if (sys.suspend.value) {
        protocol_exec_rt_suspend();
    }
}

static bool is_home_startup_line(const std::string& gcode) {
    size_t start = 0;
    while (start < gcode.size() && (gcode[start] == ' ' || gcode[start] == '\t' || gcode[start] == '\r' || gcode[start] == '\n')) {
        ++start;
    }
    size_t end = gcode.size();
    while (end > start && (gcode[end - 1] == ' ' || gcode[end - 1] == '\t' || gcode[end - 1] == '\r' || gcode[end - 1] == '\n')) {
        --end;
    }
    std::string trimmed = gcode.substr(start, end - start);
    return strcasecmp(trimmed.c_str(), "$Sand/Home") == 0 || strcasecmp(trimmed.c_str(), "$H") == 0;
}

static void protocol_run_startup_lines() {
    const bool homeOnBoot = !home_on_boot || home_on_boot->get() != 0;
    bool       ranHome    = false;

    Macro* lines[] = { &config->_macros->_startup_line0, &config->_macros->_startup_line1 };
    for (Macro* m : lines) {
        if (is_home_startup_line(m->get())) {
            if (!homeOnBoot) {
                log_info("Skipping " << m->name() << " ($Sand/HomeOnBoot=OFF)");
                continue;
            }
            ranHome = true;
        }
        m->run(&allChannels);
    }

    if (homeOnBoot && !ranHome) {
        protocol_send_event(&startHomeEvent);
    }
}

static void protocol_do_soft_restart() {
    // Reset primary systems.
    system_reset();
    protocol_reset();
    gc_init();  // Set g-code parser to default state
    // Spindle should be set either by the configuration
    // or by the post-configuration fixup, but we test
    // it anyway just for safety.  We want to avoid any
    // possibility of crashing at this point.

    plan_reset();  // Clear block buffer and planner variables

    if (!state_is(State::ConfigAlarm)) {
        if (spindle) {
            spindle->stop();
            report_ovr_counter = 0;  // Set to report change immediately
        }
        Stepper::reset();  // Clear stepper subsystem variables
    }

    // Sync cleared gcode and planner positions to current system position.
    plan_sync_position();
    gc_sync_position();
    allChannels.flushRx();
    report_init_message(allChannels);
    mc_init();

    // Check for and report alarm state after a reset, error, or an initial power up.
    // NOTE: Sleep mode disables the stepper drivers and position can't be guaranteed.
    // Re-initialize the sleep state as an ALARM mode to ensure user homes or acknowledges.
    if (state_is(State::ConfigAlarm)) {
        report_error_message(Message::ConfigAlarmLock);
        return;
    }

    // Perform some machine checks to make sure everything is good to go.
    if (limits_startup_check()) {
        mc_critical(ExecAlarm::HardLimit);
    } else if (config->_control->startup_check()) {
        send_alarm(ExecAlarm::ControlPin);
    } else {
        if (state_is(State::Idle)) {
            config->_macros->_after_reset.run(&allChannels);
        }
    }
}

static void protocol_do_start() {
    protocol_send_event(&restartEvent);
    if (!state_is(State::Idle)) {
        return;
    }
    set_state(State::Critical);
    if (FORCE_INITIALIZATION_ALARM) {
        // Force ALARM state upon a power-cycle or hard reset.
        send_alarm(ExecAlarm::Init);
        return;
    }
    Homing::set_all_axes_unhomed();
    if (Homing::unhomed_axes()) {
        // If there is an axis with homing configured, enter Alarm state on startup
        send_alarm(ExecAlarm::Unhomed);
    } else {
        set_state(State::Idle);
    }
    protocol_send_event(&runStartupLinesEvent);
}

static void protocol_do_alarm(void* alarmVoid) {
    lastAlarm = (ExecAlarm)((int)alarmVoid);
    if (spindle->_off_on_alarm) {
        spindle->stop();
    }
    // It is important to do set_state() before alarm_msg() because the
    // latter can cause a task switch that can introduce a race condition
    // whereby polling_loop() does not see the state change.
    if (lastAlarm == ExecAlarm::HardLimit || lastAlarm == ExecAlarm::HardStop) {
        protocol_disable_steppers();
        Homing::set_all_axes_unhomed();
        set_state(State::Critical);  // Set system alarm state
        alarm_msg(lastAlarm);
        report_error_message(Message::CriticalEvent);
        return;
    }
    if (lastAlarm == ExecAlarm::SoftLimit) {
        set_state(State::Critical);  // Set system alarm state
        alarm_msg(lastAlarm);
        report_error_message(Message::CriticalEvent);
        return;
    }
    set_state(State::Alarm);
    alarm_msg(lastAlarm);
}

static void protocol_start_holding() {
    if (!(sys.suspend.bit.motionCancel || sys.suspend.bit.jogCancel)) {  // Block, if already holding.
        sys.step_control = {};
        Stepper::update_plan_block_parameters();
        sys.step_control.executeHold = true;  // Initiate suspend state with active flag.
    }
}

static void protocol_cancel_jogging() {
    if (!(sys.suspend.bit.motionCancel || sys.suspend.bit.jogCancel)) {  // Block, if already holding.
        sys.step_control = {};
        Stepper::update_plan_block_parameters();
        sys.step_control.executeHold = true;  // Initiate suspend state with active flag.
        sys.suspend.bit.jogCancel    = true;
    }
}

static void protocol_hold_complete() {
    sys.suspend.value            = 0;
    sys.suspend.bit.holdComplete = true;
}

void protocol_do_motion_cancel() {
    // log_debug("protocol_do_motion_cancel " << state_name());
    // Execute and flag a motion cancel with deceleration and return to idle. Used primarily by probing cycle
    // to halt and cancel the remainder of the motion.

    // MOTION_CANCEL only occurs during a CYCLE, but a HOLD and SAFETY_DOOR may have been initiated
    // beforehand. Motion cancel affects only a single planner block motion, while jog cancel
    // will handle and clear multiple planner block motions.
    switch (sys.state) {
        case State::Alarm:
        case State::ConfigAlarm:
        case State::CheckMode:
            return;  // Do not set motionCancel

        case State::Idle:
            protocol_hold_complete();
            break;

        case State::Cycle:
            protocol_start_holding();
            break;

        case State::Jog:
            protocol_cancel_jogging();
            // When jogging, we do not set motionCancel, hence return not break
            return;

        case State::Homing:
            // XXX maybe motion cancel should stop homing
        case State::Sleep:
        case State::Hold:
        case State::SafetyDoor:
            break;
    }
    sys.suspend.bit.motionCancel = true;
}

// Cleanly stop a running pattern WITHOUT a reset: decelerate gracefully,
// flush the planner, abort the file feed, and return to Idle with position
// preserved (no Alarm, no re-home).  Theta is normalized once settled.
// Unlike Cmd::Reset, this is safe to use as the everyday "stop" button.
void protocol_do_stop_job() {
    switch (sys.state) {
        case State::Cycle:
        case State::Jog:
            // Jog-cancel mechanism: decelerate, then protocol_do_cycle_stop()
            // flushes the planner and syncs position to Idle.
            protocol_cancel_jogging();
            break;
        case State::Hold:
            // Already decelerated and held; flush the remainder to Idle
            // (mirrors the jog-cancel flush in protocol_do_cycle_stop).
            sys.step_control = {};
            plan_reset();
            Stepper::reset();
            gc_sync_position();
            plan_sync_position();
            sys.suspend.value = 0;
            set_state(State::Idle);
            break;
        case State::Idle:
            break;  // nothing moving; still abort the job and normalize below
        default:
            return;  // Alarm/ConfigAlarm/Critical/Homing/Sleep: use Reset instead
    }
    if (Job::active()) {
        unwind_cause = "Stop";  // the main loop calls Job::abort()
    }
    rtStopJob = true;  // main loop normalizes theta once Idle
}

// Sand-table UI home request.  Just flags it; protocol_main_loop runs the
// blocking $H (or crash sequence) in the main task so it doesn't fight the main
// loop's segment prep (see rtStartHome above).
void protocol_do_start_home() {
    rtStartHome = true;
}

// Crash ("sensorless") homing for the ThetaRho table: no limit switch, no stall
// detection (plain stepsticks).  Drive the rho (Y) carriage blindly into its
// physical centre stop, then declare that position theta=0, rho=0.
//
// Runs ONLY in protocol_main_loop (the main task) for the same reason as $H: the
// blocking buffer-synchronize below pumps segment prep, which must not race the
// main loop's own prep (see rtStartHome).  We use a $J= jog, not G1, so motion
// is applied to the Y MOTOR directly (bypassing the ThetaRho coupling) -- only
// rho drives into the stop; theta is left in place and simply zeroed.
static void protocol_run_crash_home(float theta_offset_rad) {
    // Clear the power-on Unhomed alarm so jog motion is permitted.
    if (state_is(State::Alarm)) {
        char unlock[] = "$X";
        execute_line(unlock, allChannels, AuthenticationLevel::LEVEL_GUEST);
    }

    // Jog the full rho travel so the carriage reaches the stop regardless of
    // where it started.  Jog distance is in Y-motor mm (kinematics bypassed).
    float dist = 50.0f;  // safe fallback if the axis/travel isn't configured
    if (config && config->_axes && config->_axes->_numberAxis > Y_AXIS && config->_axes->_axis[Y_AXIS]) {
        float mt = config->_axes->_axis[Y_AXIS]->_maxTravel;
        if (mt > 0.0f) {
            dist = mt;
        }
    }

    // Y homes negative -> drive toward the rho=0 (centre) stop.
    char jog[LINE_BUFFER_SIZE];
    snprintf(jog, sizeof(jog), "$J=G91 Y-%.3f F%d", dist, CRASH_HOME_FEED_MM_MIN);
    execute_line(jog, allChannels, AuthenticationLevel::LEVEL_GUEST);

    // Wait for the carriage to reach (and skip steps against) the stop.
    protocol_buffer_synchronize();
    if (sys.abort) {
        return;  // a reset/abort interrupted the crash; leave state as-is
    }

    // Declare this position theta=offset, rho=0 and mark both axes homed so the
    // machine leaves Alarm and goto / patterns are allowed (mirrors
    // Homing::set_mpos()).  theta_offset_rad places pattern theta=0 that many
    // radians from the crash position.
    float mpos[MAX_N_AXIS] = { 0.0f };
    mpos[X_AXIS]           = theta_offset_rad;
    set_motor_steps_from_mpos(mpos);
    gc_sync_position();
    plan_sync_position();
    Machine::Homing::set_axis_homed(X_AXIS);
    Machine::Homing::set_axis_homed(Y_AXIS);
    Machine::Homing::set_homed_since_boot();  // crash home succeeds without Homing::done()
    set_state(State::Idle);
    log_msg("Crash homed: theta=" << mpos[X_AXIS] << " rho=0");
}

// Sand-table goto request (called from the web/command task).  Stores the
// target, then raises the flag last so the main loop reads fully-written params.
void protocol_request_goto(bool hasTheta, float theta, bool hasRho, float rho, float feed) {
    gotoHasTheta = hasTheta;
    gotoHasRho   = hasRho;
    gotoTheta    = theta;
    gotoRho      = rho;
    gotoFeed     = feed;
    rtStartGoto  = true;
}

static void protocol_do_feedhold() {
    if (runLimitLoop) {
        runLimitLoop = false;  // Hack to stop show_limits()
        return;
    }
    // log_debug("protocol_do_feedhold " << state_name());
    // Execute a feed hold with deceleration, if required. Then, suspend system.
    switch (sys.state) {
        case State::ConfigAlarm:
        case State::Alarm:
        case State::CheckMode:
        case State::SafetyDoor:
        case State::Sleep:
            return;  // Do not change the state to Hold

        case State::Homing:
            // XXX maybe feedhold should stop homing
            log_info("Feedhold ignored while homing; use Reset instead");
            return;
        case State::Hold:
            break;

        case State::Idle:
            protocol_hold_complete();
            break;

        case State::Cycle:
            protocol_start_holding();
            break;

        case State::Jog:
            protocol_cancel_jogging();
            return;  // Do not change the state to Hold
    }
    set_state(State::Hold);
}

static void protocol_do_safety_door() {
    // log_debug("protocol_do_safety_door " << int(sys.state));
    // Execute a safety door stop with a feed hold and disable spindle/coolant.
    // NOTE: Safety door differs from feed holds by stopping everything no matter state, disables powered
    // devices (spindle/coolant), and blocks resuming until switch is re-engaged.

    report_feedback_message(Message::SafetyDoorAjar);
    switch (sys.state) {
        case State::ConfigAlarm:
            return;
        case State::Alarm:
        case State::CheckMode:
        case State::Sleep:
            rtSafetyDoor = false;
            return;  // Do not change the state to SafetyDoor

        case State::Hold:
            break;
        case State::Homing:
            Machine::Homing::fail(ExecAlarm::HomingFailDoor);
            break;
        case State::SafetyDoor:
            if (!sys.suspend.bit.jogCancel && sys.suspend.bit.initiateRestore) {  // Actively restoring
                // Set hold and reset appropriate control flags to restart parking sequence.
                if (sys.step_control.executeSysMotion) {
                    Stepper::update_plan_block_parameters();  // Notify stepper module to recompute for hold deceleration.
                    sys.step_control                  = {};
                    sys.step_control.executeHold      = true;
                    sys.step_control.executeSysMotion = true;
                    sys.suspend.bit.holdComplete      = false;
                }  // else NO_MOTION is active.

                sys.suspend.bit.retractComplete = false;
                sys.suspend.bit.initiateRestore = false;
                sys.suspend.bit.restoreComplete = false;
                sys.suspend.bit.restartRetract  = true;
            }
            break;
        case State::Idle:
            protocol_hold_complete();
            break;
        case State::Cycle:
            protocol_start_holding();
            break;
        case State::Jog:
            protocol_cancel_jogging();
            break;
    }
    if (!sys.suspend.bit.jogCancel) {
        // If jogging, leave the safety door event pending until the jog cancel completes
        rtSafetyDoor = false;
        set_state(State::SafetyDoor);
    }
    // NOTE: This flag doesn't change when the door closes, unlike sys.state. Ensures any parking motions
    // are executed if the door switch closes and the state returns to HOLD.
    sys.suspend.bit.safetyDoorAjar = true;
}

static void protocol_do_sleep() {
    // log_debug("protocol_do_sleep " << state_name());
    switch (sys.state) {
        case State::ConfigAlarm:
        case State::Alarm:
            sys.suspend.bit.retractComplete = true;
            sys.suspend.bit.holdComplete    = true;
            break;

        case State::Idle:
            protocol_hold_complete();
            break;

        case State::Cycle:
        case State::Jog:
            protocol_start_holding();
            // Unlike other hold events, sleep does not set jogCancel
            break;

        case State::CheckMode:
        case State::Sleep:
        case State::Hold:
        case State::Homing:
        case State::SafetyDoor:
            break;
    }
    set_state(State::Sleep);
}

void protocol_cancel_disable_steppers() {
    // Cancel any pending stepper disable.
    idleEndTime = 0;
}

static void protocol_do_initiate_cycle() {
    // log_debug("protocol_do_initiate_cycle " << state_name());
    // Start cycle only if queued motions exist in planner buffer and the motion is not canceled.
    sys.step_control = {};  // Restore step control to normal operation
    plan_block_t* pb;
    if ((pb = plan_get_current_block()) && !sys.suspend.bit.motionCancel) {
        sys.suspend.value = 0;  // Break suspend state.
        set_state(pb->is_jog ? State::Jog : State::Cycle);
        Stepper::prep_buffer();  // Initialize step segment buffer before beginning cycle.
        Stepper::wake_up();
    } else {                    // Otherwise, do nothing. Set and resume IDLE state.
        sys.suspend.value = 0;  // Break suspend state.
        set_state(State::Idle);
    }
}
static void protocol_initiate_homing_cycle() {
    // log_debug("protocol_initiate_homing_cycle " << state_name());
    sys.step_control                  = {};    // Restore step control to normal operation
    sys.suspend.value                 = 0;     // Break suspend state.
    sys.step_control.executeSysMotion = true;  // Set to execute homing motion and clear existing flags.
    Stepper::prep_buffer();                    // Initialize step segment buffer before beginning cycle.
    Stepper::wake_up();
}

static void protocol_do_cycle_start() {
    // log_debug("protocol_do_cycle_start " << state_name());
    // Execute a cycle start by starting the stepper interrupt to begin executing the blocks in queue.

    // Resume door state when parking motion has retracted and door has been closed.
    switch (sys.state) {
        case State::SafetyDoor:
            if (!sys.suspend.bit.safetyDoorAjar) {
                if (sys.suspend.bit.restoreComplete) {
                    set_state(State::Idle);
                    protocol_do_initiate_cycle();
                } else if (sys.suspend.bit.retractComplete) {
                    sys.suspend.bit.initiateRestore = true;
                }
            }
            break;
        case State::Idle:
            protocol_do_initiate_cycle();
            break;
        case State::Homing:
            protocol_initiate_homing_cycle();
            break;
        case State::Hold:
            // Cycle start only when IDLE or when a hold is complete and ready to resume.
            if (sys.suspend.bit.holdComplete) {
                if (spindle_stop_ovr.value) {
                    spindle_stop_ovr.bit.restoreCycle = true;  // Set to restore in suspend routine and cycle start after.
                } else {
                    protocol_do_initiate_cycle();
                }
            }
            break;
        case State::ConfigAlarm:
        case State::Alarm:
        case State::CheckMode:
        case State::Sleep:
        case State::Cycle:
        case State::Jog:
            break;
    }
}

void protocol_disable_steppers() {
    if (state_is(State::Homing)) {
        // Leave steppers enabled while homing
        Axes::set_disable(false);
        return;
    }
    if (state_is(State::Sleep)) {
        // Disable steppers immediately in sleep or alarm state
        Axes::set_disable(true);
        return;
    }
    if (Stepping::_idleMsecs == 255) {
        // Leave steppers enabled if configured for "stay enabled"
        Axes::set_disable(false);
        return;
    }
    // Otherwise, schedule stepper disable in a few milliseconds
    // unless a disable time has already been scheduled
    if (idleEndTime == 0) {
        idleEndTime = usToEndTicks(Stepping::_idleMsecs * 1000);
        // idleEndTime 0 means that a stepper disable is not scheduled. so if we happen to
        // land on 0 as an end time, just push it back by one microsecond to get off 0.
        if (idleEndTime == 0) {
            idleEndTime = 1;
        }
    }
}

void protocol_do_cycle_stop() {
    // log_debug("protocol_do_cycle_stop " << state_name());
    protocol_disable_steppers();

    switch (sys.state) {
        case State::Hold:
        case State::SafetyDoor:
        case State::Sleep:
            // Reinitializes the cycle plan and stepper system after a feed hold for a resume. Called by
            // realtime command execution in the main program, ensuring that the planner re-plans safely.
            // NOTE: Bresenham algorithm variables are still maintained through both the planner and stepper
            // cycle reinitializations. The stepper path should continue exactly as if nothing has happened.
            // NOTE: cycleStopEvent is set by the stepper subsystem when a cycle or feed hold completes.
            if (!soft_limit && !sys.suspend.bit.jogCancel) {
                // Hold complete. Set to indicate ready to resume.  Remain in HOLD or DOOR states until user
                // has issued a resume command or reset.
                plan_cycle_reinitialize();
                if (sys.step_control.executeHold) {
                    sys.suspend.bit.holdComplete = true;
                }
                sys.step_control.executeHold      = false;
                sys.step_control.executeSysMotion = false;
                break;
            }
            // Fall through
        case State::ConfigAlarm:
        case State::Alarm:
            break;
        case State::CheckMode:
        case State::Idle:
        case State::Cycle:
        case State::Jog:
            // Motion complete. Includes CYCLE/JOG/HOMING states and jog cancel/motion cancel/soft limit events.
            // NOTE: Motion and jog cancel both immediately return to idle after the hold completes.
            if (sys.suspend.bit.jogCancel) {  // For jog cancel, flush buffers and sync positions.
                sys.step_control = {};
                plan_reset();
                Stepper::reset();
                gc_sync_position();
                plan_sync_position();
            }
            if (sys.suspend.bit.safetyDoorAjar) {  // Only occurs when safety door opens during jog.
                sys.suspend.bit.jogCancel    = false;
                sys.suspend.bit.holdComplete = true;
                set_state(State::SafetyDoor);
            } else {
                sys.suspend.value = 0;
                set_state(State::Idle);
            }
            break;
        case State::Homing:
            Machine::Homing::cycleStop();
            break;
    }
}

static void update_velocities() {
    report_ovr_counter = 0;  // Set to report change immediately
    plan_update_velocity_profile_parameters();
}

// This is the final phase of the shutdown activity for a reset
// The stuff herein is not necessarily safe to do in an ISR.
static void protocol_do_late_reset() {
    // Kill spindle and coolant.
    spindle->stop();
    report_ovr_counter = 0;  // Set to report change immediately
    config->_coolant->stop();

    protocol_disable_steppers();
    Stepping::reset();

    // turn off all User I/O immediately
    config->_userOutputs->all_off();

    sys.abort = true;

    unwind_cause = "Reset";
}

void protocol_exec_rt_system() {
    // Feed the protocol task's WDT here too: blocking waits (homing, buffer
    // sync, dwell) pump this while the main loop is not iterating.  Harmless
    // no-op (ESP_ERR_NOT_FOUND) when called from an unwatched task.
    esp_task_wdt_reset();
    CrashRecord::fed();
    if (rtSafetyDoor) {
        protocol_do_safety_door();
    }

    protocol_handle_events();

    // Reload step segment buffer
    switch (sys.state) {
        case State::ConfigAlarm:
        case State::Alarm:
        case State::CheckMode:
        case State::Idle:
        case State::Sleep:
            break;
        case State::Cycle:
        case State::Hold:
        case State::SafetyDoor:
        case State::Homing:
        case State::Jog:
            Stepper::prep_buffer();
            break;
    }
}

static void protocol_manage_spindle() {
    // Feed hold manager. Controls spindle stop override states.
    // NOTE: Hold ensured as completed by condition check at the beginning of suspend routine.
    if (spindle_stop_ovr.value) {
        // Handles beginning of spindle stop
        if (spindle_stop_ovr.bit.initiate) {
            if (gc_state.modal.spindle != SpindleState::Disable) {
                spindle->spinDown();
                report_ovr_counter           = 0;  // Set to report change immediately
                spindle_stop_ovr.value       = 0;
                spindle_stop_ovr.bit.enabled = true;  // Set stop override state to enabled, if de-energized.
            } else {
                spindle_stop_ovr.value = 0;  // Clear stop override state
            }
            // Handles restoring of spindle state
        } else if (spindle_stop_ovr.bit.restore || spindle_stop_ovr.bit.restoreCycle) {
            if (gc_state.modal.spindle != SpindleState::Disable) {
                report_feedback_message(Message::SpindleRestore);
                if (spindle->isRateAdjusted()) {
                    // When in laser mode, defer turn on until cycle starts
                    sys.step_control.updateSpindleSpeed = true;
                } else {
                    config->_parking->restore_spindle();
                    gc_ovr_changed();
                }
            }
            if (spindle_stop_ovr.bit.restoreCycle) {
                protocol_send_event(&cycleStartEvent);  // Resume program.
            }
            spindle_stop_ovr.value = 0;  // Clear stop override state
        }
    } else {
        // Handles spindle state during hold. NOTE: Spindle speed overrides may be altered during hold state.
        // NOTE: sys.step_control.updateSpindleSpeed is automatically reset upon resume in step generator.
        if (sys.step_control.updateSpindleSpeed) {
            config->_parking->restore_spindle();
            sys.step_control.updateSpindleSpeed = false;
        }
    }
}

// Handles system suspend procedures, such as feed hold, safety door, and parking motion.
// The system will enter this loop, create local variables for suspend tasks, and return to
// whatever function that invoked the suspend, resuming normal operation.
static void protocol_exec_rt_suspend() {
    config->_parking->setup();

    if (spindle->isRateAdjusted()) {
        protocol_send_event(&accessoryOverrideEvent, (void*)AccessoryOverride::SpindleStopOvr);
    }

    while (sys.suspend.value) {
        if (sys.abort) {
            return;
        }
        // if a jogCancel comes in and we have a jog "in-flight" (parsed and handed over to mc_move_motors()),
        //  then we need to cancel it before it reaches the planner.  otherwise we may try to move way out of
        //  normal bounds, especially with senders that issue a series of jog commands before sending a cancel.
        if (sys.suspend.bit.jogCancel) {
            mc_cancel_jog();
        }
        // Block until initial hold is complete and the machine has stopped motion.
        if (sys.suspend.bit.holdComplete) {
            // Parking manager. Handles de/re-energizing, switch state checks, and parking motions for
            // the safety door and sleep states.
            if (state_is(State::SafetyDoor) || state_is(State::Sleep)) {
                // Handles retraction motions and de-energizing.
                config->_parking->set_target();
                if (!sys.suspend.bit.retractComplete) {
                    // Ensure any prior spindle stop override is disabled at start of safety door routine.
                    spindle_stop_ovr.value = 0;  // Disable override

                    // Execute slow pull-out parking retract motion. Parking requires homing enabled, the
                    // current location not exceeding the parking target location, and laser mode disabled.
                    // NOTE: State will remain DOOR, until the de-energizing and retract is complete.
                    config->_parking->park(sys.suspend.bit.restartRetract);

                    sys.suspend.bit.retractComplete = true;
                    sys.suspend.bit.restartRetract  = false;
                } else {
                    if (state_is(State::Sleep)) {
                        report_feedback_message(Message::SleepMode);
                        // Spindle and coolant should already be stopped, but do it again just to be sure.
                        spindle->spinDown();
                        config->_coolant->off();
                        gc_ovr_changed();
                        Stepper::go_idle();  // Stop stepping and maybe disable steppers
                        while (!(sys.abort)) {
                            protocol_exec_rt_system();  // Do nothing until reset.
                        }
                        return;  // Abort received. Return to re-initialize.
                    }
                    // Allows resuming from parking/safety door. Polls to see if safety door is closed and ready to resume.
                    if (state_is(State::SafetyDoor) && !config->_control->safety_door_ajar()) {
                        if (sys.suspend.bit.safetyDoorAjar) {
                            log_info("Safety door closed.  Issue cycle start to resume");
                        }
                        sys.suspend.bit.safetyDoorAjar = false;  // Reset door ajar flag to denote ready to resume.
                    }
                    if (sys.suspend.bit.initiateRestore) {
                        config->_parking->unpark(sys.suspend.bit.restartRetract);

                        if (!sys.suspend.bit.restartRetract && state_is(State::SafetyDoor) && !sys.suspend.bit.safetyDoorAjar) {
                            set_state(State::Idle);
                            protocol_send_event(&cycleStartEvent);  // Resume program.
                        }
                    }
                }
            } else {
                protocol_manage_spindle();
            }
        }
        protocol_exec_rt_system();
    }
}

static void protocol_do_feed_override(void* incrementvp) {
    int increment = int(incrementvp);
    int percent;
    if (increment == FeedOverride::Default) {
        percent = FeedOverride::Default;
    } else {
        percent = sys.f_override + increment;
        if (percent > FeedOverride::Max) {
            percent = FeedOverride::Max;
        } else if (percent < FeedOverride::Min) {
            percent = FeedOverride::Min;
        }
    }
    if (percent != sys.f_override) {
        sys.f_override = percent;
        update_velocities();
        gc_ovr_changed();
    }
}

// Set the feed override to an absolute percentage (clamped), unlike
// protocol_do_feed_override which applies a relative increment.  Lets a
// client supply a target speed directly instead of stepping up/down.
static void protocol_do_set_feed_override(void* percentvp) {
    int percent = int(percentvp);
    if (percent > FeedOverride::Max) {
        percent = FeedOverride::Max;
    } else if (percent < FeedOverride::Min) {
        percent = FeedOverride::Min;
    }
    if (percent != sys.f_override) {
        sys.f_override = percent;
        update_velocities();
        gc_ovr_changed();
    }
}

static void protocol_do_rapid_override(void* percentvp) {
    int percent = int(percentvp);
    if (percent != sys.r_override) {
        sys.r_override = percent;
        update_velocities();
        gc_ovr_changed();
    }
}

static void protocol_do_spindle_override(void* incrementvp) {
    int percent;
    int increment = int(incrementvp);
    if (increment == SpindleSpeedOverride::Default) {
        percent = SpindleSpeedOverride::Default;
    } else {
        percent = sys.spindle_speed_ovr + increment;
        if (percent > SpindleSpeedOverride::Max) {
            percent = SpindleSpeedOverride::Max;
        } else if (percent < SpindleSpeedOverride::Min) {
            percent = SpindleSpeedOverride::Min;
        }
    }
    if (percent != sys.spindle_speed_ovr) {
        sys.spindle_speed_ovr               = percent;
        sys.step_control.updateSpindleSpeed = true;
        gc_ovr_changed();

        // If spindle is on, tell it the RPM has been overridden
        // When moving, the override is handled by the stepping code
        if (gc_state.modal.spindle != SpindleState::Disable && !inMotionState()) {
            spindle->setState(gc_state.modal.spindle, gc_state.spindle_speed);
            gc_ovr_changed();
        }
    }
}

static void protocol_do_accessory_override(void* type) {
    switch (int(type)) {
        case AccessoryOverride::SpindleStopOvr:
            // Spindle stop override allowed only while in HOLD state.
            if (state_is(State::Hold)) {
                if (spindle_stop_ovr.value == 0) {
                    spindle_stop_ovr.bit.initiate = true;
                } else if (spindle_stop_ovr.bit.enabled) {
                    spindle_stop_ovr.bit.restore = true;
                }
                gc_ovr_changed();
            }
            break;
        case AccessoryOverride::FloodToggle:
            // NOTE: Since coolant state always performs a planner sync whenever it changes, the current
            // run state can be determined by checking the parser state.
            if (config->_coolant->hasFlood() && (state_is(State::Idle) || state_is(State::Cycle) || state_is(State::Hold))) {
                gc_state.modal.coolant.Flood = !gc_state.modal.coolant.Flood;
                config->_coolant->set_state(gc_state.modal.coolant);
                gc_ovr_changed();
            }
            break;
        case AccessoryOverride::MistToggle:
            if (config->_coolant->hasMist() && (state_is(State::Idle) || state_is(State::Cycle) || state_is(State::Hold))) {
                gc_state.modal.coolant.Mist = !gc_state.modal.coolant.Mist;
                config->_coolant->set_state(gc_state.modal.coolant);
                gc_ovr_changed();
            }
            break;
        default:
            break;
    }
}

static void protocol_do_limit(void* arg) {
    Machine::LimitPin* limit = (Machine::LimitPin*)arg;
    if (state_is(State::Homing)) {
        Machine::Homing::limitReached();
        return;
    }
    if ((state_is(State::Cycle) || state_is(State::Jog) || state_is(State::Idle) || state_is(State::Hold) || state_is(State::SafetyDoor)) &&
        limit->isHard()) {
        mc_critical(ExecAlarm::HardLimit);
    }
    log_debug("Limit switch tripped for " << Axes::axisName(limit->_axis) << " motor " << limit->_motorNum);
}
static void protocol_do_fault_pin(void* arg) {
    if (inMotionState() || state_is(State::Idle) || state_is(State::Hold) || state_is(State::SafetyDoor)) {
        mc_critical(ExecAlarm::HardStop);  // Initiate system kill.
    }
    ControlPin* pin = (ControlPin*)arg;
    log_info("Stopped by " << pin->legend());
}
void protocol_do_rt_reset() {
    if (state_is(State::Homing)) {
        Machine::Homing::fail(ExecAlarm::HomingFailReset);
    } else if (state_is(State::Cycle) || state_is(State::Jog) || sys.step_control.executeHold || sys.step_control.executeSysMotion) {
        Stepper::stop_stepping();  // Stop stepping immediately, possibly losing position
        protocol_do_alarm((void*)ExecAlarm::AbortCycle);
    } else if (state_is(State::Critical)) {
        if (Homing::unhomed_axes()) {
            protocol_do_alarm((void*)ExecAlarm::Unhomed);
        } else {
            set_state(State::Idle);
        }
    } else if (!state_is(State::Alarm)) {
        set_state(State::Idle);
    }
    protocol_do_late_reset();
    protocol_send_event(&restartEvent);
}

const ArgEvent feedOverrideEvent { protocol_do_feed_override };
const ArgEvent feedOverrideSetEvent { protocol_do_set_feed_override };
const ArgEvent rapidOverrideEvent { protocol_do_rapid_override };
const ArgEvent spindleOverrideEvent { protocol_do_spindle_override };
const ArgEvent accessoryOverrideEvent { protocol_do_accessory_override };
const ArgEvent limitEvent { protocol_do_limit };
const ArgEvent faultPinEvent { protocol_do_fault_pin };
const ArgEvent reportStatusEvent { (void (*)(void*))report_realtime_status };

const NoArgEvent safetyDoorEvent { request_safety_door };
const NoArgEvent feedHoldEvent { protocol_do_feedhold };
const NoArgEvent cycleStartEvent { protocol_do_cycle_start };
const NoArgEvent stopJobEvent { protocol_do_stop_job };
const NoArgEvent startHomeEvent { protocol_do_start_home };
const NoArgEvent cycleStopEvent { protocol_do_cycle_stop };
const NoArgEvent motionCancelEvent { protocol_do_motion_cancel };
const NoArgEvent sleepEvent { protocol_do_sleep };
const NoArgEvent debugEvent { report_realtime_debug };
const NoArgEvent startEvent { protocol_do_start };
const NoArgEvent restartEvent { protocol_do_soft_restart };
const NoArgEvent fullResetEvent { restart };
const NoArgEvent runStartupLinesEvent { protocol_run_startup_lines };

const NoArgEvent rtResetEvent { protocol_do_rt_reset };

// The problem is that report_realtime_status needs a channel argument
// Event statusReportEvent { protocol_do_status_report(XXX) };
const ArgEvent alarmEvent { (void (*)(void*))protocol_do_alarm };

xQueueHandle event_queue;

void protocol_init() {
    event_queue   = xQueueCreate(10, sizeof(EventItem));
    message_queue = xQueueCreate(10, sizeof(LogMessage));
}

void IRAM_ATTR protocol_send_event_from_ISR(const Event* evt, void* arg) {
    EventItem item { evt, arg };
    xQueueSendFromISR(event_queue, &item, NULL);
}
void protocol_send_event(const Event* evt, void* arg) {
    EventItem item { evt, arg };
    xQueueSend(event_queue, &item, 0);
}
void protocol_handle_events() {
    EventItem item;
    while (xQueueReceive(event_queue, &item, 0)) {
        item.event->run(item.arg);
    }
}
void send_alarm(ExecAlarm alarm) {
    protocol_send_event(&alarmEvent, (void*)alarm);
}
void IRAM_ATTR send_alarm_from_ISR(ExecAlarm alarm) {
    protocol_send_event_from_ISR(&alarmEvent, (void*)alarm);
}
