#include "signalk.h"
#include "psram_static.h"
#include "ais_store.h"
#include "board.h"
#include "build_config.h"
#include "device_identity.h"
#include "manager.h"
#include "midl_kinds.h"
#include "midl_live.h"
#include "net_health.h"
#include "notifications.h"
#include "psram_json.h"
#include "signalk_parser.h"
#include "source_signalk.h"
#include "net.h"

#include "storage.h"
#include <WebSocketsClient.h>
#include <HTTPClient.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <ESPmDNS.h>
#include <ArduinoJson.h>
#include <esp_attr.h>
#include <esp_heap_caps.h>
#include <esp_system.h>
#include <atomic>
#include <new>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

namespace sk {

// Last-parsed SignalK values + WS link-state. This is the SignalK parse
// accumulator and the link-state holder (it was the global sk::data). It is
// NO LONGER a cross-module source of truth: the fused, source-resolved state
// lives in boat::Snapshot, and renderers read boat::current_view(). Only
// signalk.cpp touches this, so it's file-static.
static boat::View s_parsed;

// PSRAM-allocated so the ~5 KB dynamic store never sits in scarce internal
// SRAM (see CLAUDE.md "Memory traps": large structs belong in PSRAM, never on
// a task stack or in internal .bss). Constructed once, lives for the session.
PathStore &dynamicStore() {
    static PathStore *s = nullptr;
    if (!s) {
        void *mem = heap_caps_calloc(1, sizeof(PathStore), MALLOC_CAP_SPIRAM);
        s = mem ? new (mem) PathStore() : new PathStore();  // heap fallback
    }
    return *s;
}

#ifdef DBG_PERF_COUNTERS
// Benchmark counters (read-and-reset by benchNetTake). Single-writer (WS task);
// coarse 1 Hz sampling tolerates the unlocked reads. Compiled out unless
// DBG_PERF_COUNTERS is defined (the perf/bench build).
static volatile uint32_t g_bench_ws_frames = 0;
static volatile uint32_t g_bench_ws_bytes = 0;
static volatile uint32_t g_bench_deltas = 0;
static volatile uint32_t g_bench_parse_us_total = 0;
static volatile uint32_t g_bench_parse_us_peak = 0;
static volatile int g_bench_sub_count = 0;

BenchNet benchNetTake() {
    BenchNet b{};
    b.ws_frames = g_bench_ws_frames;
    g_bench_ws_frames = 0;
    b.ws_bytes = g_bench_ws_bytes;
    g_bench_ws_bytes = 0;
    b.deltas = g_bench_deltas;
    g_bench_deltas = 0;
    b.parse_us_total = g_bench_parse_us_total;
    g_bench_parse_us_total = 0;
    b.parse_us_peak = g_bench_parse_us_peak;
    g_bench_parse_us_peak = 0;
    b.parsed = takeParsedCount();
    b.store_lookups = dynamicStore().takeLookups();
    b.store_size = dynamicStore().size();
    b.subscriptions = g_bench_sub_count;
    return b;
}
#endif  // DBG_PERF_COUNTERS

// Mutex guards mutation of `data` from the WS event task vs reads from
// UI/web. Reads should use boat::current_view(out) which takes a short
// critical section. Direct `sk::data` reads are still tolerated -
// they're 64-bit doubles that the ESP32 can corrupt under contention,
// but a torn read is just one stale frame.
static SemaphoreHandle_t s_data_mtx = nullptr;

static WebSocketsClient ws;
static String s_host = "";
static uint16_t s_port = 3000;
// Optional JWT for SignalK servers in token-security mode. Loaded
// once at setup() from NVS; updated in-place by the `sk-token` CLI
// (which then reboots so the WS reconnects with the new token).
// Stored in plain text in NVS - acceptable for a single-user marine
// device; never echoed back via /api/state or sk-status (only the
// length is exposed).
static String s_token = "";
// "auto" mode = no manual host saved -> we'll poll mDNS for
// _signalk-ws._tcp.local. and use the first record found. The user can
// pin a manual host with `sk-host manual <host>` (or the legacy `sk
// <host>`) which clears auto mode by saving a host.
static bool s_auto_mode = true;
static uint32_t s_last_discover_ms = 0;
static TaskHandle_t s_sk_task = nullptr;
static volatile bool s_running = false;
static bool s_ws_started = false;
// Diagnostic counters - how often the SK task drains ws.loop() and how
// long it spends inside. Exposed via /api/state.sk for profiling.
static volatile uint32_t s_loop_iters = 0;
static volatile uint32_t s_loop_max_us = 0;

static constexpr uint16_t DISCOVERY_PORT = 34300;
static constexpr const char *DISCOVERY_QUERY = "espdisp.signalk.discover.v1";

// ---------------------------------------------------------------------------
// Per-screen subscription manager (Slice 3).
//
// `g_active`   - the set the SK server is currently sending us deltas for.
// `g_desired`  - baseline ∪ the active screen's paths; what we WANT subscribed.
//                Written by the UI task (setDesiredPaths) under s_sub_mtx and
//                consumed by the SK task in apply_pending_subs().
// Both are ~5 KB; per CLAUDE.md they live in PSRAM (heap_caps_calloc + placement
// new, same pattern as dynamicStore()), never on a task stack and never as a
// large internal-SRAM .bss object (which would starve NimBLE).
//
// The legacy fixed list is the FULL-baseline fallback for screens we can't
// introspect (fullscreen HUDs that read sk::data directly). It is also the
// always-on baseline's superset source.
static const char *const FULL_PATHS[] = {
    "navigation.position",
    "navigation.speedOverGround",
    "navigation.speedThroughWater",
    "navigation.courseOverGroundTrue",
    "navigation.headingTrue",
    "environment.wind.angleApparent",
    "environment.wind.speedApparent",
    "environment.wind.angleTrueWater",
    "environment.wind.speedTrue",
    "environment.depth.belowTransducer",
    "environment.depth.belowKeel",
    "environment.water.temperature",
    "electrical.batteries.house.voltage",
    "electrical.batteries.house.stateOfCharge",
    "tanks.fuel.0.currentLevel",
    "tanks.freshWater.0.currentLevel",
    "navigation.courseRhumbline.crossTrackError",
    "navigation.courseRhumbline.bearingTrackTrue",
    "navigation.courseRhumbline.nextPoint.bearingTrue",
    "navigation.courseRhumbline.nextPoint.distance",
    "navigation.courseRhumbline.velocityMadeGood",
    // VMG is commonly published under performance.* (the sim/most plugins do
    // not emit the courseRhumbline alias above). Subscribe both; the parser
    // keeps them distinct: courseRhumbline -> vmg (waypoint VMG),
    // performance.* -> vmgWind (wind VMG).
    "performance.velocityMadeGood",
    // Waypoint VMG as SignalK 2.x course providers publish it (-> vmg).
    "performance.velocityMadeGoodToWaypoint",
    // Rudder angle for the steering/wind-steer rudder gauge.
    "steering.rudderAngle",
    // Polar targets (optional; from a SignalK polar plugin). The wind-steer
    // screen uses these for tack/gybe angles, falling back to empirical
    // estimates when absent.
    "performance.beatAngle",
    "performance.gybeAngle",
    "steering.autopilot.target.headingTrue",
    "steering.autopilot.state",
    "environment.current.setTrue",
    "environment.current.drift",
    // Weather / environment (coverage wave). Subscribe both humidity spellings:
    // relativeHumidity is spec-canonical, humidity the common legacy alias.
    "environment.outside.temperature",
    "environment.outside.pressure",
    "environment.outside.relativeHumidity",
    "environment.outside.humidity",
    // Attitude (roll/pitch object) + rate of turn + logs.
    "navigation.attitude",
    "navigation.rateOfTurn",
    "navigation.trip.log",
    "navigation.log",
    // Magnetic heading + variation (BUG-2: distinct from headingTrue).
    "navigation.headingMagnetic",
    "navigation.magneticVariation",
    // Battery bank detail (voltage/SOC already above).
    "electrical.batteries.house.current",
    "electrical.batteries.house.temperature",
    // Primary engine (MIDL library Engine screen binds propulsion.main.*).
    "propulsion.main.revolutions",
    "propulsion.main.temperature",
    "propulsion.main.oilPressure",
    "propulsion.main.fuel.rate",
    "propulsion.main.runTime",
    // Alarms (phase 5): the parser routes notifications.* into notif::store().
    "notifications.*",
    // Push-live: manager plugin emits this when a view is applied; the
    // onText handler triggers an immediate config fetch for our device.
    "network.yeyboats.configPush",
};

// Always-on baseline: subscribed on every screen so push-live config fetch and
// autopilot-state liveness keep working regardless of what's shown.
static const char *const BASELINE_PATHS[] = {
    "network.yeyboats.configPush",
    "steering.autopilot.state",
    // Alarms must arrive regardless of the visible screen (the banner phase
    // renders them everywhere; the beeper sounds them even sooner).
    "notifications.*",
};

// PSRAM-resident set singletons (see dynamicStore() for the exact pattern).
static SubscriptionSet &psramSet(SubscriptionSet *&slot) {
    if (!slot) {
        void *mem = heap_caps_calloc(1, sizeof(SubscriptionSet), MALLOC_CAP_SPIRAM);
        slot = mem ? new (mem) SubscriptionSet() : new SubscriptionSet();  // heap fallback
    }
    return *slot;
}
static SubscriptionSet *s_active_p = nullptr;   // SK task only
static SubscriptionSet *s_desired_p = nullptr;  // shared, guarded by s_sub_mtx
static SubscriptionSet &g_active() {
    return psramSet(s_active_p);
}
static SubscriptionSet &g_desired() {
    return psramSet(s_desired_p);
}

// Guards g_desired + the s_subs_dirty flag (UI writer vs SK reader). Separate
// from s_data_mtx so the SK task never blocks the parser hot path on it.
static SemaphoreHandle_t s_sub_mtx = nullptr;
// Atomic (not volatile): written by the UI task (setDesiredPaths) and read/
// cleared by the SK task outside s_sub_mtx; volatile does not order or
// atomicize cross-core accesses on the S3's two cores.
static std::atomic<bool> s_subs_dirty{false};
// Wall-clock of the most recent desired-set change (a screen switch).
// Asymmetric apply: ADD subscriptions almost immediately (a brief settle so a
// flurry of switches coalesces), but DEFER reductions until the screen has been
// stable for SUBS_REDUCE_STABLE_MS. Reductions force this SignalK server to
// close the WS (it does so on any unsubscribe), so deferring means browsing
// through screens never thrashes the socket; only settling on a screen pays a
// single brief reconnect to trim its subscription. A (re)connect sets the
// change time in the past so the resubscribe applies at once (data resumes).
static std::atomic<uint32_t> s_subs_change_ms{0};
static uint32_t s_last_pump_ms = 0;
static constexpr uint32_t SUBS_ADD_DEBOUNCE_MS = 300;    // settle adds briefly
static constexpr uint32_t SUBS_REDUCE_STABLE_MS = 4000;  // only reduce when settled
static constexpr uint32_t SUBS_PUMP_MIN_MS = 500;        // deferred-reduce retry cadence

static void fill_baseline(SubscriptionSet &s) {
    for (auto p : BASELINE_PATHS)
        s.add(p);
}

void fillFullPathSet(SubscriptionSet &out) {
    for (auto p : FULL_PATHS)
        out.add(p);
}

// Emit a SignalK subscribe (op="subscribe") or unsubscribe (op="unsubscribe")
// message for every path in `set`. SK-task only (owns ws.sendTXT). No-op for an
// empty set.
static void send_sub_message(const SubscriptionSet &set, bool subscribe_op) {
    if (set.size() == 0) return;
    JsonDocument doc(&yeyboats::psram_json);
    doc["context"] = "vessels.self";
    JsonArray arr = doc[subscribe_op ? "subscribe" : "unsubscribe"].to<JsonArray>();
    for (int i = 0; i < set.size(); ++i) {
        JsonObject o = arr.add<JsonObject>();
        o["path"] = set.at(i);
        if (subscribe_op) {
            o["period"] = 1000;
            o["minPeriod"] = 200;
            o["format"] = "delta";
            o["policy"] = "instant";
        }
    }
    String out;
    serializeJson(doc, out);
    ws.sendTXT(out);
}

// ---------------------------------------------------------------------------
// AIS (phase 5): a SEPARATE subscribe message with context "vessels.*" for
// the three nav paths of nearby vessels. Kept apart from the vessels.self
// subscribe so the per-screen diff/unsubscribe machinery never touches it
// (the SK server tracks subscriptions per context). Runtime-toggleable via
// `sk-ais on|off` (NVS-persisted), default ON. The parser routes non-self
// contexts into ais::store() and never into boat::View.
static bool s_ais_sub_enabled = true;
// Self identity from the server hello ("self":"vessels.urn:mrn:imo:mmsi:...").
// SK-task only (written in onText, read for DeltaSinks on the same task).
static char s_self_ctx[96] = {0};

static const char *const AIS_PATHS[] = {
    "navigation.position",
    "navigation.speedOverGround",
    "navigation.courseOverGroundTrue",
};

// SK-task only (owns ws.sendTXT). Sent once per (re)connect.
static void send_ais_subscribe() {
    if (!s_ais_sub_enabled) return;
    JsonDocument doc(&yeyboats::psram_json);
    doc["context"] = "vessels.*";
    JsonArray arr = doc["subscribe"].to<JsonArray>();
    for (auto p : AIS_PATHS) {
        JsonObject o = arr.add<JsonObject>();
        o["path"] = p;
        // AIS plot cadence: 1 Hz per target is plenty and keeps a busy
        // anchorage from flooding the WS (48-target pool, 5 Hz UI).
        o["period"] = 1000;
        o["minPeriod"] = 1000;
        o["format"] = "delta";
        o["policy"] = "instant";
    }
    String out;
    serializeJson(doc, out);
    ws.sendTXT(out);
    net::logf("[sk] ais subscribe sent (vessels.*, %u paths)",
              (unsigned)(sizeof(AIS_PATHS) / sizeof(AIS_PATHS[0])));
}

// SK-task: one wildcard unsubscribe (clears the server's whole subscription for
// our context). Used by the reduce path instead of per-path unsubscribe, which
// makes the server drop the socket. The caller re-subscribes the desired set.
static void send_unsubscribe_all() {
    JsonDocument doc(&yeyboats::psram_json);
    doc["context"] = "vessels.self";
    JsonObject o = doc["unsubscribe"].to<JsonArray>().add<JsonObject>();
    o["path"] = "*";
    String out;
    serializeJson(doc, out);
    ws.sendTXT(out);
}

// SK-task: diff g_desired vs g_active and send the incremental sub/unsub. The
// toAdd/toRemove scratch sets are static (single-task = race-free) so we never
// build ~5 KB structs on this task's 6 KB stack.
// Returns true when the desired state is fully applied (clear the dirty flag),
// false when a reduction was deferred for stability (keep retrying).
static bool apply_subscription_diff() {
    // SK-task-local, never on the stack (CLAUDE.md large-struct trap) and
    // ~5 KB each, so PSRAM rather than internal .bss (instruments#41).
    static SubscriptionSet &toAdd = *yeyboats::psram_new<SubscriptionSet>();
    static SubscriptionSet &toRemove = *yeyboats::psram_new<SubscriptionSet>();
    SubscriptionSet &active = g_active();

    // Snapshot the desired set under the mutex into a SK-task-private copy so we
    // don't hold s_sub_mtx across ws.sendTXT.
    static SubscriptionSet &desired = *yeyboats::psram_new<SubscriptionSet>();
    if (s_sub_mtx) xSemaphoreTake(s_sub_mtx, portMAX_DELAY);
    desired = g_desired();  // SubscriptionSet copy is a POD assign (~5 KB)
    if (s_sub_mtx) xSemaphoreGive(s_sub_mtx);

    diff(desired, active, toAdd, toRemove);
    if (toAdd.size() == 0 && toRemove.size() == 0) return true;

    // Additions never make the server close the socket -> apply at once so a new
    // screen's values populate immediately.
    if (toAdd.size() > 0) {
        send_sub_message(toAdd, /*subscribe_op=*/true);
        for (int i = 0; i < toAdd.size(); ++i)
            active.add(toAdd.at(i));  // active grows to the union
    }

    // Reductions: this SignalK server CLOSES the WebSocket on ANY unsubscribe
    // (per-path AND wildcard, both confirmed by soak). So only reduce once the
    // screen has been STABLE for SUBS_REDUCE_STABLE_MS — browsing through screens
    // keeps growing `active` (no disconnects) and only settling pays one brief
    // reconnect to trim. Until then, defer (stay dirty, retried by the pump).
    bool stable = (uint32_t)(millis() - s_subs_change_ms) >= SUBS_REDUCE_STABLE_MS;
    if (toRemove.size() > 0 && !stable) {
        if (toAdd.size() > 0)
            net::logf("[sk] subs +%d (active=%d; reduce -%d deferred)", toAdd.size(), active.size(),
                      toRemove.size());
        return false;  // keep s_subs_dirty: retry the reduce when settled
    }
    if (toRemove.size() > 0) {
        // The wildcard unsubscribe trips the server close; the reconnect path
        // (reset_subscriptions_on_connect) re-subscribes `desired`. We still send
        // the resubscribe here in case this server build tolerates it.
        send_unsubscribe_all();
        send_sub_message(desired, /*subscribe_op=*/true);
        active = desired;
    }
#ifdef DBG_PERF_COUNTERS
    g_bench_sub_count = active.size();
#endif
    net::logf("[sk] subs +%d -%d (active=%d)", toAdd.size(), toRemove.size(), active.size());
    return true;
}

// SK-task: pump pending subscription changes. Called from the SK loop while
// connected. Re-asserts the desired set after a (re)connect, and otherwise
// applies adds (after a brief settle) and reductions (after a longer settle).
static void pump_subscriptions() {
    if (!s_parsed.connected) return;
    if (!s_subs_dirty) return;
    uint32_t now = millis();
    if ((uint32_t)(now - s_subs_change_ms) < SUBS_ADD_DEBOUNCE_MS) return;  // settle adds
    if ((uint32_t)(now - s_last_pump_ms) < SUBS_PUMP_MIN_MS) return;        // retry cadence
    s_last_pump_ms = now;
    if (apply_subscription_diff()) s_subs_dirty = false;  // false -> reduce deferred
}

// On WS (re)connect: forget what the server had (a fresh stream subscribes
// nothing) and re-send the full desired set on the next pump.
static void reset_subscriptions_on_connect() {
    g_active().clear();
    // If the UI never published a desired set yet (early boot), seed g_desired
    // with the full legacy list so the device still gets data before the first
    // screen-change callback fires.
    if (s_sub_mtx) xSemaphoreTake(s_sub_mtx, portMAX_DELAY);
    if (g_desired().size() == 0) {
        for (auto p : FULL_PATHS)
            g_desired().add(p);
    }
    if (s_sub_mtx) xSemaphoreGive(s_sub_mtx);
    s_subs_dirty = true;
    // Apply immediately on (re)connect (bypass the debounce) so data resumes
    // without a 1.5 s delay after a WS drop.
    s_subs_change_ms = millis() - SUBS_REDUCE_STABLE_MS - 1;
}

// The active screen's paths (last setDesiredPaths) and the editor watch
// (GET /api/midl/live), both guarded by s_sub_mtx. g_desired = baseline ∪
// screen ∪ watch; screen paths go first, so a full set drops editor paths,
// never the screen's. PSRAM (~5 KB / ~2.7 KB).
static SubscriptionSet *s_screen_p = nullptr;
static bool s_screen_published = false;  // setDesiredPaths ran at least once
static SubscriptionSet &g_screen() {
    return psramSet(s_screen_p);
}
static midl::live::WatchSet &g_watch() {
    static midl::live::WatchSet &w = *yeyboats::psram_new<midl::live::WatchSet>();
    return w;
}

static bool same_set(const SubscriptionSet &a, const SubscriptionSet &b) {
    if (a.size() != b.size()) return false;
    for (int i = 0; i < a.size(); ++i)
        if (!b.has(a.at(i))) return false;
    return true;
}

// Recompute g_desired; caller holds s_sub_mtx. Marks the change for the SK
// task only when the set actually differs (`force`: a screen change always
// re-arms, like before), so the editor's 1 Hz polling never re-arms the
// reduce debounce on its own.
static void rebuild_desired_locked(bool force) {
    static SubscriptionSet &next = *yeyboats::psram_new<SubscriptionSet>();
    next.clear();
    fill_baseline(next);  // always-on paths
    const SubscriptionSet &scr = g_screen();
    for (int i = 0; i < scr.size(); ++i)
        next.add(scr.at(i));
    midl::live::WatchSet &w = g_watch();
    for (size_t i = 0; i < w.size(); ++i)
        next.add(w.at(i));
    SubscriptionSet &d = g_desired();
    if (!force && same_set(next, d)) return;
    d = next;  // POD assign, both in PSRAM
    s_subs_dirty = true;
    s_subs_change_ms = millis();  // (re)arm the debounce window
}

void setDesiredPaths(const SubscriptionSet &screenPaths) {
    if (!s_sub_mtx) s_sub_mtx = xSemaphoreCreateMutex();
    if (s_sub_mtx) xSemaphoreTake(s_sub_mtx, portMAX_DELAY);
    SubscriptionSet &scr = g_screen();
    scr.clear();
    for (int i = 0; i < screenPaths.size(); ++i)
        scr.add(screenPaths.at(i));
    s_screen_published = true;
    rebuild_desired_locked(true);
    if (s_sub_mtx) xSemaphoreGive(s_sub_mtx);
}

void editorWatch(const char *const *paths, size_t n) {
    if (!s_sub_mtx) return;  // before setup(): nothing to subscribe yet
    xSemaphoreTake(s_sub_mtx, portMAX_DELAY);
    uint32_t now = millis();
    bool changed = false;
    for (size_t i = 0; i < n; ++i)
        changed |= g_watch().touch(paths[i], now);
    // Before the UI published a screen set the desired set is the full list
    // (reset_subscriptions_on_connect); only rebuild once a screen set exists.
    if (changed && s_screen_published) rebuild_desired_locked(false);
    xSemaphoreGive(s_sub_mtx);
}

size_t editorWatchCount() {
    if (!s_sub_mtx) return 0;
    xSemaphoreTake(s_sub_mtx, portMAX_DELAY);
    size_t n = g_watch().size();
    xSemaphoreGive(s_sub_mtx);
    return n;
}

// SK task, ~1 Hz: drop editor paths not asked for in WATCH_TTL_MS.
static void editor_watch_tick() {
    static uint32_t last_ms = 0;
    uint32_t now = millis();
    if (!s_sub_mtx || (uint32_t)(now - last_ms) < 1000) return;
    last_ms = now;
    xSemaphoreTake(s_sub_mtx, portMAX_DELAY);
    if (g_watch().expire(now) && s_screen_published) rebuild_desired_locked(false);
    xSemaphoreGive(s_sub_mtx);
}

// Bounded substring search (payload may not be NUL-terminated). memchr
// skips straight to first-byte candidates so the common miss case is one
// libc scan instead of a per-offset memcmp loop.
static bool frame_contains(const uint8_t *hay, size_t n, const char *needle) {
    if (!needle || !*needle) return false;
    size_t m = strlen(needle);
    if (m > n) return false;
    const uint8_t first = (uint8_t)needle[0];
    const uint8_t *p = hay;
    const uint8_t *last = hay + (n - m);  // last valid start position
    while (p <= last) {
        const uint8_t *hit = (const uint8_t *)memchr(p, first, (size_t)(last - p) + 1);
        if (!hit) return false;
        if (memcmp(hit, needle, m) == 0) return true;
        p = hit + 1;
    }
    return false;
}

static void onText(uint8_t *payload, size_t len) {
    // Push-live: the manager plugin emits a `configPush` delta carrying this
    // device's id when a new view is applied. Seeing it (we subscribe to the
    // path) triggers an immediate config fetch instead of waiting for the
    // poll. Fast path: the (rare) "configPush" hit gates the device-id scan,
    // so ordinary deltas pay for exactly one substring scan.
    if (frame_contains(payload, len, "configPush")) {
        const char *did = device_identity::get().device_id;
        if (did && *did && frame_contains(payload, len, did)) {
            manager::request_config_fetch();
            net::logf("[sk] configPush for us -> immediate config fetch");
        }
    }
    // Capture the self identity from the server hello (first frame after
    // connect). The substring gate keeps ordinary deltas at one memchr scan;
    // hello is once-per-connect so the extra parse is negligible. Knowing
    // self is what lets the vessels.* AIS subscription coexist with the self
    // View: deltas about our own ship carry the full urn context, and the
    // parser must NOT treat them as an AIS target.
    if (s_self_ctx[0] == 0 && frame_contains(payload, len, "\"self\"")) {
        if (parseHello((const char *)payload, len, s_self_ctx, sizeof(s_self_ctx),
                       &yeyboats::psram_json)) {
            net::logf("[sk] hello self=%s", s_self_ctx);
        }
    }
    // Parse OUTSIDE s_data_mtx into an SK-task-private working View seeded
    // from the accumulator, so UI/web readers are never blocked for the
    // whole JSON parse (PERF: parse of a big delta is hundreds of us).
    // Function-static, not a stack local, per the CLAUDE.md task-stack rule;
    // race-free because onText only ever runs on the SK task.
    static boat::View work;
    if (s_data_mtx) xSemaphoreTake(s_data_mtx, portMAX_DELAY);
    work = s_parsed;
    if (s_data_mtx) xSemaphoreGive(s_data_mtx);

    // `touched` records which View fields THIS delta actually carried, so
    // ingest_signalk republishes only those - re-stamping the whole
    // accumulator would keep dead sensors "fresh" forever (BUG: per-field
    // staleness defeated). PathStore does its own locking (see path_store.h).
    boat::FieldMask touched = 0;
    // Side-channel sinks (phase 5): notifications.* -> notif::store(),
    // non-self vessel contexts -> ais::store(). Both stores do their own
    // locking; routing is always-on (the AIS flag only gates the vessels.*
    // subscription, so a server pushing unsolicited targets still lands).
    DeltaSinks sinks;
    sinks.notifications = &notif::store();
    sinks.ais = &ais::store();
    sinks.self_id = s_self_ctx[0] ? s_self_ctx : nullptr;
    sinks.now_ms = millis();
#ifdef DBG_PERF_COUNTERS
    uint32_t t0 = micros();
    int n = applyDelta((const char *)payload, len, work, &yeyboats::psram_json, &dynamicStore(),
                       &touched, &sinks);
    uint32_t dt = micros() - t0;
    g_bench_ws_frames++;
    g_bench_ws_bytes += (uint32_t)len;
    if (n > 0) g_bench_deltas += (uint32_t)n;
    g_bench_parse_us_total += dt;
    if (dt > g_bench_parse_us_peak) g_bench_parse_us_peak = dt;
#else
    int n = applyDelta((const char *)payload, len, work, &yeyboats::psram_json, &dynamicStore(),
                       &touched, &sinks);
#endif
    uint32_t now = millis();
    // Merge back under a short lock: the SK task is the only writer of
    // s_parsed's metric fields, and link-state transitions (set_connected)
    // run on this same task via onEvent, so nothing can have mutated
    // s_parsed between the snapshot above and this assign.
    if (s_data_mtx) xSemaphoreTake(s_data_mtx, portMAX_DELAY);
    s_parsed = work;
    // Always tick the WS frame timestamp: any TEXT we receive proves
    // the link is alive even if applyDelta found no value-bearing path
    // (server hello, subscription ack, envelope-only delta).
    s_parsed.wsLastFrameMs = now;
    if (n > 0) s_parsed.lastUpdateMs = now;
    if (s_data_mtx) xSemaphoreGive(s_data_mtx);
    // Ingest into the source-neutral fused model. boat::publish() does its
    // own locking; `work` is SK-task-private so no SK mutex is held across
    // the priority-resolution path. This is the sole SignalK ingest path.
    if (n > 0 && touched) boat::ingest_signalk(work, now, touched);
}

static void set_connected(bool v) {
    if (s_data_mtx) xSemaphoreTake(s_data_mtx, portMAX_DELAY);
    s_parsed.connected = v;
    if (v) {
        // Stamp the connect time and clear stale per-frame/data timestamps
        // from any prior session so the warmup window starts fresh and a
        // brief reconnect doesn't inherit multi-minute-old timestamps that
        // would instantly trip the "SIGNALK STALLED" alarm.
        s_parsed.connectedSinceMs = millis();
        s_parsed.lastUpdateMs = 0;
        s_parsed.wsLastFrameMs = 0;
    } else {
        s_parsed.connectedSinceMs = 0;
        s_parsed.lastUpdateMs = 0;
        s_parsed.wsLastFrameMs = 0;
    }
    if (s_data_mtx) xSemaphoreGive(s_data_mtx);
}

static void onEvent(WStype_t type, uint8_t *payload, size_t len) {
    switch (type) {
    case WStype_CONNECTED:
        net::logf("[sk] WS connected to %s:%u", s_host.c_str(), s_port);
        set_connected(true);
        // Re-learn self from this session's hello (server/vessel may differ).
        s_self_ctx[0] = 0;
        // Fresh stream: server is subscribed to nothing. Reset g_active and
        // mark dirty so the SK loop re-sends the current desired set.
        reset_subscriptions_on_connect();
        // AIS targets ride a separate vessels.* subscription so the
        // per-screen self-context diffing never drops it.
        send_ais_subscribe();
        break;
    case WStype_DISCONNECTED:
        net::logf("[sk] WS disconnected (target %s:%u)", s_host.c_str(), s_port);
        set_connected(false);
        break;
    case WStype_TEXT:
        onText(payload, len);
        break;
    case WStype_BIN:
        // SignalK sometimes sends binary frames for keepalive; treat
        // them as link activity but don't try to parse.
        s_parsed.wsLastFrameMs = millis();
        break;
    case WStype_PING:
        // The lib auto-replies with PONG; log at DEBUG so we can
        // verify pings are arriving without flooding INFO/WARN.
        net::logf_at(net::LOG_DEBUG, "[sk] WS ping (%u B)", (unsigned)len);
        s_parsed.wsLastFrameMs = millis();
        break;
    case WStype_PONG:
        net::logf_at(net::LOG_DEBUG, "[sk] WS pong");
        s_parsed.wsLastFrameMs = millis();
        break;
    case WStype_ERROR:
        net::logf("[sk] WS error: %.*s", (int)len, (const char *)payload);
        break;
    default:
        net::logf_at(net::LOG_DEBUG, "[sk] WS unhandled event type=%d", (int)type);
        break;
    }
}

// Implementation of boat::current_view (the boat:: wrapper is defined at the
// end of this file, outside namespace sk). Composes the visible view from
// boat::Snapshot so callers see the fused (priority-resolved, freshness-
// aware) value chosen across SignalK / NMEA-WiFi / NMEA2000, then overlays
// the live WS link-state (lastUpdateMs / connected).
void fill_current_view(boat::View &out) {
    boat::compose(out, millis());
    if (s_data_mtx) xSemaphoreTake(s_data_mtx, portMAX_DELAY);
    out.lastUpdateMs = s_parsed.lastUpdateMs;
    out.connected = s_parsed.connected;
    if (s_data_mtx) xSemaphoreGive(s_data_mtx);
}

// Backing for boat::last_update_ms() (defined at the end of this file):
// just the WS link's last value-bearing-delta timestamp, under the same
// mutex the writers use.
uint32_t link_last_update_ms() {
    if (s_data_mtx) xSemaphoreTake(s_data_mtx, portMAX_DELAY);
    uint32_t v = s_parsed.lastUpdateMs;
    if (s_data_mtx) xSemaphoreGive(s_data_mtx);
    return v;
}

// Start (or restart) the WebSocket client against the current
// s_host/s_port. Safe to call repeatedly - WebSocketsClient handles
// re-begin by closing the prior connection.
static void start_ws() {
    if (s_host.length() == 0) return;
    // Append ?token=<jwt> for SK servers in token-security mode.
    // Without a token the server may accept the connection but refuse
    // the subscribe; with one it works transparently. SK is happy with
    // either ? or & as the second separator (we already have subscribe).
    String path = "/signalk/v1/stream?subscribe=none";
    if (s_token.length()) path += "&token=" + s_token;
    ws.begin(s_host.c_str(), s_port, path.c_str());
    ws.onEvent(onEvent);
    ws.setReconnectInterval(5000);
    // ws.enableHeartbeat(pingInterval, pongTimeout, missedPongs).
    // Was (15000, 3000, 2). Live observation showed a connect/disconnect
    // flap every ~10-20s against the lab SignalK server even though
    // ss/tcpdump showed an ESTABLISHED TCP connection - the SK server's
    // WS handler doesn't always reply to PONG inside 3s under load.
    // Widen the pong window to 8s and tolerate 3 misses so a busy server
    // gets ~24s of grace before the device decides the link is dead.
    ws.enableHeartbeat(15000, 8000, 3);
    s_ws_started = true;
    net::logf("[sk] ws begin %s:%u token_len=%u", s_host.c_str(), s_port,
              (unsigned)s_token.length());
}

bool isAutoMode() {
    return s_auto_mode;
}

String targetHost() {
    return s_host;
}

uint16_t targetPort() {
    return s_port;
}

String authToken() {
    return s_token;
}

static bool probe_discovered_target(const String &host, uint16_t port) {
    WiFiClient client;
    client.setTimeout(1500);
    bool ok = client.connect(host.c_str(), port);
    if (ok) client.stop();
    net::logf("[sk] discovery probe %s:%u -> %s", host.c_str(), port, ok ? "ok" : "failed");
    return ok;
}

static bool tryUdpDiscover() {
    WiFiUDP udp;
    if (!udp.begin(0)) {
        net::logf("[sk] UDP discovery: bind failed");
        return false;
    }

    IPAddress broadcast = WiFi.localIP();
    IPAddress mask = WiFi.subnetMask();
    for (uint8_t i = 0; i < 4; ++i) {
        broadcast[i] = broadcast[i] | ~mask[i];
    }

    udp.beginPacket(broadcast, DISCOVERY_PORT);
    udp.write((const uint8_t *)DISCOVERY_QUERY, strlen(DISCOVERY_QUERY));
    udp.endPacket();
    net::logf("[sk] UDP discovery query -> %s:%u", broadcast.toString().c_str(), DISCOVERY_PORT);

    uint32_t deadline = millis() + 1500;
    while ((int32_t)(deadline - millis()) > 0) {
        int packet_size = udp.parsePacket();
        if (packet_size <= 0) {
            delay(25);
            continue;
        }
        char buf[512];
        int n = udp.read(buf, sizeof(buf) - 1);
        if (n <= 0) continue;
        buf[n] = 0;

        JsonDocument doc(&yeyboats::psram_json);
        if (deserializeJson(doc, buf) != DeserializationError::Ok) {
            net::logf("[sk] UDP discovery: ignored non-json reply");
            continue;
        }
        const char *protocol = doc["protocol"] | "";
        if (strcmp(protocol, "espdisp.signalk.discovery.v1") != 0) {
            net::logf("[sk] UDP discovery: ignored protocol=%s", protocol);
            continue;
        }
        const char *host = doc["host"] | "";
        uint16_t port = doc["port"] | 3000;
        IPAddress remote = udp.remoteIP();
        String target = host;
        if (target.length() == 0 || target == "signalk.local" || target == "auto") {
            target = remote.toString();
        }
        if (port == 0) port = 3000;
        net::logf("[sk] UDP discovered signalk at %s:%u", target.c_str(), port);
        if (!probe_discovered_target(target, port)) {
            continue;
        }
        s_host = target;
        s_port = port;
        udp.stop();
        return true;
    }

    udp.stop();
    net::logf("[sk] UDP discovery: no reply");
    return false;
}

bool tryAutoDiscover(uint32_t now_ms) {
    if (!s_auto_mode) return false;
    if (s_ws_started) return false;
    if (net::wifiState() != net::WifiState::StaUp) return false;
    // Throttle to one attempt per 15s; mDNS query is blocking ~1s.
    if (s_last_discover_ms && (now_ms - s_last_discover_ms) < 15000) return false;
    s_last_discover_ms = now_ms;
    int n = MDNS.queryService("signalk-ws", "tcp");
    if (n <= 0) {
        net::logf("[sk] mDNS: no _signalk-ws._tcp record found");
        if (!tryUdpDiscover()) return false;
        start_ws();
        return true;
    }
    String host = MDNS.hostname(0);
#if ESP_ARDUINO_VERSION_MAJOR >= 3
    IPAddress ip = MDNS.address(0);  // ESPmDNS renamed IP() -> address() in Arduino 3.x
#else
    IPAddress ip = MDNS.IP(0);
#endif
    uint16_t port = MDNS.port(0);
    if (host.length() == 0 && ip == IPAddress(0, 0, 0, 0)) return false;
    String target = ip != IPAddress(0, 0, 0, 0) ? ip.toString() : host;
    s_host = target;
    s_port = port ? port : 3000;
    net::logf("[sk] mDNS discovered signalk-ws at %s:%u (%d records)", s_host.c_str(), s_port, n);
    if (!probe_discovered_target(s_host, s_port)) {
        s_host = "";
        s_port = 3000;
        return false;
    }
    start_ws();
    return true;
}

// Dedicated SK task. Runs ws.loop() on core 0 so the synchronous
// WiFiClient::connect() (up to 5 s on a downed boat WiFi) cannot
// stall lv_timer_handler on core 1. The event callbacks (onEvent /
// onText / subscribe()) execute on this task; sk::data writes go
// through s_data_mtx and remain safe for UI/web readers.
// Auto-recovery escalation triggered by a dead WS link — both
// value-bearing deltas (lastUpdateMs) AND raw WS frames (wsLastFrameMs)
// have stopped advancing. Using wsLastFrameMs as the primary liveness
// signal prevents false recoveries on a still/anchored boat where SK
// may suppress unchanged deltas but still sends keepalive PINGs: in
// that case wsLastFrameMs advances while lastUpdateMs does not, and we
// correctly leave the connection alone.
//
// Thresholds are intentionally generous:
//   - DATA_STALE_WIFI_RECONNECT_MS (30 s): soft wifi-reconnect when
//     both ws frames AND value deltas have been silent for 30 s.
//   - DATA_STALE_WIFI_RESET_MS     (90 s): hard WiFi reset + rejoin.
//   - DATA_STALE_DEVICE_RESET_MS  (180 s): ESP.restart(). Last resort.
//
// Guarded:
//   * lastUpdateMs == 0 -> never had data (no-data/warmup) - skip.
//   * connected == false -> WS down; recovery is not our job here.
static constexpr uint32_t DATA_STALE_WIFI_RECONNECT_MS = 30000;
static constexpr uint32_t DATA_STALE_WIFI_RESET_MS = 90000;
static constexpr uint32_t DATA_STALE_DEVICE_RESET_MS = 180000;

// Boot-loop guard for the device-reset escalation: refuse to restart
// if we've already done so MAX_RECOVERY_RESTARTS times without a
// healthy uptime stretch in between. RTC_NOINIT_ATTR survives soft
// resets but reads garbage on power-on; the magic gates that.
//
// "Healthy uptime" = at the time of the next restart, millis() was
// >= RECOVERY_HEALTHY_UPTIME_MS. If we got that far the device was
// genuinely up for a while, so we reset the counter (the stall is
// new rather than a chronic re-fire).
static constexpr uint32_t RECOVERY_RTC_MAGIC = 0x52455630;  // "REV0"
static constexpr uint32_t MAX_RECOVERY_RESTARTS = 3;
static constexpr uint32_t RECOVERY_HEALTHY_UPTIME_MS = 5 * 60 * 1000;
RTC_NOINIT_ATTR static uint32_t s_rtc_recovery_magic;
RTC_NOINIT_ATTR static uint32_t s_rtc_recovery_count;
RTC_NOINIT_ATTR static uint32_t s_rtc_recovery_last_uptime_ms;

static bool s_data_recovery_wifi_reconnect_tried = false;
static bool s_data_recovery_wifi_reset_tried = false;
static uint32_t s_last_seen_update_ms = 0;

// Attempt a device reset for stall recovery. Returns true if we
// actually restarted (unreachable); false if the boot-loop guard
// refused. Caller logs accordingly.
static bool recovery_restart_or_skip(uint32_t age_ms) {
    uint32_t up = millis();
    if (s_rtc_recovery_magic != RECOVERY_RTC_MAGIC) {
        s_rtc_recovery_magic = RECOVERY_RTC_MAGIC;
        s_rtc_recovery_count = 0;
    }
    if (up >= RECOVERY_HEALTHY_UPTIME_MS) {
        // Long healthy stretch before this restart - treat as a fresh
        // first attempt rather than incrementing the rapid-fire count.
        s_rtc_recovery_count = 1;
    } else {
        s_rtc_recovery_count++;
    }
    s_rtc_recovery_last_uptime_ms = up;
    if (s_rtc_recovery_count > MAX_RECOVERY_RESTARTS) {
        net::logf_at(net::LOG_WARN,
                     "[sk] data stale %u ms but recovery-restart cap reached "
                     "(%u consecutive); NOT restarting - waiting for external recovery",
                     (unsigned)age_ms, (unsigned)s_rtc_recovery_count);
        return false;
    }
    net::logf_at(net::LOG_WARN,
                 "[sk] data stale %u ms -> ESP.restart() "
                 "(recovery attempt %u/%u, last_uptime=%u ms)",
                 (unsigned)age_ms, (unsigned)s_rtc_recovery_count, (unsigned)MAX_RECOVERY_RESTARTS,
                 (unsigned)up);
    delay(200);  // let the log line flush via UDP/BLE
    ESP.restart();
    return true;  // unreachable
}

static void check_stall_autorecover(uint32_t now_ms) {
    net_health::Inputs in{};
    if (s_data_mtx) xSemaphoreTake(s_data_mtx, portMAX_DELAY);
    in.last_update_ms = s_parsed.lastUpdateMs;
    in.ws_frame_ms = s_parsed.wsLastFrameMs;
    in.connected = s_parsed.connected;
    if (s_data_mtx) xSemaphoreGive(s_data_mtx);
    in.now_ms = now_ms;
    in.last_seen_update_ms = s_last_seen_update_ms;
    in.reconnect_tried = s_data_recovery_wifi_reconnect_tried;
    in.reset_tried = s_data_recovery_wifi_reset_tried;

    const net_health::Thresholds th{DATA_STALE_WIFI_RECONNECT_MS, DATA_STALE_WIFI_RESET_MS,
                                    DATA_STALE_DEVICE_RESET_MS};

    // Pure decision (host-tested in test_net_health); this function owns the
    // side effects + flag bookkeeping for each verdict.
    uint32_t age_ms = (in.last_update_ms > 0) ? (now_ms - in.last_update_ms) : 0;
    switch (net_health::evaluate(in, th)) {
    case net_health::Action::Idle:
        // WS down or never had data: re-arm fresh once data flows again.
        s_data_recovery_wifi_reconnect_tried = false;
        s_data_recovery_wifi_reset_tried = false;
        s_last_seen_update_ms = 0;
        return;

    case net_health::Action::Recovered:
        if (s_data_recovery_wifi_reconnect_tried || s_data_recovery_wifi_reset_tried) {
            net::logf("[sk] data recovered (lastUpdate advanced) - clearing escalation");
        }
        s_data_recovery_wifi_reconnect_tried = false;
        s_data_recovery_wifi_reset_tried = false;
        s_last_seen_update_ms = in.last_update_ms;
        return;

    case net_health::Action::Healthy:
        // WS frames recent: link alive, server just quiet. Clear escalation
        // so a brief earlier gap doesn't carry over.
        s_data_recovery_wifi_reconnect_tried = false;
        s_data_recovery_wifi_reset_tried = false;
        return;

    case net_health::Action::Hold:
        return;

    case net_health::Action::Reconnect:
        s_data_recovery_wifi_reconnect_tried = true;
        net::logf_at(net::LOG_WARN, "[sk] data stale %u ms -> wifi-reconnect (soft)",
                     (unsigned)age_ms);
        net::dispatchCommand("wifi-reconnect");
        return;

    case net_health::Action::Reset:
        s_data_recovery_wifi_reset_tried = true;
        net::logf_at(net::LOG_WARN,
                     "[sk] data stale %u ms -> WiFi reset (disconnect+erase, reassoc)",
                     (unsigned)age_ms);
        // Tear down STA fully, then let the wifi state machine rejoin.
        // True/true: wifi off + erase config. Followed by a fresh
        // dispatch so wifi-reconnect re-applies the saved network.
        WiFi.disconnect(true /*wifioff*/, true /*eraseap*/);
        delay(150);
        WiFi.mode(WIFI_STA);
        net::dispatchCommand("wifi-reconnect");
        return;

    case net_health::Action::Restart:
        // Boot-loop guarded restart. Returns false if the cap is reached; we
        // then keep the device alive and log loudly so external recovery can
        // step in. Flags reset only when lastUpdateMs advances, so we re-arm
        // the moment data flows again.
        recovery_restart_or_skip(age_ms);
        return;
    }
}

static void sk_task(void *) {
    s_running = true;
    uint32_t next_heap_log_ms = 0;
    uint32_t next_stall_check_ms = 0;
    for (;;) {
        // Try auto-discovery whenever we have no target yet.
        if (!s_ws_started) tryAutoDiscover(millis());
        uint32_t t0 = micros();
        if (s_ws_started) ws.loop();
        uint32_t dt = micros() - t0;
        s_loop_iters++;
        if (dt > s_loop_max_us) s_loop_max_us = dt;

        // Apply any pending per-screen subscription change (UI task set the
        // desired set; we diff + send sub/unsub here, on the SK task that owns
        // ws.sendTXT). Cheap no-op when nothing changed.
        editor_watch_tick();
        pump_subscriptions();

        // Forensic heap+temp watermark every 60s. Captures the slow-leak
        // trend that makes the device drop off WiFi after hours: free /
        // largest_free_block / min_ever / chip_temp_c. Cheap reads
        // (heap_caps API is a few atomic loads each). Emitted at INFO
        // so it shows up on the UDP log without an operator widening
        // the level; the lab logger keeps a rolling history.
        uint32_t now_ms = millis();
        if ((int32_t)(now_ms - next_heap_log_ms) >= 0) {
            next_heap_log_ms = now_ms + 60000;
            size_t free_int = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
            size_t largest_int =
                heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
            size_t min_ever = esp_get_minimum_free_heap_size();
            size_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
            float tC = board::chipTempC();
            net::logf("[heap] int_free=%u int_largest=%u min_ever=%u psram=%uK temp=%.1fC",
                      (unsigned)free_int, (unsigned)largest_int, (unsigned)min_ever,
                      (unsigned)(psram_free / 1024), isnan(tC) ? 0.0f : tC);
        }

        // Stall auto-recovery: sample at 5 s cadence (the escalation
        // thresholds are 60 s and 180 s so finer-grained polling buys
        // nothing). Skip while an inbound OTA is in flight - we don't
        // want a stall-driven WS restart to compete with the Update
        // class for heap.
        if ((int32_t)(now_ms - next_stall_check_ms) >= 0 && !net::otaInProgress()) {
            next_stall_check_ms = now_ms + 5000;
            check_stall_autorecover(now_ms);
            // Phase-5 store housekeeping on the same 5 s cadence: drop AIS
            // targets not heard for 6 min and alarms not re-asserted for 10
            // min (both O(pool) walks over PSRAM, microseconds).
            ais::store().age_out(now_ms);
            notif::store().expire(now_ms);
        }

        // 10 ms cadence is plenty for WS frame draining and matches what
        // the old main-loop call site achieved via the loop's delay(5).
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

void setup(const String &host, uint16_t port) {
    if (!s_data_mtx) s_data_mtx = xSemaphoreCreateMutex();
    if (!s_sub_mtx) s_sub_mtx = xSemaphoreCreateMutex();
    {
        storage::Namespace prefs("sk", true);
        s_host = String(prefs.get_string("host", host.c_str()).c_str());
        s_port = (uint16_t)prefs.get_u32("port", port);
        s_token = String(prefs.get_string("token", "").c_str());
        s_ais_sub_enabled = prefs.get_u8("ais_sub", 1) != 0;  // AIS targets default ON
    }
    // Auto mode iff no saved host. Manual mode persists across reboot
    // by virtue of a saved host being present.
    s_auto_mode = (s_host.length() == 0);
    if (s_auto_mode) {
        net::logf("[sk] auto-discovery enabled (no host saved); polling mDNS");
    } else {
        net::logf("[sk] manual target %s:%u", s_host.c_str(), s_port);
        start_ws();
    }

    if (!s_sk_task) {
        // Pin to core 0 (network/IO core). Stack 6 KB - WebSockets +
        // ArduinoJson subscribe doc need a few KB during connect.
        xTaskCreatePinnedToCore(sk_task, "sk", 6144, nullptr, 2, &s_sk_task, 0);
    }
}

void loop() {
    // No-op. SK runs on its own task (sk_task) since blocking
    // WiFiClient::connect() during reconnect was stalling the main
    // Arduino loop and starving lv_timer_handler.
}

// Stall telemetry state. Lives next to the loop counters since it
// samples them on every transition. Only mutated from the UI task
// (pollStallTelemetry caller), so no extra synchronization needed.
static bool s_prev_stalled = false;
static uint32_t s_stall_begin_ms = 0;
static uint32_t s_stall_iters_baseline = 0;

void pollStallTelemetry() {
#if YEYBOATS_ENABLE_STALL_TELEMETRY
    String status = connectionStatus();
    bool now_stalled = (status == "stalled");
    if (now_stalled == s_prev_stalled) return;

    uint32_t now = millis();

    bool connected;
    uint32_t last_update, ws_last_frame, connected_since;
    if (s_data_mtx) xSemaphoreTake(s_data_mtx, portMAX_DELAY);
    connected = s_parsed.connected;
    last_update = s_parsed.lastUpdateMs;
    ws_last_frame = s_parsed.wsLastFrameMs;
    connected_since = s_parsed.connectedSinceMs;
    if (s_data_mtx) xSemaphoreGive(s_data_mtx);

    uint32_t iters_now = s_loop_iters;
    uint32_t iters_delta = iters_now - s_stall_iters_baseline;
    s_stall_iters_baseline = iters_now;
    // Snapshot the peak without resetting it - /api/state still owns the
    // reset semantics. (loopMaxUs() resets; reading s_loop_max_us
    // directly does not.)
    uint32_t peak_us = s_loop_max_us;

    // Age helper: -1 sentinel for "never stamped" so the log line
    // distinguishes a freshly-cleared timestamp from a 0-ms-old one.
    auto age = [&](uint32_t t) -> long { return t ? (long)(now - t) : -1L; };

    // Promoted to WARN: a stall transition is exactly the "specific issue"
    // the lab logger exists to capture, so it must pass the conservative
    // default UDP filter (WARN+) without an operator first widening the
    // level. Routine [sk] traffic stays at INFO and doesn't get broadcast.
    if (now_stalled) {
        s_stall_begin_ms = now;
        float tC = board::chipTempC();
        net::logf_at(net::LOG_WARN,
                     "[sk] STALL begin connected=%d last_update_age=%ld "
                     "last_frame_age=%ld connect_age=%ld iters_delta=%u "
                     "peak_us=%u wifi=%s rssi=%d temp=%.1fC host=%s:%u",
                     (int)connected, age(last_update), age(ws_last_frame), age(connected_since),
                     (unsigned)iters_delta, (unsigned)peak_us, net::wifiStateName(), net::rssi(),
                     isnan(tC) ? 0.0f : tC, s_host.c_str(), (unsigned)s_port);
    } else {
        uint32_t dur = s_stall_begin_ms ? (now - s_stall_begin_ms) : 0;
        net::logf_at(net::LOG_WARN,
                     "[sk] STALL end after %u ms status=%s connected=%d "
                     "last_update_age=%ld last_frame_age=%ld iters_delta=%u "
                     "peak_us=%u rssi=%d",
                     (unsigned)dur, status.c_str(), (int)connected, age(last_update),
                     age(ws_last_frame), (unsigned)iters_delta, (unsigned)peak_us, net::rssi());
        s_stall_begin_ms = 0;
    }
    s_prev_stalled = now_stalled;
#endif
}

uint32_t loopIters() {
    return s_loop_iters;
}
uint32_t loopMaxUs() {
    uint32_t v = s_loop_max_us;
    s_loop_max_us = 0;
    return v;
}

bool handleSerialCommand(const String &line) {
    if (line.startsWith("sk ")) {
        String rest = line.substring(3);
        rest.trim();
        int sp = rest.indexOf(' ');
        String host = sp < 0 ? rest : rest.substring(0, sp);
        uint16_t port = sp < 0 ? 3000 : (uint16_t)rest.substring(sp + 1).toInt();
        if (port == 0) port = 3000;
        {
            storage::Namespace prefs("sk", false);
            prefs.put_string("host", host.c_str());
            prefs.put_u32("port", port);
        }
        net::logf("[sk] saved host=%s port=%u - rebooting", host.c_str(), port);
        delay(200);
        ESP.restart();
        return true;
    }
    if (line == "sk-host auto") {
        {
            storage::Namespace prefs("sk", false);
            prefs.remove("host");
            prefs.remove("port");
        }
        net::logf("[sk] auto-discovery enabled - rebooting");
        delay(200);
        ESP.restart();
        return true;
    }
    if (line.startsWith("sk-token")) {
        String rest = line.length() > 8 ? line.substring(8) : String("");
        rest.trim();
        if (rest.length() == 0) {
            // Status: never echo the token value, only its length.
            net::logf("[sk] token_len=%u", (unsigned)s_token.length());
            return true;
        }
        if (rest == "clear") {
            {
                storage::Namespace prefs("sk", false);
                prefs.remove("token");
            }
            net::logf("[sk] token cleared - rebooting");
            delay(200);
            ESP.restart();
            return true;
        }
        // Anything else is the JWT itself. Save + reboot so the WS
        // reconnects with the new credential.
        {
            storage::Namespace prefs("sk", false);
            prefs.put_string("token", rest.c_str());
        }
        net::logf("[sk] token saved (len=%u) - rebooting", (unsigned)rest.length());
        delay(200);
        ESP.restart();
        return true;
    }
    if (line == "sk-reconnect") {
        // Force the WS lib to re-begin against the current host/port +
        // token. Useful after the server's rate limiter has thrown us
        // into an internal-error retry loop the lib can't recover from
        // on its own.
        if (s_host.length() == 0) {
            net::logf("[sk] sk-reconnect: no host");
            return true;
        }
        ws.disconnect();
        s_ws_started = false;
        delay(200);
        start_ws();
        return true;
    }
    if (line.startsWith("sk-ap-state ")) {
        // PUT steering/autopilot/state per spec 16. signalk-autopilot
        // emulator accepts: "standby" / "auto" / "wind" / "track".
        String state = line.substring(12);
        state.trim();
        if (state.length() == 0) {
            net::logf("[sk] usage: sk-ap-state <standby|auto|wind|track>");
            return true;
        }
        String body = String("\"") + state + "\"";
        int rc = putValue("steering.autopilot.state", body.c_str());
        net::logf("[sk] ap state=%s -> %d", state.c_str(), rc);
        return true;
    }
    if (line.startsWith("sk-ap-adjust ")) {
        // PUT steering/autopilot/actions/adjustHeading per spec 16.
        // Value is integer degrees; emulator updates target/headingMagnetic.
        String deg = line.substring(13);
        deg.trim();
        if (deg.length() == 0) {
            net::logf("[sk] usage: sk-ap-adjust <degrees>");
            return true;
        }
        int rc = putValue("steering.autopilot.actions.adjustHeading", deg.c_str());
        net::logf("[sk] ap adjust=%s deg -> %d", deg.c_str(), rc);
        return true;
    }
    if (line == "sk-test") {
        // Plain TCP connect probe to s_host:s_port. Reports OK/FAIL so
        // we can tell apart "can't reach the server" from "WS upgrade /
        // auth refused". No WS, no HTTP - pure socket.
        if (s_host.length() == 0) {
            net::logf("[sk] sk-test: no host configured");
            return true;
        }
        WiFiClient c;
        uint32_t t0 = millis();
        bool ok = c.connect(s_host.c_str(), s_port, 4000);
        uint32_t dt = millis() - t0;
        net::logf("[sk] sk-test: %s:%u %s in %lums", s_host.c_str(), s_port, ok ? "OK" : "FAIL",
                  (unsigned long)dt);
        if (ok) c.stop();
        return true;
    }
    if (line == "sk-discover") {
        s_last_discover_ms = 0;  // unthrottle
        bool ok = tryAutoDiscover(millis());
        if (!ok) net::logf("[sk] discover: no record (or already started)");
        return true;
    }
    if (line == "sk-status") {
        net::logf("mode=%s host=%s port=%u token_len=%u connected=%d "
                  "lastUpdateAgo=%lums",
                  s_auto_mode ? "auto" : "manual", s_host.c_str(), s_port,
                  (unsigned)s_token.length(), s_parsed.connected,
                  (unsigned long)(s_parsed.lastUpdateMs ? (millis() - s_parsed.lastUpdateMs) : 0));
        // Phase-5 stores: alarm + AIS summary (function-static scratch, not a
        // stack buffer, per the small-task-stack rule; serial commands are
        // dispatched serially so this is race-free).
        static char nline[96];
        notif::status_line(nline, sizeof(nline));
        net::logf("%s ais_sub=%s ais_targets=%d self=%s", nline, s_ais_sub_enabled ? "on" : "off",
                  ais::store().count(), s_self_ctx[0] ? s_self_ctx : "?");
        return true;
    }
    if (line.startsWith("sk-ais")) {
        // Toggle the vessels.* AIS subscription (persisted; applied on the
        // next (re)connect - `sk-reconnect` applies it immediately).
        String rest = line.length() > 6 ? line.substring(6) : String("");
        rest.trim();
        if (rest == "on" || rest == "off") {
            s_ais_sub_enabled = (rest == "on");
            storage::Namespace prefs("sk", false);
            prefs.put_u8("ais_sub", s_ais_sub_enabled ? 1 : 0);
            net::logf("[sk] ais subscription %s (takes effect on reconnect)",
                      s_ais_sub_enabled ? "ON" : "OFF");
        } else {
            net::logf("[sk] ais_sub=%s targets=%d (usage: sk-ais on|off)",
                      s_ais_sub_enabled ? "on" : "off", ais::store().count());
        }
        return true;
    }
    if (line == "sk-dump") {
        net::logf("lat=%.5f lon=%.5f", s_parsed.lat, s_parsed.lon);
        net::logf("sog=%.2f m/s (%.1f kn)  cog=%.3f rad  hdg=%.3f rad", s_parsed.sog,
                  isnan(s_parsed.sog) ? 0.0 : s_parsed.sog * 1.94384, s_parsed.cogTrue,
                  s_parsed.headingTrue);
        net::logf("aws=%.2f m/s awa=%.3f rad  tws=%.2f twa=%.3f", s_parsed.aws, s_parsed.awa,
                  s_parsed.tws, s_parsed.twa);
        net::logf("depth=%.2fm  water=%.2fK  batt=%.2fV soc=%.2f", s_parsed.depth,
                  s_parsed.waterTemp, s_parsed.battVoltage, s_parsed.battSoc);
        return true;
    }
    return false;
}

int putValue(const char *path, const char *valueJson) {
    if (!path || !valueJson) return -1;
    if (s_host.length() == 0) {
        net::logf("[sk] PUT: no host configured");
        return -2;
    }
    if (WiFi.status() != WL_CONNECTED) {
        net::logf("[sk] PUT: wifi not up");
        return -3;
    }
    // Every PUT path must be a dotted SignalK path (instruments#31): callers
    // use the dotted form (signalk-server maps URL slashes to dots, so dots
    // are what it resolves anyway). Then percent-encode as defence in depth;
    // '/' is encoded too, so nothing can leave /vessels/self/.
    if (!midl::kinds::put_target_ok(path)) {
        net::logf("[sk] PUT: rejected non-SignalK path '%.40s'", path);
        return -6;
    }
    char enc[256];
    if (!midl::kinds::encode_put_path(path, enc, sizeof(enc))) {
        net::logf("[sk] PUT: path too long");
        return -5;
    }
    HTTPClient http;
    String url =
        String("http://") + s_host + ":" + String(s_port) + "/signalk/v1/api/vessels/self/" + enc;
    if (!http.begin(url)) {
        net::logf("[sk] PUT: begin failed");
        return -4;
    }
    if (s_token.length()) http.addHeader("Authorization", String("Bearer ") + s_token);
    http.addHeader("Content-Type", "application/json");
    String body = String("{\"value\":") + valueJson + "}";
    int code = http.PUT(body);
    net::logf("[sk] PUT %s = %s -> %d", path, valueJson, code);
    http.end();
    return code;
}

String connectionStatus() {
    // Snapshot under the same mutex sk_task uses to mutate these fields.
    bool connected;
    uint32_t lastUpdate;
    uint32_t connectedSince;
    uint32_t wsLastFrame;
    if (s_data_mtx) xSemaphoreTake(s_data_mtx, portMAX_DELAY);
    connected = s_parsed.connected;
    lastUpdate = s_parsed.lastUpdateMs;
    connectedSince = s_parsed.connectedSinceMs;
    wsLastFrame = s_parsed.wsLastFrameMs;
    if (s_data_mtx) xSemaphoreGive(s_data_mtx);
    return classifyStatus(connected, lastUpdate, connectedSince, wsLastFrame, millis());
}

}  // namespace sk

namespace boat {

// Single render-side entry (declared in signalk.h). Defined here because it
// needs both the fused Snapshot (boat::compose) and the SignalK WS link-state
// that lives in signalk.cpp.
void current_view(View &out) {
    sk::fill_current_view(out);
}

// Cheap link-freshness accessor (declared in boat_data.h): just the
// lastUpdateMs that current_view() would overlay, WITHOUT the full
// boat::compose() of every metric field. Used by the ui_refresh latency
// sampler, which only needs the timestamp.
uint32_t last_update_ms() {
    return sk::link_last_update_ms();
}

}  // namespace boat
