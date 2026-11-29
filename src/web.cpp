#include "gateway.h"
#include <esp_wifi.h>
#include "web_ui.h"



// web.cpp -- HTTP server: the dashboard page and the REST API.
// Runs entirely on taskWeb (one request at a time). handleRoot streams the
// static dashboard from web_ui.h; each handleApi* function serves one REST
// route (the HTTP method + path is noted above each, and registered in
// webInit). Handlers are static -- only webInit is exported.
// ---- file-private forward declarations ----
static void handleApiAll();
static void handleApiAutoHome();
static void handleApiCalibrate();
static void handleApiCalibrateStatus();
static void handleApiChar();
static void handleApiConfigGet();
static void handleApiConfigMqtt();
static void handleApiConfigRS485();
static void handleApiConfigSettings();
static void handleApiConfigWifi();
static void handleApiDeprovision();
static void handleApiDiag();
static void handleApiDiagMech();
static void handleApiDiagStatus();
static void handleApiDisplayState();
static void handleApiDisplayCells();
static void handleApiDump();
static void handleApiDumpBySN();
static void handleApiErase();
static void handleApiFactoryReset();
static void handleApiFactoryResetBySN();
static void handleApiFlapConfig();
static void handleApiProbe();
static void handleApiBus();
static void handleApiSoak();
static void handleApiSoakCancel();
static void handleApiSoakSnapshot();
static void handleApiIncidents();
static void handleApiStats();
static void handleApiModFwGet();
static void mfSendStatus();
static void handleApiModFwPut();
static void handleApiModFwRaw();
static void handleApiModFwDelete();
static void handleApiModFwStart();
static void handleApiModFwStatus();
static void handleApiModFwCancel();
static void handleApiModFwProbe();
static void handleApiSoakLog();
static void handleApiIncidentsClear();
static void handleApiSoakRollback();
static void handleApiSoakStatus();
static void handleApiBusHold();
static void handleApiBusRelease();
static void handleApiProbeStatus();
static void handleApiGoto();
static void handleApiHome();
static void handleApiHomeBySN();
static void handleApiHomeOffset();
static void handleApiIdentify();
static void handleApiIndex();
static void handleApiMaintenance();
static void handleApiMessages();
static void handleApiModules();
static void handleApiMqttTest();
static void handleApiNudge();
static void handleApiProvision();
static void handleApiQuiet();
static void handleApiQuietSchedule();
static void handleApiCompanion();
static void handleApiCompanionSettingsGet();
static void handleApiCompanionSettingsPut();
static void handleApiCompanionSettingsRaw();
static void handleApiRestoreBySN();
static void handleApiRestoreGet();
static void handleApiRestoreRun();
static void handleApiRestoreCancel();
static void handleApiRestoreBackupPut();
static void handleApiRestoreBackupRaw();
static void handleApiRestoreBackupDelete();
static void handleApiSend();
static void handleApiSendBatch();
static void handleApiCapabilities();
static void handleApiStatus();
static void handleApiText();
static void handleApiTotalSteps();
static void handleApiVersion();
static void handleApiWritePos();
static void handleFavicon();
static void handleLogo();
static void handleOptions();
static void handleRoot();
static void sendJsonError(int code, const char* msg);

/* ----------------------------------------------------------
   Web server
---------------------------------------------------------- */
static void sendJsonError(int code, const char* msg) {
  char buf[128];
  snprintf(buf, sizeof(buf), "{\"error\":\"%s\"}", msg);
  server.send(code, "application/json", buf);
}

/* Bus gates (v3.15; see bus.h). Two strengths, applied per route in webInit():
     BUSGATED(fn)      refused while the bus is EXCLUSIVE (a restore) -- every bus-touching route.
     CONTENTGATED(fn)  additionally refused while the bus is BUSY, unless the caller is this
                       gateway's own dashboard -- the display routes a content driver uses.
   Read-only routes, settings, status and the page itself are never gated, so the operator can
   always watch, cancel, or turn maintenance off. */
static bool busIsOperator() {
  // The dashboard tags every request it makes (a window.fetch wrapper in index.html). Anything
  // without the tag -- the companion, a script, Home Assistant's REST calls -- is content.
  if (server.hasHeader("X-SF-Client") && server.header("X-SF-Client") == "dashboard") return true;
  // A tag can be lost on the way here: a reverse proxy that drops unknown headers, a page
  // served from cache before the tag existed, an operator UI that does not send it. So the
  // client that TOOK the hold counts as the operator too, for as long as it holds it.
  return busOwnedByIp((uint32_t)server.client().remoteIP());
}
static void sendBusyError(const char* why) {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  char buf[160];
  snprintf(buf, sizeof(buf), "{\"error\":\"%s\",\"reason\":\"%s\",\"level\":%d,\"remaining\":%ld}",
           why, busReason(), (int)busLevel(), busRemainingSec());
  server.send(503, "application/json", buf);
}
static bool exclusiveGate() {
  if (!busExclusive()) return false;
  sendBusyError("bus is reserved"); return true;
}
static bool contentGate() {
  if (busExclusive()) { sendBusyError("bus is reserved"); return true; }
  // While a machine-run test is measuring the bus, content is refused even to the operator's
  // own dashboard: a character painted mid-run is a frame the test did not account for, and
  // it comes back as a result nobody can trust.
  if (busTestRunning()) { sendBusyError("a bus test is running -- display content is paused until it finishes"); return true; }
  if (busBusy() && !busIsOperator()) { sendBusyError("maintenance in progress -- display content is paused"); return true; }
  return false;
}
/* Homing is maintenance, not content: it paints nothing, and it is what an operator reaches
   for constantly while calibrating. A hold taken FOR that work must not block it -- which it
   did, for any client whose request tag did not reach us (issue #7). So homing is refused only
   when the bus is reserved outright, or while a machine-run test is measuring it, where one
   extra frame would spoil the result. */
static bool maintGate() {
  if (busExclusive())  { sendBusyError("bus is reserved"); return true; }
  if (busTestRunning()) { sendBusyError("a bus test is running -- homing is paused until it finishes"); return true; }
  return false;
}
#define BUSGATED(fn)     ([]() { if (exclusiveGate()) return; fn(); })
#define CONTENTGATED(fn) ([]() { if (contentGate())   return; fn(); })
#define MAINTGATED(fn)   ([]() { if (maintGate())     return; fn(); })

// -- GET /  (main dashboard)
// Browser tab icon (favicon): a split-flap tile -- two flaps, the signature
// horizontal seam with axle pivots, and a character bisected by it. Served at
// /favicon.svg and linked from each page <head>. SVG keeps it crisp at any size
// with no binary blob; single-quoted attributes let it sit in a plain C string.
const char FAVICON_SVG[] =
  "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 64 64' role='img' aria-label='Split-Flap Gateway'><defs><linearGradient id='sfTop' x1='0' y1='0' x2='0' y2='1'><stop offset='0' stop-color='#3c424c'/><stop offset='1' stop-color='#2d323b'/></linearGradient><linearGradient id='sfBot' x1='0' y1='0' x2='0' y2='1'><stop offset='0' stop-color='#272b32'/><stop offset='1' stop-color='#181b20'/></linearGradient><clipPath id='sfTile'><rect x='7' y='7' width='50' height='50' rx='10'/></clipPath></defs><rect x='7' y='8.5' width='50' height='50' rx='10' fill='#000' opacity='0.35'/><g clip-path='url(#sfTile)'><rect x='7' y='7' width='50' height='25' fill='url(#sfTop)'/><rect x='7' y='32' width='50' height='25' fill='url(#sfBot)'/><text x='32' y='46' text-anchor='middle' font-family='Arial, Helvetica, sans-serif' font-weight='700' font-size='40' fill='#f3eee3'>S</text><rect x='7' y='30.9' width='50' height='2.2' fill='#0c0d10'/><rect x='7' y='33.1' width='50' height='0.8' fill='#565c68' opacity='0.7'/></g><rect x='4.5' y='29.5' width='4' height='5' rx='1.6' fill='#0c0d10'/><rect x='55.5' y='29.5' width='4' height='5' rx='1.6' fill='#0c0d10'/><rect x='7' y='7' width='50' height='50' rx='10' fill='none' stroke='#0a0b0d' stroke-width='1'/></svg>";
// GET /favicon.svg
static void handleFavicon() {
  static const char* ETAG = "\"" __DATE__ "-" __TIME__ "\"";
  server.sendHeader("ETag", ETAG);
  server.sendHeader("Cache-Control", "no-cache");
  if (server.header("If-None-Match") == ETAG) { server.send(304, "image/svg+xml", ""); return; }
  server.send(200, "image/svg+xml", FAVICON_SVG);
}

// Web UI wordmark (header logo): the app name on a split-flap board -- the same
// two-flap tiles, seam and pivots as the favicon, one cell per character. Served
// at /logo.svg and used in <h1> in place of the title text.
const char LOGO_SVG[] =
  "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 256 44' role='img' aria-label='Split-Flap'><defs><linearGradient id='sfTop' x1='0' y1='0' x2='0' y2='1'><stop offset='0' stop-color='#3c424c'/><stop offset='1' stop-color='#2d323b'/></linearGradient><linearGradient id='sfBot' x1='0' y1='0' x2='0' y2='1'><stop offset='0' stop-color='#272b32'/><stop offset='1' stop-color='#181b20'/></linearGradient></defs><rect x='3' y='2' width='250' height='40' rx='6' fill='#000' opacity='0.30'/><clipPath id='clip1'><rect x='3' y='0' width='250' height='40' rx='6'/></clipPath><g clip-path='url(#clip1)'><rect x='3' y='0' width='250' height='20' fill='url(#sfTop)'/><rect x='3' y='20' width='250' height='20' fill='url(#sfBot)'/><rect x='27.4' y='0' width='1.2' height='40' fill='#0c0d10'/><rect x='28.6' y='0' width='0.5' height='40' fill='#454b56' opacity='0.45'/><rect x='52.4' y='0' width='1.2' height='40' fill='#0c0d10'/><rect x='53.6' y='0' width='0.5' height='40' fill='#454b56' opacity='0.45'/><rect x='77.4' y='0' width='1.2' height='40' fill='#0c0d10'/><rect x='78.6' y='0' width='0.5' height='40' fill='#454b56' opacity='0.45'/><rect x='102.4' y='0' width='1.2' height='40' fill='#0c0d10'/><rect x='103.6' y='0' width='0.5' height='40' fill='#454b56' opacity='0.45'/><rect x='127.4' y='0' width='1.2' height='40' fill='#0c0d10'/><rect x='128.6' y='0' width='0.5' height='40' fill='#454b56' opacity='0.45'/><rect x='152.4' y='0' width='1.2' height='40' fill='#0c0d10'/><rect x='153.6' y='0' width='0.5' height='40' fill='#454b56' opacity='0.45'/><rect x='177.4' y='0' width='1.2' height='40' fill='#0c0d10'/><rect x='178.6' y='0' width='0.5' height='40' fill='#454b56' opacity='0.45'/><rect x='202.4' y='0' width='1.2' height='40' fill='#0c0d10'/><rect x='203.6' y='0' width='0.5' height='40' fill='#454b56' opacity='0.45'/><rect x='227.4' y='0' width='1.2' height='40' fill='#0c0d10'/><rect x='228.6' y='0' width='0.5' height='40' fill='#454b56' opacity='0.45'/><text x='15.5' y='27.7' text-anchor='middle' font-family='Arial, Helvetica, sans-serif' font-weight='700' font-size='22' fill='#f3eee3'>S</text><text x='40.5' y='27.7' text-anchor='middle' font-family='Arial, Helvetica, sans-serif' font-weight='700' font-size='22' fill='#f3eee3'>P</text><text x='65.5' y='27.7' text-anchor='middle' font-family='Arial, Helvetica, sans-serif' font-weight='700' font-size='22' fill='#f3eee3'>L</text><text x='90.5' y='27.7' text-anchor='middle' font-family='Arial, Helvetica, sans-serif' font-weight='700' font-size='22' fill='#f3eee3'>I</text><text x='115.5' y='27.7' text-anchor='middle' font-family='Arial, Helvetica, sans-serif' font-weight='700' font-size='22' fill='#f3eee3'>T</text><text x='140.5' y='27.7' text-anchor='middle' font-family='Arial, Helvetica, sans-serif' font-weight='700' font-size='22' fill='#f3eee3'>-</text><text x='165.5' y='27.7' text-anchor='middle' font-family='Arial, Helvetica, sans-serif' font-weight='700' font-size='22' fill='#f3eee3'>F</text><text x='190.5' y='27.7' text-anchor='middle' font-family='Arial, Helvetica, sans-serif' font-weight='700' font-size='22' fill='#f3eee3'>L</text><text x='215.5' y='27.7' text-anchor='middle' font-family='Arial, Helvetica, sans-serif' font-weight='700' font-size='22' fill='#f3eee3'>A</text><text x='240.5' y='27.7' text-anchor='middle' font-family='Arial, Helvetica, sans-serif' font-weight='700' font-size='22' fill='#f3eee3'>P</text><rect x='3' y='18.9' width='250' height='2.2' fill='#0c0d10'/><rect x='3' y='21.1' width='250' height='0.8' fill='#565c68' opacity='0.7'/></g><rect x='1.2' y='17.5' width='3.6' height='5' rx='1.4' fill='#0c0d10'/><rect x='251.2' y='17.5' width='3.6' height='5' rx='1.4' fill='#0c0d10'/><rect x='3' y='0' width='250' height='40' rx='6' fill='none' stroke='#0a0b0d' stroke-width='0.8'/></svg>";
// GET /logo.svg
static void handleLogo() {
  // ETag = build time, revalidated every request (like the page and /lang). A plain 7-day
  // max-age with NO validator was a bug: when the logo changed, the browser kept serving its
  // OLD cached copy for a week -- the header text updated but the wordmark did not.
  static const char* ETAG = "\"" __DATE__ "-" __TIME__ "\"";
  server.sendHeader("ETag", ETAG);
  server.sendHeader("Cache-Control", "no-cache");
  if (server.header("If-None-Match") == ETAG) { server.send(304, "image/svg+xml", ""); return; }
  server.send(200, "image/svg+xml", LOGO_SVG);
}

// GET /lang/<code>  -- one UI translation dictionary (v3.5)
//
// The dashboard's English is the text already in the page, so English costs nothing
// and needs no request. Every other language is a gzipped JSON dict generated into
// web_ui.h by tools/build_ui.py, and the browser fetches only the one it needs.
//
// Content-Encoding: gzip is correct HERE (and wrong for /api/companion/settings): these
// bytes are a *transfer encoding* of JSON that the browser transparently inflates before
// the page's fetch().json() ever sees it. The companion blob is the opposite -- there the
// gzip IS the payload, which is why that endpoint must not claim the header.
//
// One route is registered per language in webInit(), so an unknown code simply 404s.
static void handleLang(size_t idx) {
  const UiLang& L = UI_LANGS[idx];
  wdgWebMs = millis();
  server.client().setConnectionTimeout(3000);
  server.sendHeader("Access-Control-Allow-Origin", "*");
  // Dictionaries live in the firmware image, so they change only on reflash -- the same
  // ETag as the page busts them at exactly the right moment.
  static const char* LANG_ETAG = "\"" __DATE__ "-" __TIME__ "\"";
  server.sendHeader("ETag", LANG_ETAG);
  server.sendHeader("Cache-Control", "no-cache");
  if (server.header("If-None-Match") == LANG_ETAG) { server.send(304, "application/json", ""); return; }
  server.sendHeader("Content-Encoding", "gzip");
  server.setContentLength(L.len);
  server.send(200, "application/json", "");
  server.sendContent_P((PGM_P)L.gz, L.len);
  wdgWebMs = millis();
}

// GET /
static void handleRoot() {
  wdgWebMs = millis();
  // Cap per-write blocking so a stalled browser cannot wedge taskWeb. This must be
  // setConnectionTimeout(): NetworkClient keeps its own `_timeout` (which is what seeds
  // SO_SNDTIMEO) and does NOT override Stream::setTimeout().
  server.client().setConnectionTimeout(3000);   // 3s per socket write
  // The page is baked into the firmware, so its bytes change only when the firmware
  // is rebuilt -- and every rebuild changes __TIME__. Serve it with that as an ETag
  // and honour If-None-Match: navigating away and back then costs a tiny 304 instead
  // of re-downloading the page, while a reflash still busts the cache and delivers
  // the new UI.
  static const char* PAGE_ETAG = "\"" __DATE__ "-" __TIME__ "\"";
  server.sendHeader("ETag", PAGE_ETAG);
  server.sendHeader("Cache-Control", "no-cache");   // revalidate, but cheaply (304)
  if (server.header("If-None-Match") == PAGE_ETAG) { server.send(304, "text/html", ""); return; }
  // The page is stored GZIPPED and sent as one body with its length up front (v4.4). It used to
  // be 173 KB of raw markup streamed in 1 KB chunks -- ~170 chunks, three socket writes each --
  // and on a slow link that took 2-20 s, every one of them with the one-connection server
  // unable to answer anything else: the dashboard's own polls queued behind its own page. It is
  // ~49 KB now, in one write. The firmware version used to be spliced into the stream at a
  // {FWVER} token, which is the only reason the page was not compressed; the page now reads the
  // version from /api/config, which it loads anyway.
  server.sendHeader("Content-Encoding", "gzip");
  server.send_P(200, "text/html", (PGM_P)PAGE_GZ, PAGE_GZ_LEN);
  wdgWebMs = millis();
}

// GET /api/rs485/messages
static void handleApiMessages() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.client().setConnectionTimeout(1500);
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "application/json", "");
  // Streamed, not one String: the ring now keeps whole frames (768 B), and a full ring of
  // those escapes to ~150 KB. Each chunk also feeds the web watchdog, as the module list does.
  ringDrain([](const char* c) { server.sendContent(c); wdgWebMs = millis(); });
  server.sendContent("");
}

// POST /api/rs485/send
static void handleApiSend() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
    sendJsonError(400, "Bad JSON"); return;
  }
  const char* d = doc["data"] | "";
  bool raw = doc["raw"] | false;   // optional: send verbatim, bypassing sanitization
  uint8_t outBuf[TX_MAX_BYTES];
  size_t  outLen = min(strlen(d), (size_t)TX_MAX_BYTES);
  memcpy(outBuf, d, outLen);
  if (!outLen) { sendJsonError(400, "Empty data"); return; }
  { char cd[MSG_MAX_BYTES]; snprintf(cd, sizeof(cd), "send %s", d);
    ringPushCommand('R', cd); }   // one 'REST' row, then the TX frame below
  rs485Send(outBuf, outLen, raw);
  // `rate` is the rate the UART was at, which is the rate the frame went out at. This
  // endpoint never changes it: a raw m*B... leaves the gateway where it is, and the modules
  // come back by themselves when their ten-second trial runs out (busrate.h).
  char resp[96];
  snprintf(resp, sizeof(resp), "{\"ok\":true,\"bytes\":%zu,\"raw\":%s,\"rate\":%lu}",
           outLen, raw ? "true" : "false", (unsigned long)busUartRate());
  server.send(200, "application/json", resp);
}

// POST /api/rs485/batch  (v3.0) -- send many frames in one request.
// Body: {"frames":["m00-A\n","m01-B\n",...], "step_ms":15}. Each frame is sent
// normalized (like /api/rs485/send); an optional step_ms paces the cascade
// device-side. Lets the companion draw a whole animated page in ONE HTTP call
// instead of one request per module. Caps keep the request bounded and the web
// watchdog fed.
static void handleApiSendBatch() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
    sendJsonError(400, "Bad JSON"); return;
  }
  JsonArray frames = doc["frames"].as<JsonArray>();
  if (frames.isNull()) { sendJsonError(400, "'frames' array required"); return; }
  int step = doc["step_ms"] | 0;
  if (step < 0)  step = 0;
  if (step > STEP_MS_MAX) step = STEP_MS_MAX;   // same cap as the stored default (v3.13)
  // One 'REST' row marking the batch, just above the TX frames it produces.
  { char cd[48]; snprintf(cd, sizeof(cd), "batch %u frames, step=%dms",
      (unsigned)frames.size(), step); ringPushCommand('R', cd); }
  int sent = 0;
  uint32_t due = rs485PaceStart((uint32_t)step);   // now, or after whatever is still queued
  for (JsonVariant v : frames) {
    if (sent >= 512) break;          // bound the batch
    const char* f = v.as<const char*>();
    if (!f || !*f) continue;
    uint8_t outBuf[TX_MAX_BYTES];
    size_t outLen = min(strlen(f), (size_t)TX_MAX_BYTES);
    memcpy(outBuf, f, outLen);
    // Pace by SCHEDULING, never by delay(): this handler runs on taskWeb, and blocking it
    // freezes the one-connection HTTP server (and piles up concurrent sockets). taskRS485
    // sends each frame when due. step==0, an over-long frame, or a full queue -> send now.
    if (step > 0 && rs485SendScheduled(outBuf, outLen, due)) {
      due += (uint32_t)step;
    } else {
      rs485Send(outBuf, outLen, false);
    }
    sent++;
    wdgWebMs = millis();             // this loop is now fast, but stay watchdog-safe
  }
  char resp[48];
  snprintf(resp, sizeof(resp), "{\"ok\":true,\"sent\":%d}", sent);
  server.send(200, "application/json", resp);
}

// GET /api/flap/modules
// Streamed with chunked transfer + a small per-module stack buffer instead of
// building one large heap String. This avoids the alloc/free of a multi-KB
// String on every poll (the UI polls this every few seconds), which was a
// meaningful contributor to long-run heap fragmentation. The sfMutex is taken
// only briefly to snapshot each entry -- never held across the (potentially
// blocking) sendContent network write, which could otherwise stall taskRS485.
static void handleApiModules() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  // setConnectionTimeout(), NOT setTimeout(): NetworkClient declares its own `_timeout`
  // (which is what seeds SO_SNDTIMEO) and does NOT override Stream::setTimeout(), so
  // setTimeout() sets the *read* timeout and caps nothing. See the note in the send
  // loop below: on a large wall the sum of these writes is what trips the watchdog.
  server.client().setConnectionTimeout(1500);
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "application/json", "");
  server.sendContent("[");

  // Emit modules sorted by ID so the grid is always ordered (newly provisioned
  // modules slot into place instead of appearing at the end). Build a sorted
  // index order under the lock first; unprovisioned entries (id==255) naturally
  // sort to the end. Then snapshot+send each entry, re-checking under the lock.
  static uint8_t order[MAX_MODULES];
  int count = 0;
  xSemaphoreTake(sfMutex, portMAX_DELAY);
  count = sfModuleCount;
  for (int i = 0; i < count; i++) order[i] = (uint8_t)i;
  // Insertion sort the index array by the modules' IDs (stable, small N).
  for (int a = 1; a < count; a++) {
    uint8_t key = order[a];
    uint8_t keyId = sfModules[key].id;
    int b = a - 1;
    while (b >= 0 && sfModules[order[b]].id > keyId) { order[b + 1] = order[b]; b--; }
    order[b + 1] = key;
  }
  xSemaphoreGive(sfMutex);

  // Coalesce modules into MSS-sized chunks instead of one socket write per module.
  //
  // This was one sendContent() per module, and on a large wall that is a watchdog
  // reboot waiting to happen: each write can block for SO_SNDTIMEO (3 s, the
  // NetworkClient default) if the browser stalls or half-closes, and NOTHING in the
  // loop fed wdgWebMs. 41 modules x 3 s = 123 s, past loop()'s 120 s web-stall
  // threshold -> "STALL: Web=0" -> reboot. Below ~40 modules the sum stays under the
  // threshold, which is the only reason this never fired on a small bus.
  //
  // Three things fix it: bound each write (setConnectionTimeout below), feed the
  // watchdog per flush, and stop early if the peer has gone away.
  char   batch[1400];   // ~1436-byte lwIP MSS: one chunk maps to one TCP segment
  size_t bl      = 0;
  int    emitted = 0;
  for (int k = 0; k < count; k++) {
    int idx = order[k];
    // Snapshot this entry under the lock, then release before formatting/sending.
    SFModule m;
    bool valid = false;
    xSemaphoreTake(sfMutex, portMAX_DELAY);
    if (idx < sfModuleCount) { m = sfModules[idx]; valid = true; }
    xSemaphoreGive(sfMutex);
    if (!valid) continue;   // list shrank (prune/deprovision) mid-iteration

    // Tracked flap char is one wire byte; report what it SHOWS, as JSON-safe UTF-8 -- the
    // symbol for a symbol letter, '"' for the double-quote flap. (A reel is reported raw
    // elsewhere; this field is the glyph on the front of the module.)
    char flapBuf[8] = {0};
    if (m.flapChar && isFlapByte((uint8_t)m.flapChar))
      flapShownToJson((uint8_t)m.flapChar, flapBuf, sizeof(flapBuf));
    char obj[312];
    int on = snprintf(obj, sizeof(obj),
      "%s{\"id\":%d,\"sn\":\"%s\",\"provisioned\":%s,\"acked\":%s,\"flapIndex\":%d,"
      "\"flapChar\":\"%s\",\"fwVersion\":\"%s\",\"board\":%u,\"busRate\":%lu,\"lastSeen\":%lu,"
      "\"lastSeenEpoch\":%lu,\"dupSuspect\":%s}",
      emitted ? "," : "", (int)m.id, m.serialNum, m.provisioned ? "true" : "false",
      m.acked ? "true" : "false",
      m.flapIndex, flapBuf, m.fwVersion, (unsigned)m.board, (unsigned long)m.busRate,
      m.lastSeen, m.lastSeenEpoch,
      m.dupSuspect ? "true" : "false");
    if (on < 0) on = 0;
    if (on > (int)sizeof(obj) - 1) on = (int)sizeof(obj) - 1;   // snprintf truncated

    if (bl + (size_t)on >= sizeof(batch)) {   // flush before it overflows
      batch[bl] = 0;                          // sendContent() strlen()s its argument
      server.sendContent(batch);
      bl = 0;
      wdgWebMs = millis();                    // the SUM of the writes is what trips it
      // A client that vanished mid-response cannot be finished; every remaining write
      // would just burn its full send timeout. Stop rather than hold taskWeb hostage.
      if (!server.client().connected()) return;
    }
    memcpy(batch + bl, obj, (size_t)on); bl += (size_t)on;
    emitted++;
  }
  if (bl) { batch[bl] = 0; server.sendContent(batch); wdgWebMs = millis(); }
  server.sendContent("]");
  server.sendContent("");   // terminate the chunked response
}

// GET /api/display/state -- the data behind the visual "display wall". Returns
// the configured grid dimensions plus the character each cell is showing. Cells
// are addressed by module ID mapped left-to-right, top-to-bottom (cell index =
// row*cols + col == module id), matching how text is distributed across modules.
// A cell shows: the tracked character if known, "?" if the module exists but its
// char is unknown (e.g. after a home or index-set), or null if no module has
// that id. Kept small so the UI can poll it cheaply.
static void handleApiDisplayState() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  int rows = cfg.gridRows < 1 ? 1 : cfg.gridRows;
  int cols = cfg.gridCols < 1 ? 1 : cfg.gridCols;
  int cells = rows * cols;
  // cellChar: 0 = no module at this id, 1 = module present but char unknown,
  // otherwise the printable character. Filled under the mutex, JSON built after.
  static char cellChar[64 * 64];   // matches the 64x64 grid cap enforced in settings
  if (cells > (int)sizeof(cellChar)) cells = sizeof(cellChar);
  memset(cellChar, 0, cells);
  // Primary source: the last flap byte transmitted to each grid cell, so the wall
  // mirrors EVERYTHING the gateway sent -- provisioned or not, and independent of
  // the module registry (which only tracks provisioned ids).
  for (int i = 0; i < cells && i < (int)sizeof(gWallChars); i++) {
    uint8_t wc = (uint8_t)gWallChars[i];
    if (wc && isFlapByte(wc)) cellChar[i] = (char)wc;
  }
  // A provisioned module that hasn't been sent a character yet still reads as
  // present ("?") rather than empty.
  xSemaphoreTake(sfMutex, portMAX_DELAY);
  for (int i = 0; i < sfModuleCount; i++) {
    const SFModule& m = sfModules[i];
    if (m.provisioned && m.id < cells && cellChar[m.id] == 0) cellChar[m.id] = 1;
  }
  xSemaphoreGive(sfMutex);

  // Stream the response (chunked) from the static cellChar snapshot rather than
  // building a multi-KB heap String for a frequently-polled endpoint. The mutex
  // was already released above, so nothing is held across these network writes.
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "application/json", "");
  char head[48];
  snprintf(head, sizeof(head), "{\"rows\":%d,\"cols\":%d,\"cells\":[", rows, cols);
  server.sendContent(head);
  // Emit cells in batches to keep the number of tiny network writes down.
  char batch[256]; size_t bl = 0;
  for (int i = 0; i < cells; i++) {
    char cellBuf[12]; int cn;
    char c = cellChar[i];
    if (c == 0)       cn = snprintf(cellBuf, sizeof(cellBuf), "%snull", i ? "," : "");
    else if (c == 1)  cn = snprintf(cellBuf, sizeof(cellBuf), "%s\"?\"", i ? "," : "");
    else {
      // The wire byte -> the glyph the module is showing, as JSON-safe UTF-8 (handles
      // euro/accented glyphs, the symbol flaps and the double-quote flap).
      char u[8]; flapShownToJson((uint8_t)c, u, sizeof(u));
      cn = snprintf(cellBuf, sizeof(cellBuf), "%s\"%s\"", i ? "," : "", u);
    }
    if (cn < 0) cn = 0;
    if (bl + (size_t)cn >= sizeof(batch)) {
      batch[bl] = 0;                 // sendContent() strlen()s its argument: terminate BEFORE the
      server.sendContent(batch);     // flush, or stale bytes past bl leak into the JSON (v3.12.1)
      bl = 0;
    }
    memcpy(batch + bl, cellBuf, cn); bl += cn;
  }
  if (bl) { batch[bl] = 0; server.sendContent(batch); }
  server.sendContent("]}");
  server.sendContent("");   // terminate the chunked response
}

// POST /api/flap/char   {"id":5,"char":"A"}   id=-1 for broadcast
static void handleApiChar() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
    sendJsonError(400, "Bad JSON"); return;
  }
  int id = doc["id"] | -1;
  const char* ch = doc["char"] | "";
  if (!ch[0]) { sendJsonError(400, "Missing char"); return; }
  // `ch` is UTF-8: a euro/accented glyph is multi-byte. Transcode to a single
  // Windows-1252 byte and display the first character (see charset.h).
  char enc[8];
  utf8ToFlap(ch, enc, sizeof(enc));
  if (!enc[0]) { sendJsonError(400, "Unsupported character"); return; }
  sfSendChar(id, enc[0]);
  server.send(200, "application/json", "{\"ok\":true}");
}

// POST /api/flap/index  {"id":5,"index":3}
static void handleApiIndex() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
    sendJsonError(400, "Bad JSON"); return;
  }
  int id  = doc["id"]    | -1;
  int idx = doc["index"] | -1;
  if (idx < 0 || idx >= 64) { sendJsonError(400, "Invalid index (0-63)"); return; }
  DBG("[API] show index %d on module %d\n", idx, id);
  sfSendIndex(id, idx);
  server.send(200, "application/json", "{\"ok\":true}");
}

// POST /api/flap/text   {"text":"HELLO","start":0}
static void handleApiText() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
    sendJsonError(400, "Bad JSON"); return;
  }
  const char* text = doc["text"] | "";
  int start = doc["start"] | 0;
  if (!text[0]) { sendJsonError(400, "Empty text"); return; }
  sfSendText(start, text, false);
  // `chars` is MODULES written, not bytes of UTF-8: a euro sign, an accented letter and a
  // symbol flap are each one flap however many bytes they arrived as. (It counted bytes until
  // 4.1 -- "A♥B" answered 5.)
  char enc[SF_MAX_FLAPS * 4 + 1];
  size_t written = utf8ToFlap(text, enc, sizeof(enc));
  char resp[64];
  snprintf(resp, sizeof(resp), "{\"ok\":true,\"chars\":%zu}", written);
  server.send(200, "application/json", resp);
}

// POST /api/flap/home   {"id":5}  or  {"id":-1}
static void handleApiHome() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
    sendJsonError(400, "Bad JSON"); return;
  }
  int id = doc["id"] | -1;
  DBG("[API] home module %d\n", id);
  sfHome(id);
  server.send(200, "application/json", "{\"ok\":true}");
}

// POST /api/flap/calibrate  {"id":5}
// Starts an asynchronous calibration. Sends m<id>c and returns immediately so
// the single-threaded web server stays responsive while the reel physically
// measures a revolution (~6.5s, up to 15s). The module replies m<id>:<steps>,
// captured in sfParseResponse; the UI polls /api/flap/calibrate/status for the
// result. The module saves the measured value to its own EEPROM as part of
// calibration. A broadcast (id<0) is fire-and-forget.
static void handleApiCalibrate() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
    sendJsonError(400, "Bad JSON"); return;
  }
  int id = doc["id"] | -1;
  DBG("[API] calibrate module %d\n", id);

  // Broadcast: no single reply to wait for.
  if (id < 0) {
    sfCalibrate(id);
    server.send(200, "application/json", "{\"ok\":true,\"broadcast\":true}");
    return;
  }

  // Reject a second start while one is already running for a different module;
  // re-starting the same module is allowed (re-arms the capture).
  if (gCalib.jobActive && gCalib.jobId != id) {
    char busy[96];
    snprintf(busy, sizeof(busy),
      "{\"ok\":false,\"error\":\"calibration already running for module %d\"}",
      gCalib.jobId);
    server.send(409, "application/json", busy);
    return;
  }

  busHold("calibration", BUS_BUSY, 25000);   // the reel measures a revolution (~6-15 s)
  // Arm the capture slot and the job, then send the calibrate command.
  gCalib.steps       = 0;
  gCalib.ts   = 0;
  gCalib.waitId      = id;
  gCalib.jobActive   = true;
  gCalib.jobId       = id;
  gCalib.jobSteps    = -1;
  gCalib.jobDeadline = millis() + 15000;
  sfCalibrate(id);

  char out[64];
  snprintf(out, sizeof(out), "{\"ok\":true,\"started\":true,\"id\":%d}", id);
  server.send(200, "application/json", out);
}

// POST /api/flap/diag {id}
// First step of the self-diagnostics run (firmware v26+). Captures the instant
// 'Q' stats snapshot synchronously (returned inline as `q`) and starts the 'T'
// Hall self-test, which drives the motor ~2 revolutions. The UI polls
// /api/flap/diag/status for the Hall result, then calls /api/flap/diag/mech to
// run the mechanical test. T and M share one async job (one motor test at a time).
static void handleApiDiag() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
    sendJsonError(400, "Bad JSON"); return;
  }
  int id = doc["id"] | -1;
  if (id < 0 || id > 254) { sendJsonError(400, "valid id required"); return; }
  DBG("[API] diagnostics module %d (Q + Hall)\n", id);

  if (gProbe.active || gSoak.active) { sendJsonError(409, "a bus probe or soak is running -- wait for it to finish"); return; }
  // Reject if a motor test is already running for a different module.
  if (gDiag.jobActive && gDiag.jobId != id) {
    char busy[96];
    snprintf(busy, sizeof(busy),
      "{\"ok\":false,\"error\":\"diagnostics already running for module %d\"}",
      gDiag.jobId);
    server.send(409, "application/json", busy);
    return;
  }

  // 1) Instant stats snapshot ('Q') -- captured synchronously (no motor).
  bool qok = sfSendAndCaptureQ(id, 1500);

  // 2) Hall self-test ('T') -- motor-driven (~2 revolutions). Arm the capture +
  //    shared job, fire the command, and return immediately.
  gDiag.t.ts         = 0;
  gDiag.t.code       = -1;
  gDiag.t.waitId     = id;
  busHold("diagnostics", BUS_BUSY, 150000);   // T ~20 s, M up to ~80 s at 20 rotations
  gDiag.jobActive   = true;
  gDiag.jobId       = id;
  gDiag.jobKind     = 'T';
  gDiag.jobDeadline = millis() + 35000UL;
  char tframe[16];
  snprintf(tframe, sizeof(tframe), "m%dT\n", id);
  rs485SendStr(tframe);

  char out[200];
  if (qok) {
    snprintf(out, sizeof(out),
      "{\"ok\":true,\"started\":true,\"id\":%d,"
      "\"q\":{\"resetCause\":%d,\"bootCount\":%d,\"vcc\":%d,\"eepromOk\":%d,\"curIndex\":%d,"
      "\"rxOverflows\":%d,\"bcastSent\":%d,\"bcastLate\":%d,\"crcErrors\":%d}}",
      id, gDiag.q.reset, gDiag.q.boot, gDiag.q.vcc, gDiag.q.ee, gDiag.q.cur,
      gDiag.q.rxOv, gDiag.q.bcSent, gDiag.q.bcLate, gDiag.q.crcErr);
  } else {
    snprintf(out, sizeof(out), "{\"ok\":true,\"started\":true,\"id\":%d,\"q\":null}", id);
  }
  server.send(200, "application/json", out);
}

// POST /api/flap/diag/mech {id}
// Second motor test of the run: the mechanical self-test ('M'), which spins the
// motor ~6 revolutions. Called by the UI after the Hall test completes. Result
// is polled from /api/flap/diag/status.
static void handleApiDiagMech() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
    sendJsonError(400, "Bad JSON"); return;
  }
  int id = doc["id"] | -1;
  if (id < 0 || id > 254) { sendJsonError(400, "valid id required"); return; }

  // Optional rotation count (firmware v29+). Absent -> bare 'm<id>M' (module
  // default of 5). Present -> 'm<id>M<n>' with n clamped to [5,20]; the module
  // re-clamps too. The motor time scales with n, so the job deadline does too.
  bool haveRevs = doc["revs"].is<int>();
  int  revs     = haveRevs ? (int)doc["revs"] : 5;
  if (revs < 5)  revs = 5;
  if (revs > 20) revs = 20;
  DBG("[API] diagnostics module %d (mechanical, %s%d revs)\n",
      id, haveRevs ? "" : "default ", revs);

  if (gDiag.jobActive && gDiag.jobId != id) {
    char busy[96];
    snprintf(busy, sizeof(busy),
      "{\"ok\":false,\"error\":\"diagnostics already running for module %d\"}",
      gDiag.jobId);
    server.send(409, "application/json", busy);
    return;
  }

  gDiag.m.ts         = 0;
  gDiag.m.code       = -1;
  gDiag.m.revs[0]    = 0;
  gDiag.m.waitId     = id;
  busHold("diagnostics", BUS_BUSY, 150000);   // T ~20 s, M up to ~80 s at 20 rotations
  gDiag.jobActive   = true;
  gDiag.jobId       = id;
  gDiag.jobKind     = 'M';
  // ~20s/rev worst-case bound plus headroom (5 revs -> 130s, 20 revs -> 430s).
  gDiag.jobDeadline = millis() + 30000UL + (unsigned long)revs * 20000UL;
  char mframe[20];
  if (haveRevs) snprintf(mframe, sizeof(mframe), "m%dM%d\n", id, revs);
  else          snprintf(mframe, sizeof(mframe), "m%dM\n", id);
  rs485SendStr(mframe);

  char out[64];
  snprintf(out, sizeof(out), "{\"ok\":true,\"started\":true,\"id\":%d,\"revs\":%d}", id, revs);
  server.send(200, "application/json", out);
}

// GET /api/flap/diag/status
// Poll target for the active async motor test (Hall 'T' or mechanical 'M').
//   {"ok":true,"state":"idle"}
//   {"ok":true,"state":"pending","kind":"hall"|"mech","id":N}
//   {"ok":true,"state":"done","kind":"hall","id":N,"code":C,"rising":..,"active":..,"falling":..}
//   {"ok":true,"state":"done","kind":"mech","id":N,"code":C,"min":..,"max":..,
//        "spreadTenths":..,"gateActive":..,"gateSpan":..,"magWidth":..,"revs":"r1,r2,..."}
//   {"ok":true,"state":"timeout","kind":...,"id":N}
static void handleApiDiagStatus() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  char out[460];
  if (gDiag.jobActive) {
    char kind = gDiag.jobKind;
    bool ready = (kind == 'T') ? (gDiag.t.ts != 0) : (gDiag.m.ts != 0);
    if (ready) {
      gDiag.jobActive = false;
      if (kind == 'T') {
        gDiag.t.waitId = -1;
        snprintf(out, sizeof(out),
          "{\"ok\":true,\"state\":\"done\",\"kind\":\"hall\",\"id\":%d,"
          "\"code\":%d,\"rising\":%d,\"active\":%d,\"falling\":%d}",
          gDiag.jobId, gDiag.t.code, gDiag.t.rising, gDiag.t.active, gDiag.t.falling);
      } else {
        gDiag.m.waitId = -1;
        snprintf(out, sizeof(out),
          "{\"ok\":true,\"state\":\"done\",\"kind\":\"mech\",\"id\":%d,"
          "\"code\":%d,\"min\":%d,\"max\":%d,\"spreadTenths\":%d,"
          "\"gateActive\":%d,\"gateSpan\":%d,\"magWidth\":%d,\"revs\":\"%s\"}",
          gDiag.jobId, gDiag.m.code, gDiag.m.minVal, gDiag.m.maxVal, gDiag.m.spread,
          gDiag.m.gateActive, gDiag.m.gateSpan, gDiag.m.magWidth, gDiag.m.revs);
      }
      server.send(200, "application/json", out);
      return;
    }
    if ((long)(millis() - gDiag.jobDeadline) >= 0) {
      gDiag.jobActive = false;
      gDiag.t.waitId = -1;
      gDiag.m.waitId = -1;
      snprintf(out, sizeof(out), "{\"ok\":true,\"state\":\"timeout\",\"kind\":\"%s\",\"id\":%d}",
               (kind == 'T') ? "hall" : "mech", gDiag.jobId);
      server.send(200, "application/json", out);
      return;
    }
    snprintf(out, sizeof(out), "{\"ok\":true,\"state\":\"pending\",\"kind\":\"%s\",\"id\":%d}",
             (kind == 'T') ? "hall" : "mech", gDiag.jobId);
    server.send(200, "application/json", out);
    return;
  }
  server.send(200, "application/json", "{\"ok\":true,\"state\":\"idle\"}");
}

// GET /api/flap/calibrate/status
// Poll target for the async calibration job. Reports one of:
//   {"ok":true,"state":"idle"}                          no job has run
//   {"ok":true,"state":"pending","id":N}                still measuring
//   {"ok":true,"state":"done","id":N,"stepsPerRev":S}   result ready
//   {"ok":true,"state":"timeout","id":N}                no reply within window
// The "done"/"timeout" result latches until the next start (or until read), so
// a poll that arrives right after completion still sees it.
static void handleApiCalibrateStatus() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  char out[96];

  if (gCalib.jobActive) {
    // Capture arrives via sfParseResponse setting gCalib.ts.
    if (gCalib.ts != 0) {
      gCalib.jobSteps  = gCalib.steps;
      gCalib.jobActive = false;
      gCalib.waitId    = -1;
      snprintf(out, sizeof(out),
        "{\"ok\":true,\"state\":\"done\",\"id\":%d,\"stepsPerRev\":%d}",
        gCalib.jobId, gCalib.jobSteps);
      server.send(200, "application/json", out);
      return;
    }
    if ((long)(millis() - gCalib.jobDeadline) >= 0) {
      gCalib.jobActive = false;
      gCalib.waitId    = -1;
      snprintf(out, sizeof(out),
        "{\"ok\":true,\"state\":\"timeout\",\"id\":%d}", gCalib.jobId);
      server.send(200, "application/json", out);
      return;
    }
    snprintf(out, sizeof(out),
      "{\"ok\":true,\"state\":\"pending\",\"id\":%d}", gCalib.jobId);
    server.send(200, "application/json", out);
    return;
  }

  // No active job. If a result was latched from the last run, report it once.
  if (gCalib.jobSteps >= 0) {
    snprintf(out, sizeof(out),
      "{\"ok\":true,\"state\":\"done\",\"id\":%d,\"stepsPerRev\":%d}",
      gCalib.jobId, gCalib.jobSteps);
    gCalib.jobSteps = -1;   // consume the latched result
    server.send(200, "application/json", out);
    return;
  }
  server.send(200, "application/json", "{\"ok\":true,\"state\":\"idle\"}");
}

// POST /api/flap/version  {"id":5}
static void handleApiVersion() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
    sendJsonError(400, "Bad JSON"); return;
  }
  int id = doc["id"] | -1;
  DBG("[API] version query module %d\n", id);
  if (id < 0 || id > 254) { sendJsonError(400, "id required (0-254)"); return; }
  if (gProbe.active || gSoak.active) { sendJsonError(409, "a bus probe or soak is running -- wait for it to finish"); return; }

  // Send a direct version query and wait for a fresh reply. The window scales
  // mildly with id (broadcast-stagger headroom); a direct query usually answers
  // in ~35-70ms now that the newline collision is fixed (see sfQueryVersion).
  char          fwVer[8]     = "";
  char          sn[21]       = "";
  unsigned long repLastSeen  = 0;
  unsigned long waitMs   = 500UL + (unsigned long)(id > 25 ? 25 : id) * 100UL;
  bool gotReply = sfSendVersionAndWait(id, waitMs, fwVer, sizeof(fwVer),
                                       sn, sizeof(sn), &repLastSeen);

  if (gotReply) {
    char out[128];
    snprintf(out, sizeof(out),
             "{\"ok\":true,\"id\":%d,\"ver\":\"%s\",\"sn\":\"%s\",\"stale\":false,\"lastSeen\":%lu}",
             id, fwVer, sn, repLastSeen);
    DBG("[API] version response: id=%d ver=%s sn=%s\n", id, fwVer, sn);
    server.send(200, "application/json", out);
  } else {
    // Timed out -- check if we already have a cached version from before
    char cachedVer[8] = "";
    char cachedSn[21] = "";
    int           cachedId      = -1;
    unsigned long cachedLastSeen = 0;
    xSemaphoreTake(sfMutex, portMAX_DELAY);
    SFModule* mc = sfFindById((uint8_t)id);
    if (mc && mc->fwVersion[0]) {
      strlcpy(cachedVer, mc->fwVersion, sizeof(cachedVer));
      strlcpy(cachedSn,  mc->serialNum, sizeof(cachedSn));
      cachedId      = mc->id;
      cachedLastSeen = mc->lastSeen;
    } else if (mc) {
      // Known module, no cached version yet, and this query timed out. Do NOT
      // stamp any sentinel: a direct version query is reliable now that the
      // newline-collision is fixed, so a timeout here is a transient miss (bus
      // busy, momentary contention), not evidence the module lacks the command.
      // Return what we have (id/sn) and let the next poll re-query.
      strlcpy(cachedSn,  mc->serialNum, sizeof(cachedSn));
      cachedId      = mc->id;
      cachedLastSeen = mc->lastSeen;
    }
    xSemaphoreGive(sfMutex);
    if (cachedId >= 0) {
      // Return stale cached data
      char out[160];
      snprintf(out, sizeof(out),
               "{\"ok\":true,\"id\":%d,\"ver\":\"%s\",\"sn\":\"%s\",\"stale\":true,\"lastSeen\":%lu}",
               cachedId, cachedVer, cachedSn, cachedLastSeen);
      DBG("[API] version timeout for module %d -- returning stale data: ver=%s\n", id, cachedVer);
      server.send(200, "application/json", out);
    } else {
      DBG("[API] version query timeout for module %d (no cached data)\n", id);
      server.send(200, "application/json",
                  "{\"ok\":false,\"error\":\"no response from module\"}");
    }
  }
}

// POST /api/flap/provision  {"sn":"AABBCC...","id":5}
static void handleApiProvision() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
    sendJsonError(400, "Bad JSON"); return;
  }
  const char* sn = doc["sn"] | "";
  int newId = doc["id"] | -1;
  if (!sn[0] || newId < 0) { sendJsonError(400, "sn and id required"); return; }
  // A module that is not provisioned listens at 9600 and nowhere else (busrate.h). The
  // supervisor brings a fast wall there as soon as it knows of one; until it has, say so
  // rather than send an assignment the module cannot hear.
  if (busUartRate() != 9600 || busRateBusy()) {
    sendJsonError(409, "the bus is being brought to 9600 for the new module -- try again in a few seconds");
    return;
  }
  busHold("provisioning", BUS_BUSY, 15000);   // the module restarts; keep content off it meanwhile
  sfProvision(sn, newId);
  server.send(200, "application/json", "{\"ok\":true}");
}

// POST /api/flap/deprovision  {"id":5} or {"id":-1} for all
static void handleApiDeprovision() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
    sendJsonError(400, "Bad JSON"); return;
  }
  int id = doc["id"] | -999;
  if (id == -999) { sendJsonError(400, "id required"); return; }
  DBG("[API] deprovision module %d\n", id);
  sfDeprovision(id);
  server.send(200, "application/json", "{\"ok\":true}");
}

// POST /api/flap/homebysn  {"sn":"AABBCC..."}
static void handleApiHomeBySN() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
    sendJsonError(400, "Bad JSON"); return;
  }
  const char* sn = doc["sn"] | "";
  if (!sn[0]) { sendJsonError(400, "sn required"); return; }
  DBG("[API] home by SN %s\n", sn);
  sfHomeBySN(sn);
  server.send(200, "application/json", "{\"ok\":true}");
}

/* ----------------------------------------------------------
   GET /api/capabilities -- what this wall can actually show
   ----------------------------------------------------------
   One call, made once when a client connects, that answers "what characters can this display
   show?" without the client having to know what kind of gateway it is talking to. The Matrix
   Portal gateway answers the same question at the same URL with the same shape; there the wall
   is drawn and every cell shares one reel, so its answer is always uniform. Here the wall is
   real: every module owns its reel, firmware v31 lets each be told a DIFFERENT one, and so the
   honest answer can be several sets at once.

     union    every character SOME module can show. "Can this wall show a Z anywhere?"
     common   every character EVERY module can show. "Can I lay this text across arbitrary
              cells?" -- and on a mixed wall these genuinely differ. If module 1 has A-Z and
              module 2 has 0-9, the union is A-Z0-9 and the common set is EMPTY: the wall
              cannot show "HI42" wherever it likes, and only `common` says so.
     sets     each DISTINCT reel once, with the ids that use it. A uniform wall is one entry
              and one range -- a few hundred bytes however big the wall -- and a mixed wall
              costs one entry per genuinely different reel, which is the information rather
              than a repetition of it.

   TWO TRANSLATIONS, because the wire is not the repertoire.
     * r o y g b p w are the seven COLOUR flaps, not letters. They are reported under "colors",
       by name, and kept out of the character union -- a client that read them as letters would
       believe a classic reel can show a lowercase w.
     * 'q' is not the letter q. The classic reel has no lowercase, so its char map borrowed that
       byte for the DOUBLE-QUOTE flap. It is reported as '"', which is what the flap shows.
   Both translations are exactly what sfSendChar() does when it resolves a frame, so what this
   endpoint promises is what the wall will actually do.                                        */
static const char* const CAP_COLOUR_NAMES[7] = {
  "red", "orange", "yellow", "green", "blue", "purple", "white"   // in FLAP_COLOUR_CODES order
};

// A BUFFERED writer for the response below.
//
// server.sendContent() is one HTTP chunk and one TCP write. Streaming a repertoire a CHARACTER
// at a time -- the obvious way to write it, and what this did at first -- sends 57 characters as
// 57 chunks of one byte, each waiting on its own round-trip. On the Matrix Portal gateway, whose
// reel is four times longer, the same mistake took FIVE SECONDS to deliver 1.6 KB while
// /api/status delivered 465 bytes in twenty milliseconds. Time-to-first-byte was 11 ms
// throughout: none of it was the computing. It was the writing.
//
// So: accumulate, and flush a kilobyte at a time.
static char   capBuf[1024];
static size_t capLen = 0;

// The per-request scratch, in PSRAM. See the note in handleApiCapabilities().
struct CapScratch {
  char          reel[MAX_MODULES][SF_MAX_FLAPS + 1];   // one reel per module id (~16.6 KB)
  uint8_t       ids[MAX_MODULES];
  FlapSetSource src[MAX_MODULES];
  bool          done[MAX_MODULES];
  uint8_t       share[MAX_MODULES];
};
static CapScratch* capScratch = NULL;

static void capFlush() {
  if (!capLen) return;
  capBuf[capLen] = 0;
  server.sendContent(capBuf);
  capLen = 0;
  wdgWebMs = millis();
}
static void capPut(const char* str) {
  size_t n = strlen(str);
  if (capLen + n >= sizeof(capBuf) - 1) capFlush();
  if (n >= sizeof(capBuf) - 1) { server.sendContent(str); return; }   // never truncate a caller
  memcpy(capBuf + capLen, str, n);
  capLen += n;
}

// A byte map as a JSON string body, in reel order (ASCII, then the high bytes). Bytes go in as
// the wire holds them and come out as what a client SEES: a symbol letter becomes its symbol,
// so `h` never leaves this gateway looking like a lowercase h. (capFoldReel has already turned
// the double-quote flap's 'q' into '"', which flapShownToJson escapes for the JSON string.)
static void capPutMap(const bool* map) {
  for (int b = 0x20; b < 256; b++) {
    if (!map[b]) continue;
    char one[12];
    flapShownToJson((uint8_t)b, one, sizeof(one));
    capPut(one);
  }
}

static void handleApiCapabilities() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.client().setConnectionTimeout(1500);

  // Snapshot the wall under the lock -- one reel per module, plus where it came from -- and do
  // every byte of the work below OUTSIDE it. taskRS485 must not wait on a socket write.
  //
  // The snapshot is ~19 KB (a 65-byte reel per module id), and it lives in PSRAM. It was static
  // internal RAM at first, and that was not a style preference: it took free heap from 145 KB to
  // 96 KB, and the next web OTA upload ran the heap down to EIGHT HUNDRED BYTES and reset the
  // board mid-flash. An endpoint nobody calls twice a day must not stand between this gateway and
  // its own firmware updates. Allocated on first use, never freed -- the monitor ring, the MQTT
  // queue and the registry itself are in PSRAM for the same reason.
  if (!capScratch) {
    capScratch = (CapScratch*) psramAlloc("capabilities scratch", sizeof(CapScratch));
    if (!capScratch) { sendJsonError(503, "out of memory"); return; }
  }
  char          (*reel)[SF_MAX_FLAPS + 1] = capScratch->reel;
  uint8_t*       ids                      = capScratch->ids;
  FlapSetSource* src                      = capScratch->src;
  int n = 0;
  if (sfMutex && xSemaphoreTake(sfMutex, portMAX_DELAY) == pdTRUE) {
    for (int i = 0; i < sfModuleCount && n < MAX_MODULES; i++) {
      const SFModule& m = sfModules[i];
      if (!m.provisioned) continue;
      ids[n] = m.id;
      src[n] = sfFlapSetOf(m, reel[n]);
      n++;
    }
    xSemaphoreGive(sfMutex);
  }

  bool uni[256] = {false}, com[256] = {false};
  bool anyKnown = false, uniform = true;
  const char* firstReel = NULL;
  for (int i = 0; i < n; i++) {
    if (src[i] == FLAPSET_UNKNOWN) { uniform = false; continue; }   // no reel: nothing to fold
    capFoldReel(reel[i], uni, com, !anyKnown);
    if (!anyKnown) firstReel = reel[i];
    else if (strcmp(firstReel, reel[i]) != 0) uniform = false;
    anyKnown = true;
  }
  if (!anyKnown) { memset(com, 0, sizeof(com)); uniform = false; }

  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "application/json", "");
  capLen = 0;
  char head[256];
  snprintf(head, sizeof(head),
           "{\"product\":\"%s\",\"fw\":\"%s\",\"api\":\"%s\","
           "\"grid\":{\"rows\":%d,\"cols\":%d},\"modules\":%d,\"maxFlaps\":%d,",
           PRODUCT_NAME, FW_VERSION, API_VERSION, cfg.gridRows, cfg.gridCols, n, SF_MAX_FLAPS);
  capPut(head);

  // The colour flaps the wall actually HAS. A custom 40-flap reel with no colour codes in it
  // reports none, and that is not a technicality -- asking such a module for red would hang the
  // display on a flap that does not exist.
  capPut("\"colors\":[");
  { bool firstC = true;
    for (int c = 0; FLAP_COLOUR_CODES[c]; c++) {
      bool have = false;
      for (int i = 0; i < n && !have; i++)
        if (src[i] != FLAPSET_UNKNOWN && strchr(reel[i], FLAP_COLOUR_CODES[c])) have = true;
      if (!have) continue;
      char one[16];
      snprintf(one, sizeof(one), "%s\"%s\"", firstC ? "" : ",", CAP_COLOUR_NAMES[c]);
      capPut(one);
      firstC = false;
    } }
  capPut("],");

  // The SYMBOL flaps some reel is printed with, by name -- `colors`' counterpart, and a union
  // for the same reason: it answers "is there a heart anywhere on this wall". The names are the
  // companion's own pictograph names, so a client already speaking to a Matrix wall knows them.
  { int idx[FLAP_SYM_COUNT];
    int np = capPictographs(uni, idx, FLAP_SYM_COUNT);
    capPut("\"pictographs\":[");
    for (int i = 0; i < np; i++) {
      char one[26];
      snprintf(one, sizeof(one), "%s\"%s\"", i ? "," : "", FLAP_SYMBOLS[idx[i]].name);
      capPut(one);
    }
    capPut("],"); }

  // `spelling` -- for every character whose byte on the WIRE differs from the character itself,
  // the byte to send on the raw paths (/api/rs485/send, MQTT <prefix>/send). The six symbols are
  // always listed: that is a contract a client can code against whatever this wall happens to be
  // printed with. '"' joins them only when the wall's reels borrow 'q' for it and none prints
  // '"' directly -- when reels disagree there is no single answer, so the entry is left out.
  capPut("\"spelling\":{");
  { for (int i = 0; i < FLAP_SYM_COUNT; i++) {
      char sym[8] = ""; size_t sl = flapShownToUtf8((uint8_t)FLAP_SYMBOLS[i].code, sym); sym[sl] = 0;
      char one[24];
      snprintf(one, sizeof(one), "%s\"%s\":\"%c\"", i ? "," : "", sym, FLAP_SYMBOLS[i].code);
      capPut(one);
    }
    bool anyBorrowedQ = false, anyPrintedQuote = false;
    for (int i = 0; i < n; i++) {
      if (src[i] == FLAPSET_UNKNOWN) continue;
      if (strchr(reel[i], 'q'))  anyBorrowedQ    = true;
      if (strchr(reel[i], '"'))  anyPrintedQuote = true;
    }
    if (capQuoteSpelling(anyBorrowedQ, anyPrintedQuote)) capPut(",\"\\\"\":\"q\"");
  }
  capPut("},");

  char mid[48];
  snprintf(mid, sizeof(mid), "\"charset\":{\"uniform\":%s,\"union\":\"", uniform ? "true" : "false");
  capPut(mid);
  capPutMap(uni);
  capPut("\",\"common\":\"");
  capPutMap(com);
  capPut("\",\"assumed\":[");
  { bool f1 = true;
    for (int i = 0; i < n; i++) {
      if (src[i] != FLAPSET_ASSUMED) continue;
      char one[8]; snprintf(one, sizeof(one), "%s%u", f1 ? "" : ",", (unsigned)ids[i]);
      capPut(one); f1 = false;
    } }
  capPut("],\"unknown\":[");
  { bool f2 = true;
    for (int i = 0; i < n; i++) {
      if (src[i] != FLAPSET_UNKNOWN) continue;
      char one[8]; snprintf(one, sizeof(one), "%s%u", f2 ? "" : ",", (unsigned)ids[i]);
      capPut(one); f2 = false;
    } }
  capPut("]},\"sets\":[");

  // Each DISTINCT reel once, with the ids that carry it as a compact range list ("0-44,50").
  // This is what keeps the response small: 45 modules with one reel between them is one entry,
  // not 45 copies of the same 64 characters.
  wdgWebMs = millis();
  bool*    done  = capScratch->done;         // PSRAM, with the rest of the scratch
  uint8_t* share = capScratch->share;        // the ids carrying the reel being emitted
  memset(done, 0, MAX_MODULES * sizeof(bool));
  bool firstSet = true;
  for (int i = 0; i < n; i++) {
    if (done[i] || src[i] == FLAPSET_UNKNOWN) continue;

    // Everyone with this exact reel, in id order (the snapshot is already in id order).
    int k = 0;
    for (int j = i; j < n; j++) {
      if (done[j] || src[j] == FLAPSET_UNKNOWN) continue;
      if (strcmp(reel[j], reel[i]) != 0)          continue;
      done[j] = true;
      share[k++] = ids[j];
    }

    // Where this GROUP's reel came from. A group is modules that carry the SAME characters, and
    // they need not have come by them the same way: on a real wall, a v31 module that reports the
    // default reel lands in the same group as the pre-v31 modules whose default is only assumed.
    // Calling that group "assumed" understates what module 13 actually told us, and calling it
    // "reported" would claim the others told us something they cannot say. It is "mixed", and
    // charset.assumed remains the per-module truth.
    bool anyRep = false, anyAsm = false;
    for (int j = 0; j < k; j++) {
      for (int q = 0; q < n; q++) {
        if (ids[q] != share[j]) continue;
        if (src[q] == FLAPSET_REPORTED) anyRep = true;
        if (src[q] == FLAPSET_ASSUMED)  anyAsm = true;
      }
    }
    const char* how = (anyRep && anyAsm) ? "mixed" : (anyRep ? "reported" : "assumed");

    char one[SF_MAX_FLAPS + 96];
    snprintf(one, sizeof(one), "%s{\"flaps\":%d,\"source\":\"%s\",\"chars\":\"",
             firstSet ? "" : ",", (int)strlen(reel[i]), how);
    capPut(one);
    // The reel VERBATIM -- the byte order a module addresses by INDEX, colour codes and all.
    // The union above is a repertoire; this is the reel itself, because a client setting a flap
    // by index needs the positions, not the alphabet.
    { char esc[SF_MAX_FLAPS * 3 + 1];
      flapToJsonUtf8(reel[i], strlen(reel[i]), esc, sizeof(esc), 0);
      capPut(esc); }
    capPut("\",\"modules\":\"");
    { // capRangeList compresses runs, so it needs share[] in ASCENDING id order -- but sfModules
      // (and so ids[]/share[]) is in registration order, which after churn or a staggered boot
      // can be scattered. Sort first, or the "ranges" come out wrong. Insertion sort: k is small.
      for (int a = 1; a < k; a++) {
        uint8_t v = share[a]; int b = a - 1;
        while (b >= 0 && share[b] > v) { share[b + 1] = share[b]; b--; }
        share[b + 1] = v;
      }
      // Sized for the worst case so it can never truncate and silently drop ids: even an all-
      // singletons group is at most MAX_MODULES entries of "255," (4 bytes). A 128-byte buffer
      // dropped real ids once a group's compressed list passed ~127 bytes.
      static char ranges[MAX_MODULES * 4 + 1];
      capRangeList(share, k, ranges, sizeof(ranges));
      capPut(ranges); }
    capPut("\"}");
    firstSet = false;
    wdgWebMs = millis();
  }
  capPut("],");

  // How the wall MOVES. "mechanical" with the worst-case settle time: a module's full
  // revolution takes up to ~4 s, and a frame can send any flap anywhere. A client uses this
  // to decide what update rates are honest (a ticking seconds field is not) — and it is a
  // fact about MOTION, stated directly, so nobody has to infer it from which endpoints exist.
  // The Matrix Portal gateway answers the same key with kind "drawn" and its flip duration.
  capPut("\"motion\":{\"kind\":\"mechanical\",\"settleMs\":4000},");

  // What the wall can DO, not just show, so a client reads this instead of sniffing the
  // firmware version and guessing.
  // "symbols" means: the symbol flaps are translated at every edge -- charset.union/common
  // report the symbols themselves, `pictographs` names the ones this wall carries, and
  // `spelling` gives the byte for each. NOT "pictographs": on the Matrix Gateway that token
  // means all fourteen of them, and a client reads it that way.
  capPut("\"features\":[\"colors\",\"index\",\"batch\",\"quiet\",\"maintenance\","
         "\"ha\",\"ota\",\"flapconfig\",\"symbols\"]}");
  capFlush();                 // the body -- everything above is still sitting in capBuf
  server.sendContent("");     // the terminating chunk
}

/* POST /api/display/cells -- set a row of cells in ONE call, the same contract the Matrix
 * Portal gateway answers, so a client (the companion) can drive both walls through a single
 * display endpoint instead of this wall's batch/char path and the Matrix's cells path. It is
 * the "show this" half whose "what can you show" half is GET /api/capabilities.
 *
 * Body: { "start": 0, "step_ms": 15, "cells": [ {ch|color|blank|skip}, ... ] }
 *   start     first module id the cells land on (default 0). id = start + position.
 *   step_ms   0..100, paces the cascade -- SCHEDULED on taskRS485, never a delay() here (a
 *             blocking wait would freeze the one-connection HTTP server; see the batch API).
 *   cells     one per module, left to right, each exactly one of:
 *               {"ch":"A"}        a character. Lowercase folds to uppercase, '"' reaches the
 *                                 reel's double-quote flap, accents pass through; the MODULE
 *                                 resolves the byte against its own reel.
 *               {"color":"red"}   a colour flap, NAMED: red orange yellow green blue purple white
 *               {"blank":true}    home the module
 *               {"skip":true}     leave the module alone
 *
 * LENIENT, and that is the one real difference from the Matrix's strict form. This wall's
 * modules each carry their OWN 64-flap reel and can differ, so "can this be shown" is per
 * module and may not even be known yet -- a cell that cannot be shown is SKIPPED, not a 400
 * that discards the whole row. The response reports sent vs skipped so a caller that wants
 * precision can consult /api/capabilities first. Structural errors (bad JSON, no cells) still
 * 400.
 *
 * Sent BY CHARACTER (m<id>-<char>), not by index like the Matrix: index N names a different
 * glyph on a module with a different reel, whereas the byte lets each module map it against its
 * own reel. Same JSON in, hardware-appropriate frame out.
 */
static void handleApiDisplayCells() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
    sendJsonError(400, "Bad JSON"); return;
  }
  JsonArray cells = doc["cells"].as<JsonArray>();
  if (cells.isNull()) { sendJsonError(400, "'cells' array required"); return; }
  int start = doc["start"] | 0;
  if (start < 0 || start > 254) { sendJsonError(400, "'start' must be 0..254"); return; }
  int step = doc["step_ms"] | 0;
  if (step < 0)  step = 0;
  if (step > STEP_MS_MAX) step = STEP_MS_MAX;

  { char cd[48]; snprintf(cd, sizeof(cd), "cells from id %d, step=%dms", start, step);
    ringPushCommand('R', cd); }

  int n = 0, sent = 0, skipped = 0;
  uint32_t due = rs485PaceStart((uint32_t)step);
  for (JsonObjectConst c : cells) {
    int id = start + n;
    if (id > 254) break;            // ran off the addressable range; stop counting here
    n++;

    char frame[24];
    int  flen = 0;

    if (c["skip"].is<bool>() && c["skip"].as<bool>()) {
      skipped++; continue;                                   // leave the module as it is
    } else if (c["blank"].is<bool>() && c["blank"].as<bool>()) {
      flen = snprintf(frame, sizeof(frame), "m%dh\n", id);   // home
    } else if (c["color"].is<const char*>()) {
      const char* name = c["color"].as<const char*>();
      int ci = -1;
      for (int k = 0; k < 7; k++)
        if (name && strcasecmp(name, CAP_COLOUR_NAMES[k]) == 0) { ci = k; break; }
      if (ci < 0) { skipped++; continue; }                   // unknown colour name: lenient skip
      flen = snprintf(frame, sizeof(frame), "m%d-%c\n", id, FLAP_COLOUR_CODES[ci]);
    } else if (c["ch"].is<const char*>()) {
      const char* ch = c["ch"].as<const char*>();
      char enc[8];
      utf8ToFlap(ch ? ch : "", enc, sizeof(enc));            // UTF-8 -> CP1252 byte or symbol code
      uint8_t in = (uint8_t)enc[0];
      uint8_t b;
      int si = flapSymFromInternal(in);
      if (si >= 0) {
        // A symbol flap. This endpoint's contract is lenient, not approximate: a module whose
        // reel the gateway KNOWS and which has no heart printed on it is skipped, rather than
        // shown the stand-in a text path would use. The caller asked for a heart.
        char reel[SF_MAX_FLAPS + 1];
        bool known = sfReelOf(id, reel);
        if (known && !strchr(reel, FLAP_SYMBOLS[si].code)) { skipped++; continue; }
        b = (uint8_t)FLAP_SYMBOLS[si].code;
      } else {
        b = in ? sfResolveFor(id, in) : 0;                   // per module: '"' needs its reel
      }
      if (!b) { skipped++; continue; }                       // no showable glyph: lenient skip
      flen = snprintf(frame, sizeof(frame), "m%d-%c\n", id, b);
    } else {
      skipped++; continue;                                   // malformed cell: lenient skip
    }

    // Pace by SCHEDULING (like the batch API). step==0 or a full queue -> send now.
    if (step > 0 && rs485SendScheduled((const uint8_t*)frame, (size_t)flen, due)) {
      due += (uint32_t)step;
    } else {
      rs485Send((const uint8_t*)frame, (size_t)flen, false);
    }
    sent++;
    wdgWebMs = millis();
  }

  char resp[80];
  snprintf(resp, sizeof(resp),
           "{\"ok\":true,\"cells\":%d,\"sent\":%d,\"skipped\":%d}", n, sent, skipped);
  server.send(200, "application/json", resp);
}

// GET /api/status
static void handleApiStatus() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  // Use snprintf to avoid JsonDocument heap allocation (called every 3s by browser)
  char rtcBuf[24]; rtcFormatTime(rtcBuf, sizeof(rtcBuf));
  IPAddress lip = WiFi.localIP(), aip = WiFi.softAPIP();
  // Per-task minimum-ever free stack (bytes). A value trending toward 0 is an
  // early warning of the stack-canary crash class.
  unsigned stk485 = hTaskRS485 ? uxTaskGetStackHighWaterMark(hTaskRS485) : 0;
  unsigned stkWeb = hTaskWeb   ? uxTaskGetStackHighWaterMark(hTaskWeb)   : 0;
  unsigned stkNet = hTaskNet   ? uxTaskGetStackHighWaterMark(hTaskNet)   : 0;
  unsigned stkOta = hTaskOTA   ? uxTaskGetStackHighWaterMark(hTaskOTA)   : 0;
  unsigned stkRtc = hTaskRTC   ? uxTaskGetStackHighWaterMark(hTaskRTC)   : 0;
  // The transient workers too (0 when not running). A soak that reboots the board is a stack
  // question first, and these are the only numbers that answer it from outside.
  unsigned stkSoak  = sfSoakStackFree();
  unsigned stkProbe = sfProbeStackFree();
  // v3.0: seconds since the companion last checked in (-1 = never / deregistered)
  long compAge = gCompanionSeenMs ? (long)((millis() - gCompanionSeenMs) / 1000UL) : -1;
  char rst[112];                       // v3.12: {"state","done","total","startsIn"}
  char bst[96];                        // v3.15: {"level","reason","remaining"}
  snprintf(bst, sizeof(bst), "{\"level\":%d,\"reason\":\"%s\",\"remaining\":%ld}",
           (int)busLevel(), busReason(), busRemainingSec());
  restoreStatusJson(rst, sizeof(rst), false);
  // ESP.getSketchSize() is not a lookup: it runs esp_image_verify() over the running image,
  // which reads and SHA-256-hashes all ~1.6 MB of it -- about 170 ms of this task, on an
  // endpoint every open dashboard polls every three seconds, on a server that handles one
  // request at a time. The image cannot change while it is running, so it is measured once.
  static uint32_t sketchBytes = 0, sketchSlot = 0;
  if (!sketchBytes) { sketchBytes = ESP.getSketchSize(); sketchSlot = ESP.getFreeSketchSpace(); }
  // The radio link, because "the dashboard is slow" is a link problem as often as a firmware
  // one and until now nothing could tell the two apart from outside.
  const bool staUp = (WiFi.status() == WL_CONNECTED);
  wifi_ps_type_t psMode = WIFI_PS_NONE;      // 0 = radio always on, 1/2 = modem sleep
  esp_wifi_get_ps(&psMode);
  char bssid[20] = "";
  if (staUp) { const uint8_t* b = WiFi.BSSID();
               if (b) snprintf(bssid, sizeof(bssid), "%02x:%02x:%02x:%02x:%02x:%02x", b[0],b[1],b[2],b[3],b[4],b[5]); }
  char out[1400];
  snprintf(out, sizeof(out),
    "{\"uptime\":%lu,\"rx\":%lu,\"tx\":%lu,\"baud\":%lu,\"busRate\":%lu,\"uartRate\":%lu,\"rateParked\":%s,"
    "\"rssi\":%d,\"channel\":%d,\"bssid\":\"%s\",\"ps\":%d,"
    "\"wifi\":%s,\"ip\":\"%d.%d.%d.%d\",\"apip\":\"%d.%d.%d.%d\","
    "\"heap\":%u,\"minheap\":%u,\"psram\":{\"size\":%u,\"free\":%u},"
    "\"flash\":{\"sketch\":%u,\"free\":%u},\"mqtt\":%s,\"modules\":%d,"
    "\"reset\":\"%s\",\"stk\":{\"rs485\":%u,\"web\":%u,\"net\":%u,\"ota\":%u,\"rtc\":%u,\"soak\":%u,\"probe\":%u},"
    "\"time\":\"%s\",\"ntpSynced\":%s,\"maint\":%s,\"quiet\":%s,"
    "\"companion\":{\"status\":\"%s\",\"age\":%ld},\"restore\":%s,"
    "\"bus\":{\"rejects\":%lu,\"dropped\":%lu,\"dropBytes\":%lu,\"maxLen\":%lu,"
    "\"crcOk\":%lu,\"crcFail\":%lu,\"lock\":%s}}",
    millis()/1000, rxCount, txCount, cfg.rs485Baud,
    cfg.rs485Baud, (unsigned long)busUartRate(), gBusRate.parked ? "true" : "false",
    staUp ? (int)WiFi.RSSI() : 0, staUp ? (int)WiFi.channel() : 0, bssid, (int)psMode,
    staUp?"true":"false",
    lip[0],lip[1],lip[2],lip[3],
    aip[0],aip[1],aip[2],aip[3],
    ESP.getFreeHeap(), ESP.getMinFreeHeap(),
    (unsigned)ESP.getPsramSize(), (unsigned)ESP.getFreePsram(),
    (unsigned)sketchBytes, (unsigned)sketchSlot,
    gMqttUp?"true":"false",
    sfModuleCount,
    gResetReason, stk485, stkWeb, stkNet, stkOta, stkRtc, stkSoak, stkProbe,
    rtcBuf,
    ntpSynced?"true":"false",
    gMaintenanceMode?"true":"false",
    gQuietTime?"true":"false",
    gCompanionStatus, compAge, rst,
    sfParseRejects, rxDropped, rxDropBytes, rxMaxLen, rxCrcOk, rxCrcFail, bst);
  server.send(200, "application/json", out);
}

// GET /api/config
static void handleApiConfigGet() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  JsonDocument doc;
  doc["version"]  = FW_VERSION;   // v3.1: lets the companion feature-gate on the firmware
  doc["wSSID"]    = cfg.wifiSSID;
  doc["mqHost"]   = cfg.mqttHost;
  doc["mqPort"]   = cfg.mqttPort;
  doc["mqUser"]   = cfg.mqttUser;
  doc["mqPfx"]    = cfg.mqttPrefix;
  // v4.5: WHETHER a password is stored, never what it is. The form's password box is always
  // empty on load, and with nothing to say so an empty box read as "the gateway lost it".
  doc["mqPassSet"]   = (cfg.mqttPass[0] != 0);
  doc["wifiPassSet"] = (cfg.wifiPass[0] != 0);
  doc["baud"]     = cfg.rs485Baud;
  doc["busRate"]  = cfg.rs485Baud;      // v4.7: the same number under the name it now deserves
  doc["dataBits"] = cfg.rs485DataBits;
  doc["parity"]   = cfg.rs485Parity;
  doc["stopBits"] = cfg.rs485StopBits;
  doc["posixTZ"]    = cfg.posixTZ;
  doc["ntpServer"]  = cfg.ntpServer;
  doc["gridRows"]   = cfg.gridRows;
  doc["gridCols"]   = cfg.gridCols;
  doc["serialDebug"]   = cfg.serialDebug;
  doc["haEnabled"]     = cfg.haEnabled;
  doc["otaPasswordSet"] = (strlen(cfg.otaPassword) > 0);
  doc["restoreOnBoot"]  = cfg.restoreOnBoot;      // v3.12
  doc["restoreDelay"]   = cfg.restoreDelaySec;
  doc["stepMs"]         = cfg.stepMs;             // v3.13: the companion's default step_ms
  doc["mdnsName"]       = otaMdnsName();          // v4.2: http://<mdnsName>.local
  char out[960];   // headroom for "version" + JSON-escaped SSID/TZ strings
  serializeJson(doc, out, sizeof(out));
  server.send(200, "application/json", out);
}

// What a save did to the stored MQTT password, in one word (the CSET_* flags, mqtt.h).
static const char* mqttPassWord(uint8_t fl) {
  if (fl & CSET_PASS_CHANGED) return "changed";
  if (fl & CSET_PASS_CLEARED) return "cleared";
  if (fl & CSET_PASS_KEPT)    return "kept";
  return cfg.mqttPass[0] ? "unchanged" : "none";
}
// Every save of the MQTT settings goes in the connection history and on the serial log,
// with who sent it and what happened to the password: if a stored password ever goes
// missing again, this row says when, and from which address.
static void mqttSettingsNote(uint8_t fl) {
  const IPAddress ip = server.client().remoteIP();
  connLogAdd(CEV_SETTINGS, 0, (uint32_t)ip, fl);
  printf("[CFG] MQTT settings saved by %s: broker %s:%d user '%s' prefix %s, password %s\n",
         ip.toString().c_str(), cfg.mqttHost, cfg.mqttPort, cfg.mqttUser, cfg.mqttPrefix,
         mqttPassWord(fl));
}

// POST /api/config/wifi
static void handleApiConfigWifi() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
    sendJsonError(400, "Bad JSON"); return;
  }
  // The same trap as the MQTT form (see handleApiConfigMqtt): the password box is empty on
  // load, so "Save WiFi" without retyping it stored an empty password and took the gateway
  // off the network. A blank password for the SAME network now keeps the stored one. A
  // different network name with a blank password is an open network, as before; and
  // "clearPass":true makes the same network open.
  const char* newSsid = doc["ssid"] | "";
  const char* newPass = doc["pass"] | "";
  const bool  keep    = !newPass[0] && !(doc["clearPass"] | false) &&
                        cfg.wifiPass[0] && strcmp(cfg.wifiSSID, newSsid) == 0;
  if (!keep) strlcpy(cfg.wifiPass, newPass, sizeof(cfg.wifiPass));
  strlcpy(cfg.wifiSSID, newSsid, sizeof(cfg.wifiSSID));
  saveConfig();
  printf("[CFG] WiFi set to '%s' by %s (password %s)\n", cfg.wifiSSID,
         server.client().remoteIP().toString().c_str(),
         keep ? "kept" : (cfg.wifiPass[0] ? "set" : "none"));
  server.send(200, "application/json",
              keep ? "{\"ok\":true,\"password\":\"kept\"}" : "{\"ok\":true}");
  delay(100);
  WiFi.disconnect();
}

// POST /api/config/mqtt
static void handleApiConfigMqtt() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
    sendJsonError(400, "Bad JSON"); return;
  }
  // THE PASSWORD. GET /api/config never returns it, so the dashboard's password box is empty
  // every time the page loads -- and this handler used to store whatever the box held. So
  // "Save MQTT" after changing anything else (or nothing) replaced the stored password with
  // an empty one: the session in progress carried on, and the next reconnect -- hours or
  // days later, whenever the broker or the WiFi next blinked -- was refused for ever with
  // "bad credentials". From outside: "it keeps losing the connection, and the password
  // field is empty when I look". Both true, and neither the cause.
  //
  // A blank (or absent) password now means "leave the stored one alone". It is removed
  // when the username is blank too (no authentication), or on an explicit "clearPass":true
  // (a broker that takes a username with no password).
  const char* newHost = doc["host"]   | "";
  const int   newPort = doc["port"]   | DEFAULT_MQTT_PORT;
  const char* newUser = doc["user"]   | "";
  const char* newPass = doc["pass"]   | "";
  const char* newPfx  = doc["prefix"] | DEFAULT_MQTT_PREFIX;
  uint8_t fl = 0;
  if (strcmp(cfg.mqttHost, newHost) || cfg.mqttPort != newPort) fl |= CSET_HOST;
  if (strcmp(cfg.mqttUser, newUser))                             fl |= CSET_USER;
  if (strcmp(cfg.mqttPrefix, newPfx))                            fl |= CSET_PREFIX;
  if (newPass[0]) {
    if (strcmp(cfg.mqttPass, newPass)) fl |= CSET_PASS_CHANGED;
    strlcpy(cfg.mqttPass, newPass, sizeof(cfg.mqttPass));
  } else if (!newUser[0] || (doc["clearPass"] | false)) {
    if (cfg.mqttPass[0]) fl |= CSET_PASS_CLEARED;
    cfg.mqttPass[0] = 0;
  } else if (cfg.mqttPass[0]) {
    fl |= CSET_PASS_KEPT;
  }
  strlcpy(cfg.mqttHost,   newHost, sizeof(cfg.mqttHost));
  cfg.mqttPort = newPort;
  strlcpy(cfg.mqttUser,   newUser, sizeof(cfg.mqttUser));
  strlcpy(cfg.mqttPrefix, newPfx,  sizeof(cfg.mqttPrefix));
  saveConfig();
  mqttSettingsNote(fl);
  char resp[64];
  snprintf(resp, sizeof(resp), "{\"ok\":true,\"password\":\"%s\"}", mqttPassWord(fl));
  server.send(200, "application/json", resp);
  // The client belongs to taskNetwork (see gMqttUp in common.h): it drops the session,
  // hands PubSubClient the new broker -- which it caches, so a saved setting that is not
  // handed over is never dialled -- and reconnects, within one pass of its loop.
  gMqttReconfigReq = true;
}

// POST /api/config/rs485
static void handleApiConfigRS485() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
    sendJsonError(400, "Bad JSON"); return;
  }
  // The baud rate is the WALL's rate (busrate.h): it cannot simply be set, the modules have
  // to be taken along. A change is handed to the switch procedure, which may refuse it.
  unsigned long newBaud = doc["busRate"]  | (doc["baud"] | cfg.rs485Baud);
  cfg.rs485DataBits     = doc["dataBits"] | cfg.rs485DataBits;
  cfg.rs485Parity       = doc["parity"]   | cfg.rs485Parity;
  cfg.rs485StopBits     = doc["stopBits"] | cfg.rs485StopBits;
  saveConfig();
  if (newBaud != cfg.rs485Baud) {
    char err[160];
    if (!busRateRequest((uint32_t)newBaud, err, sizeof(err))) { sendJsonError(409, err); return; }
  }
  server.send(200, "application/json", "{\"ok\":true}");
}

// GET  /api/bus/rate                 the configured rate, the UART's, eligibility, the last switch
// POST /api/bus/rate {"rate":115200} switch the wall (refused with 409 and the module that blocks it)
//      {"action":"recover"}          bring every module to 9600, then switch back to the setting
//      {"action":"check"}            run the start-up check now
//      {"action":"listen"}           listen at 9600 for unprovisioned modules now
//      {"uart":9600}                 TEST ONLY: move the UART and nothing else, to rehearse a
//                                    gateway that has lost its setting
static void handleApiBusRate() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  static char out[900];
  if (server.method() == HTTP_POST) {
    if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
    JsonDocument doc;
    if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
      sendJsonError(400, "Bad JSON"); return;
    }
    char err[160] = "";
    bool ok = false;
    const char* action = doc["action"] | "";
    if (doc["rate"].is<unsigned long>()) {
      const uint32_t r = doc["rate"].as<unsigned long>();
      printf("[RATE] %lu asked for by %s\n", (unsigned long)r, server.client().remoteIP().toString().c_str());
      ok = busRateRequest(r, err, sizeof(err));
    }
    else if (!strcmp(action, "recover")) ok = busRateRecoverRequest(err, sizeof(err));
    else if (!strcmp(action, "check"))   ok = busRateCheckRequest(err, sizeof(err));
    else if (!strcmp(action, "listen"))  ok = busRateListenRequest(err, sizeof(err));
    else if (doc["uart"].is<unsigned long>()) {
      const uint32_t r = doc["uart"].as<unsigned long>();
      if (!busRateValid(r))      strlcpy(err, "not a bus rate", sizeof(err));
      else if (busRateBusy())    strlcpy(err, "a bus rate change is running", sizeof(err));
      else { busUartSet(r); printf("[RATE] TEST: UART moved to %lu, the wall was not told\n", (unsigned long)r); ok = true; }
    }
    else strlcpy(err, "rate, action or uart required", sizeof(err));
    if (!ok) { sendJsonError(409, err); return; }
  }
  busRateJson(out, sizeof(out));
  server.send(200, "application/json", out);
}

// POST /api/config/settings  -- save all settings in one call
static void handleApiConfigSettings() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
    sendJsonError(400, "Bad JSON"); return;
  }
  // WiFi
  if (doc["ssid"].is<const char*>()) strlcpy(cfg.wifiSSID, doc["ssid"] | "", sizeof(cfg.wifiSSID));
  if (doc["pass"].is<const char*>()) strlcpy(cfg.wifiPass, doc["pass"] | "", sizeof(cfg.wifiPass));
  // MQTT
  // Here a field is changed only if it is sent, so an explicit "mqPass":"" is a deliberate
  // clear -- unlike /api/config/mqtt, where a blank password is the form's untouched box.
  // Either way the change is filed in the connection history (mqttSettingsNote).
  {
    uint8_t fl = 0;
    if (doc["mqHost"].is<const char*>()) {
      const char* v = doc["mqHost"] | "";
      if (strcmp(cfg.mqttHost, v)) fl |= CSET_HOST;
      strlcpy(cfg.mqttHost, v, sizeof(cfg.mqttHost));
    }
    if (doc["mqPort"].is<int>()) {
      const int v = doc["mqPort"];
      if (cfg.mqttPort != v) fl |= CSET_HOST;
      cfg.mqttPort = v;
    }
    if (doc["mqUser"].is<const char*>()) {
      const char* v = doc["mqUser"] | "";
      if (strcmp(cfg.mqttUser, v)) fl |= CSET_USER;
      strlcpy(cfg.mqttUser, v, sizeof(cfg.mqttUser));
    }
    if (doc["mqPass"].is<const char*>()) {
      const char* v = doc["mqPass"] | "";
      if (strcmp(cfg.mqttPass, v)) fl |= v[0] ? CSET_PASS_CHANGED : CSET_PASS_CLEARED;
      strlcpy(cfg.mqttPass, v, sizeof(cfg.mqttPass));
    }
    if (doc["mqPfx"].is<const char*>()) {
      const char* v = doc["mqPfx"] | DEFAULT_MQTT_PREFIX;
      if (strcmp(cfg.mqttPrefix, v)) fl |= CSET_PREFIX;
      strlcpy(cfg.mqttPrefix, v, sizeof(cfg.mqttPrefix));
    }
    if (fl) mqttSettingsNote(fl);
  }
  // RS485
  unsigned long newBaud = doc["busRate"] | (doc["baud"] | cfg.rs485Baud);
  cfg.rs485DataBits  = doc["dataBits"] | cfg.rs485DataBits;
  cfg.rs485Parity    = doc["parity"]   | cfg.rs485Parity;
  cfg.rs485StopBits  = doc["stopBits"] | cfg.rs485StopBits;
  // Timezone
  // OTA password update
  if (doc["otaPassword"].is<const char*>()) {
    strlcpy(cfg.otaPassword, doc["otaPassword"] | "", sizeof(cfg.otaPassword));
    saveConfig();
    if (strlen(cfg.otaPassword) > 0) {
      ArduinoOTA.setPassword(cfg.otaPassword);
    }
    printf("[CFG] OTA password updated\n");
    server.send(200, "application/json", "{\"ok\":true}");
    return;
  }
  // The name on the network (v4.2). Lower-cased and checked before it is stored: a bad label
  // would leave the gateway reachable only by IP, which is exactly the situation the setting
  // exists to get people out of. Applied immediately -- no reboot -- and the response carries
  // the name so the UI can show the URL that now works.
  if (doc["mdnsName"].is<const char*>()) {
    char want[MDNS_NAME_MAX + 2] = "";
    strlcpy(want, doc["mdnsName"] | "", sizeof(want));
    for (char* c = want; *c; c++) if (*c >= 'A' && *c <= 'Z') *c = (char)(*c - 'A' + 'a');
    if (!want[0]) strlcpy(want, DEFAULT_MDNS_NAME, sizeof(want));     // blank = back to default
    if (!otaMdnsNameValid(want)) {
      sendJsonError(400, "Name must be 1-31 characters: lowercase letters, digits and hyphens, "
                         "starting and ending with a letter or digit");
      return;
    }
    bool changed = (strcmp(cfg.mdnsName, want) != 0);
    strlcpy(cfg.mdnsName, want, sizeof(cfg.mdnsName));
    saveConfig();
    if (changed) otaApplyMdnsName();
    printf("[CFG] mDNS name: %s\n", otaMdnsName());
    char resp[96];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"mdnsName\":\"%s\",\"url\":\"http://%s.local\"}",
             otaMdnsName(), otaMdnsName());
    server.send(200, "application/json", resp);
    return;
  }
  // Serial debug toggle
  if (doc["serialDebug"].is<bool>()) {
    cfg.serialDebug = doc["serialDebug"].as<bool>();
    gSerialDebug    = cfg.serialDebug;
    saveConfig();
    printf("[CFG] Serial debug %s\n", cfg.serialDebug ? "enabled" : "disabled");
    server.send(200, "application/json", "{\"ok\":true}");
    return;
  }
  // Home Assistant integration toggle
  if (doc["haEnabled"].is<bool>()) {
    bool was = cfg.haEnabled;
    cfg.haEnabled = doc["haEnabled"].as<bool>();
    saveConfig();
    printf("[CFG] Home Assistant integration %s\n", cfg.haEnabled ? "enabled" : "disabled");
    if (gMqttUp) {
      if (cfg.haEnabled && !was) { haPublishDiscovery(true); mqttPublishStateTopics(); }
      else if (!cfg.haEnabled && was) { haPublishDiscovery(false); }  // remove entities
    }
    server.send(200, "application/json", "{\"ok\":true}");
    return;
  }
  // Restore-on-boot (v3.12): the enable flag and the post-boot delay, alone or together.
  // Takes effect at the next boot (or a manual POST /api/restore/run).
  if (doc["restoreOnBoot"].is<bool>() || doc["restoreDelay"].is<int>()) {
    if (doc["restoreOnBoot"].is<bool>()) cfg.restoreOnBoot = doc["restoreOnBoot"].as<bool>();
    if (doc["restoreDelay"].is<int>()) {
      int d = doc["restoreDelay"].as<int>();
      if (d < 0) d = 0;
      if (d > RESTORE_MAX_DELAY_S) d = RESTORE_MAX_DELAY_S;
      cfg.restoreDelaySec = (uint16_t)d;
    }
    saveConfig();
    printf("[CFG] Restore on boot %s, delay %us\n",
           cfg.restoreOnBoot ? "enabled" : "disabled", (unsigned)cfg.restoreDelaySec);
    server.send(200, "application/json", "{\"ok\":true}");
    return;
  }
  if (doc["posixTZ"].is<const char*>()) {
    strlcpy(cfg.posixTZ, doc["posixTZ"] | "UTC0", sizeof(cfg.posixTZ));
    strlcpy(gPosixTZ, cfg.posixTZ, sizeof(gPosixTZ));
    rtcApplyTZ();
    // No NTP re-sync here: the RTC holds UTC, so a zone change only affects
    // formatting. (Re-syncing was also what put the zone back to UTC.)
    DBG("[CFG] Timezone set to %s\n", cfg.posixTZ);
  }
  if (doc["ntpServer"].is<const char*>()) {
    strlcpy(cfg.ntpServer, doc["ntpServer"] | DEFAULT_NTP_SERVER, sizeof(cfg.ntpServer));
    if (!cfg.ntpServer[0]) strlcpy(cfg.ntpServer, DEFAULT_NTP_SERVER, sizeof(cfg.ntpServer));
    ntpSynced = false;
    gNtpResyncReq = true;   // taskNetwork syncs against the new server on its next pass
    DBG("[CFG] NTP server set to %s\n", cfg.ntpServer);
  }
  if (doc["gridRows"].is<int>() || doc["gridCols"].is<int>()) {
    int gr = doc["gridRows"] | cfg.gridRows;
    int gc = doc["gridCols"] | cfg.gridCols;
    if (gr < 1)   gr = 1;
    if (gr > 64)  gr = 64;   // sane upper bounds for the visual wall
    if (gc < 1)   gc = 1;
    if (gc > 64)  gc = 64;
    cfg.gridRows = (uint8_t)gr;
    cfg.gridCols = (uint8_t)gc;
    DBG("[CFG] Display grid set to %dx%d (rows x cols)\n", gr, gc);
  }
  // Default step pacing (v3.13). Stored and reported only; see STEP_MS_MAX in common.h.
  if (doc["stepMs"].is<int>()) {
    int sm = doc["stepMs"].as<int>();
    if (sm < 0) sm = 0;
    if (sm > STEP_MS_MAX) sm = STEP_MS_MAX;
    cfg.stepMs = (uint8_t)sm;
    printf("[CFG] Default step pacing set to %d ms\n", sm);
  }
  saveConfig();
  // The bus rate is not a field to store (busrate.h): a change starts the switch, and a
  // refusal is reported without failing the rest of the save.
  if (newBaud != cfg.rs485Baud) {
    char err[160];
    if (!busRateRequest((uint32_t)newBaud, err, sizeof(err))) {
      char resp[224];
      snprintf(resp, sizeof(resp), "{\"ok\":true,\"busRate\":\"refused\",\"busRateError\":\"%s\"}", err);
      server.send(200, "application/json", resp);
    } else server.send(200, "application/json", "{\"ok\":true,\"busRate\":\"switching\"}");
  } else server.send(200, "application/json", "{\"ok\":true}");
  delay(100);
  // Only disconnect/reconnect if WiFi or MQTT credentials were in the payload
  bool hasWifi = doc["ssid"].is<const char*>() || doc["pass"].is<const char*>();
  bool hasMqtt = doc["mqHost"].is<const char*>() || doc["mqPort"].is<int>();
  if (hasMqtt) gMqttReconfigReq = true;       // taskNetwork owns the client
  if (hasWifi) WiFi.disconnect();
}

static void handleOptions() {
  server.sendHeader("Access-Control-Allow-Origin",  "*");
  // PUT is used by /api/companion/settings (v3.1); the rest of the API is GET/POST.
  server.sendHeader("Access-Control-Allow-Methods", "GET,POST,PUT,DELETE,OPTIONS");
  server.sendHeader("Access-Control-Allow-Headers", "Content-Type");
  server.send(204);
}


// ?? New command handlers ??????????????????????????????????????????

// POST /api/flap/homeoffset
static void handleApiHomeOffset() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
    sendJsonError(400, "Bad JSON"); return;
  }
  int id    = doc["id"]    | -99;
  int steps = doc["steps"] | -9999;
  if (id == -99 || steps == -9999) { sendJsonError(400, "id and steps required"); return; }
  DBG("[API] home offset module %d -> %d steps\n", id, steps);
  sfHomeOffset(id, steps);
  server.send(200, "application/json", "{\"ok\":true}");
}

// POST /api/flap/totalsteps
static void handleApiTotalSteps() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
    sendJsonError(400, "Bad JSON"); return;
  }
  int id    = doc["id"]    | -99;
  int steps = doc["steps"] | -1;
  if (id == -99 || steps < 0) { sendJsonError(400, "id and steps required"); return; }
  DBG("[API] total steps module %d -> %d\n", id, steps);
  sfSetTotalSteps(id, steps);
  server.send(200, "application/json", "{\"ok\":true}");
}

// POST /api/flap/nudge
static void handleApiNudge() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
    sendJsonError(400, "Bad JSON"); return;
  }
  int id    = doc["id"]    | -99;
  int steps = doc["steps"] | -9999;
  if (id == -99 || steps == -9999) { sendJsonError(400, "id and steps required"); return; }
  DBG("[API] nudge module %d by %d steps\n", id, steps);
  sfNudge(id, steps);
  server.send(200, "application/json", "{\"ok\":true}");
}

// POST /api/flap/goto
static void handleApiGoto() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
    sendJsonError(400, "Bad JSON"); return;
  }
  int id   = doc["id"]   | -99;
  int step = doc["step"] | -1;
  if (id == -99 || step < 0) { sendJsonError(400, "id and step required"); return; }
  DBG("[API] goto module %d step %d\n", id, step);
  sfGoto(id, step);
  server.send(200, "application/json", "{\"ok\":true}");
}

// POST /api/flap/writepos
static void handleApiWritePos() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
    sendJsonError(400, "Bad JSON"); return;
  }
  int id  = doc["id"]  | -99;
  int idx = doc["idx"] | -1;
  int pos = doc["pos"] | -1;
  if (id == -99 || idx < 0 || pos < 0) { sendJsonError(400, "id, idx and pos required"); return; }
  DBG("[API] write pos module %d idx=%d pos=%d\n", id, idx, pos);
  sfWritePos(id, idx, pos);
  server.send(200, "application/json", "{\"ok\":true}");
}

// POST /api/flap/autohome
static void handleApiAutoHome() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
    sendJsonError(400, "Bad JSON"); return;
  }
  int id     = doc["id"]     | -99;
  int enable = doc["enable"] | -1;
  if (id == -99 || enable < 0) { sendJsonError(400, "id and enable required"); return; }
  DBG("[API] auto-home module %d -> %s\n", id, enable ? "on" : "off");
  sfAutoHome(id, enable);
  server.send(200, "application/json", "{\"ok\":true}");
}

// POST /api/flap/erase
static void handleApiErase() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
    sendJsonError(400, "Bad JSON"); return;
  }
  int id = doc["id"] | -99;
  if (id == -99) { sendJsonError(400, "id required"); return; }
  DBG("[API] erase map module %d\n", id);
  sfErase(id);
  server.send(200, "application/json", "{\"ok\":true}");
}

// POST /api/flap/factoryreset
static void handleApiFactoryReset() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
    sendJsonError(400, "Bad JSON"); return;
  }
  int id = doc["id"] | -99;
  if (id == -99) { sendJsonError(400, "id required"); return; }
  DBG("[API] factory reset module %d\n", id);
  sfFactoryReset(id);
  server.send(200, "application/json", "{\"ok\":true}");
}

// POST /api/flap/dumpbysn
static void handleApiDumpBySN() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
    sendJsonError(400, "Bad JSON"); return;
  }
  const char* sn = doc["sn"] | "";
  if (!sn[0]) { sendJsonError(400, "sn required"); return; }
  DBG("[API] dump by SN %s\n", sn);
  sfDumpBySN(sn);
  server.send(200, "application/json", "{\"ok\":true}");
}

// POST /api/flap/factoryresetbysn
static void handleApiFactoryResetBySN() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
    sendJsonError(400, "Bad JSON"); return;
  }
  const char* sn = doc["sn"] | "";
  if (!sn[0]) { sendJsonError(400, "sn required"); return; }
  DBG("[API] factory reset by SN %s\n", sn);
  sfFactoryResetBySN(sn);
  server.send(200, "application/json", "{\"ok\":true}");
}

// POST /api/flap/restorebysn
static void handleApiRestoreBySN() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
    sendJsonError(400, "Bad JSON"); return;
  }
  const char* sn         = doc["sn"]         | "";
  int         homeOffset = doc["homeOffset"]  | -9999;
  int         totalSteps = doc["totalSteps"]  | -1;
  const char* map        = doc["map"]         | "";
  int         flapCount  = doc["flapCount"]   | 0;   // 0 = leave flap set unchanged
  const char* charSet    = doc["charSet"]     | "";
  if (!sn[0] || homeOffset == -9999 || totalSteps < 0) {
    sendJsonError(400, "sn, homeOffset, totalSteps required"); return;
  }
  // Optional flap-set tail (firmware v31+ round-trips the 'A' dump's
  // :<flapCount>:<flapChars>). Validate before it touches a frame.
  bool hasCount = (flapCount != 0);
  bool hasChars = (charSet[0] != 0);
  if (hasCount && (flapCount < 1 || flapCount > SF_MAX_FLAPS)) {
    sendJsonError(400, "flapCount out of range (1-64)"); return;
  }
  char chars[SF_MAX_FLAPS + 1] = "";
  if (hasChars) {
    const char* err = sfValidateCharSet(charSet, chars, sizeof(chars));
    if (err) { sendJsonError(400, err); return; }
  }
  // The map does NOT go inside the mXW frame (v3.12): a module writes each entry to
  // EEPROM as it parses it and cannot keep up with a long frame at line speed -- entries
  // vanish and the module goes deaf for seconds (see RESTORE_MXW_SETTLE_MS, common.h). So,
  // exactly like the boot restore: the mXW carries offset, steps and flap set (and clears
  // the map), and each entry follows as its own short m<id>w<i>:<p> frame, paced. The
  // pacing is done by SCHEDULING on the RS-485 task (the batch endpoint's queue), never by
  // sleeping here: this handler runs on the one-connection web server. That needs the
  // module's CURRENT id -- the optional "id" in the body, else the registry's for that
  // serial. Only when neither is known does the map go inline, the old way.
  int wId = doc["id"] | -1;
  if (wId < 0 || wId > 254) {
    uint8_t cur = 255;
    wId = (sfLookupBySN(sn, &cur, NULL, 0) && cur != 255) ? (int)cur : -1;
  }
  int entries = 0;
  for (const char* p = map; *p; ) {           // count "i=p" pairs; the frame is built below
    char* end = NULL;
    long idx = strtol(p, &end, 10);
    if (end == p || *end != '=') break;
    const char* v = end + 1;
    strtol(v, &end, 10);
    if (end == v) break;
    if (idx >= 0 && idx < SF_MAX_FLAPS) entries++;
    if (*end == ',') p = end + 1; else break;
  }
  bool perEntry = (wId >= 0 && entries > 0);
  if (perEntry) {                              // room for every entry in the queue?
    int used = 0;
    if (txQMutex && xSemaphoreTake(txQMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
      used = (txQHead - txQTail + TXQ_SIZE) % TXQ_SIZE;
      xSemaphoreGive(txQMutex);
    } else used = TXQ_SIZE;
    if (!txQueue || (TXQ_SIZE - 1 - used) < entries) {
      perEntry = false;
      printf("[API] restore by SN %s: TX queue full -- map sent inline\n", sn);
    }
  }
  // Assemble the frame in a bounded static buffer (off taskWeb's stack). The shared
  // builder refuses anything that would not fit in one frame -- a truncated restore
  // command would corrupt the module's EEPROM, so it is safer to refuse than to send
  // a partial map.
  static char cmd[TX_MAX_BYTES + 1];
  if (!sfBuildRestoreFrame(sn, homeOffset, totalSteps, perEntry ? "" : map,
                           hasCount ? flapCount : 0, hasChars ? chars : NULL,
                           cmd, sizeof(cmd))) {
    sendJsonError(400, "restore payload too large for one frame"); return;
  }
  DBG("[API] restore by SN %s (%d entries, %s)\n", sn, entries, perEntry ? "per-entry" : "inline");
  rs485SendStr(cmd);

  unsigned long settleMs = RESTORE_MXW_SETTLE_MS;
  if (perEntry) {
    // Due times are monotonic across requests (the queue is drained in order and only
    // its head is checked), so a burst of restores queues up back to back.
    static uint32_t lastDue = 0;
    uint32_t now = millis();
    uint32_t due = now + RESTORE_MXW_SETTLE_MS;     // let the module finish the map erase
    if ((int32_t)(lastDue + RESTORE_ENTRY_GAP_MS - due) > 0) due = lastDue + RESTORE_ENTRY_GAP_MS;
    for (const char* p = map; *p; ) {
      char* end = NULL;
      long idx = strtol(p, &end, 10);
      if (end == p || *end != '=') break;
      const char* v = end + 1;
      long pos = strtol(v, &end, 10);
      if (end == v) break;
      if (idx >= 0 && idx < SF_MAX_FLAPS) {
        char f[32];
        int n = snprintf(f, sizeof(f), "m%dw%ld:%ld\n", wId, idx, pos);
        if (!rs485SendScheduled((const uint8_t*)f, (size_t)n, due)) rs485Send((const uint8_t*)f, (size_t)n, false);
        lastDue = due;
        due += (uint32_t)RESTORE_ENTRY_GAP_MS;
      }
      if (*end == ',') p = end + 1; else break;
    }
    settleMs = (unsigned long)(lastDue - now) + RESTORE_SETTLE_MS;
  }
  char resp[128];
  snprintf(resp, sizeof(resp),
           "{\"ok\":true,\"entries\":%d,\"perEntry\":%s,\"id\":%d,\"settleMs\":%lu}",
           entries, perEntry ? "true" : "false", wId, settleMs);
  server.send(200, "application/json", resp);
}

// POST /api/flap/flapconfig  -- configure a module's flap set ('N', firmware v31+)
//   {"id":5,"flapCount":40,"charSet":" ABC..."}      direct (id=-1 broadcasts m*N)
//   {"sn":"AABB...","flapCount":40,"charSet":"..."}  by serial number
// flapCount (1-64) and charSet are INDEPENDENT and optional; at least one is
// required. An omitted/empty side is left unchanged on the module. No reply -- the
// module applies 'N' silently; read it back with /api/flap/all (firmware v31+).
static void handleApiFlapConfig() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
    sendJsonError(400, "Bad JSON"); return;
  }
  const char* sn        = doc["sn"]        | "";
  int         id        = doc["id"]        | -99;
  int         flapCount = doc["flapCount"] | 0;     // 0 = leave unchanged
  const char* charSet   = doc["charSet"]   | "";
  bool hasCount = (flapCount != 0);
  bool hasChars = (charSet[0] != 0);
  if (!hasCount && !hasChars) { sendJsonError(400, "flapCount or charSet required"); return; }
  if (hasCount && (flapCount < 1 || flapCount > SF_MAX_FLAPS)) {
    sendJsonError(400, "flapCount out of range (1-64)"); return;
  }
  char chars[SF_MAX_FLAPS + 1] = "";
  if (hasChars) {
    const char* err = sfValidateCharSet(charSet, chars, sizeof(chars));
    if (err) { sendJsonError(400, err); return; }
  }
  int   reqCount = hasCount ? flapCount : 0;
  const char* reqChars = hasChars ? chars : nullptr;
  if (sn[0]) {
    DBG("[API] flap config SN %s count=%d chars='%s'\n", sn, flapCount, chars);
    sfSetFlapConfigBySN(sn, reqCount, reqChars);
  } else {
    if (id < -1 || id > 254) { sendJsonError(400, "id required (-1 broadcast, 0-254)"); return; }
    DBG("[API] flap config module %d count=%d chars='%s'\n", id, flapCount, chars);
    sfSetFlapConfig(id, reqCount, reqChars);
  }
  server.send(200, "application/json", "{\"ok\":true}");
}


// POST /api/flap/dump
static void handleApiDump() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
    sendJsonError(400, "Bad JSON"); return;
  }
  int id = doc["id"] | -99;
  if (id < 0 || id > 254) { sendJsonError(400, "id required (0-254)"); return; }
  DBG("[API] dump module %d\n", id);
  // Not while a soak or a probe has the bus. They are only a BUSY hold, which this route
  // passes -- but they use the SAME single reply slot from their own task, so a read started
  // here re-arms it under them: the test then scores a miss for the reply we stole, and (until
  // the wait learned to check whose reply it was) this request could return another module's
  // EEPROM as this one's. handleApiDiag has always refused; these now do too.
  if (gProbe.active || gSoak.active) { sendJsonError(409, "a bus probe or soak is running -- wait for it to finish"); return; }

  char sn[21] = "";
  char fwVer[8] = "";
  xSemaphoreTake(sfMutex, portMAX_DELAY);
  SFModule* m = sfFindById((uint8_t)id);
  if (m) {
    strlcpy(sn,    m->serialNum, sizeof(sn));
    strlcpy(fwVer, m->fwVersion, sizeof(fwVer));
  }
  xSemaphoreGive(sfMutex);

  // Parse firmware version number (strip leading 'v' if present)
  const char* verStr = (fwVer[0] == 'v' || fwVer[0] == 'V') ? fwVer + 1 : fwVer;
  int fwVerNum = atoi(verStr);

  // Ask by id, which is six bytes; keep the serial-number form for the second ask, where it
  // is worth its twenty-four. Every module on the wall receives every command, so the long
  // form was costing the whole bus to disambiguate something that is rarely ambiguous.
  // A full 64-flap dump is ~565 bytes (~590 ms at 9600 baud) plus the module's EEPROM-read
  // time, so the wait must be well over 500 ms.
  char rawDump[TX_MAX_BYTES] = "";
  bool gotReply = false;
  {
    char f[16];  snprintf(f, sizeof(f), "m%dd\n", id);
    char alt[40] = "";
    if (fwVerNum >= 15 && sn[0]) snprintf(alt, sizeof(alt), "mXD%s\n", sn);
    gotReply = sfReadDump(id, f, 1200, rawDump, sizeof(rawDump), NULL, NULL, alt[0] ? alt : NULL);
  }
  if (!gotReply) {
    DBG("[API] dump module %d: no answer either way (fw=%d)\n", id, fwVerNum);
    char f[16]; snprintf(f, sizeof(f), "m%dd\n", id);
    gotReply = sfReadDump(id, f, 1200, rawDump, sizeof(rawDump));
  }
  gDump.waitId = -1;  // disarm capture

  if (gotReply) {
    // JSON-escape the dump, then format the reply (static buffers: off taskWeb's
    // stack, and the synchronous server serves one request at a time). sn is
    // validated alphanumeric, so it needs no escaping.
    static char escDump[TX_MAX_BYTES * 2];
    size_t ei = 0;
    for (const char* p2 = rawDump; *p2 && ei < sizeof(escDump) - 2; p2++) {
      if (*p2 == '"' || *p2 == '\\') escDump[ei++] = '\\';
      escDump[ei++] = *p2;
    }
    escDump[ei] = 0;
    static char out[TX_MAX_BYTES * 2 + 96];
    snprintf(out, sizeof(out),
             "{\"ok\":true,\"id\":%d,\"sn\":\"%s\",\"dump\":\"%s\",\"stale\":false}",
             id, sn, escDump);
    server.send(200, "application/json", out);
  } else {
    server.send(200, "application/json",
      "{\"ok\":false,\"error\":\"no response from module\"}");
  }
}

// POST /api/flap/all  {"id":N}
// Refresh a module's COMPLETE state -- firmware version, serial, and EEPROM dump.
// For a module known to be v25+ this is a SINGLE bus transaction using the
// combined 'A' command, instead of a version query followed by a dump. For older
// firmware (or if 'A' times out) it falls back to the classic version-then-dump
// sequence. Returns the same dump string the /api/flap/dump endpoint does, plus
// the refreshed ver/sn, so the Info dialog can render from one response.
static void handleApiAll() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
    sendJsonError(400, "Bad JSON"); return;
  }
  int id = doc["id"] | -99;
  if (id < 0 || id > 254) { sendJsonError(400, "id required (0-254)"); return; }
  DBG("[API] all (version+EEPROM) module %d\n", id);
  if (gProbe.active || gSoak.active) { sendJsonError(409, "a bus probe or soak is running -- wait for it to finish"); return; }

  char sn[21] = "", fwVer[8] = "";
  xSemaphoreTake(sfMutex, portMAX_DELAY);
  SFModule* m = sfFindById((uint8_t)id);
  if (m) { strlcpy(sn, m->serialNum, sizeof(sn)); strlcpy(fwVer, m->fwVersion, sizeof(fwVer)); }
  xSemaphoreGive(sfMutex);
  const char* verStr = (fwVer[0] == 'v' || fwVer[0] == 'V') ? fwVer + 1 : fwVer;
  int fwVerNum = atoi(verStr);

  static char rawDump[TX_MAX_BYTES];   // static: keeps taskWeb's stack clear of a 768B frame
  rawDump[0] = 0;
  bool gotReply = false;
  const char* mode = "A";

  if (fwVerNum >= 25) {
    // Known v25+: one combined 'A' transaction.
    char f[16]; snprintf(f, sizeof(f), "m%dA\n", id);          // six bytes, not twenty-four
    char alt[64] = "";
    if (sn[0]) snprintf(alt, sizeof(alt), "mXA%s\n", sn);      // the second ask, if the first is ignored
    gotReply = sfReadDump(id, f, 1300, rawDump, sizeof(rawDump), NULL, NULL, alt[0] ? alt : NULL);
    // v3.14: fall back to v+d when 'A' does not come back. This used to return stale on the
    // assumption that a timeout means the module is offline -- which is wrong whenever the
    // failure depends on reply LENGTH. 'A' is the longest reply a module ever sends (it grows
    // with the calibrated flap map, ~600-750 bytes on a fully calibrated module), and a bus
    // that corrupts or overruns it will often still carry the shorter 'd'. That is the
    // difference between a backup that skips a module and one that gets it.
    if (!gotReply) {
      printf("[API] module %d: 'A' did not answer -- retrying with the shorter v+d\n", id);
      mode = "A>vd";
      sfSendVersionAndWait(id, 700, fwVer, sizeof(fwVer), sn, sizeof(sn), NULL);
      char f2[16]; snprintf(f2, sizeof(f2), "m%dd\n", id);
      char alt2[40] = "";
      if (sn[0]) snprintf(alt2, sizeof(alt2), "mXD%s\n", sn);   // only if the short ask is ignored
      gotReply = sfReadDump(id, f2, 1300, rawDump, sizeof(rawDump), NULL, NULL, alt2[0] ? alt2 : NULL);
      if (gotReply) {
        printf("[API] module %d: v+d succeeded where 'A' did not\n", id);
        incidentLog((uint8_t)id, 'F', 'A', 0);   // the module answers; the long reply is what fails
      }
    }
  } else {
    // Unknown or older firmware: version query, then dump (two transactions).
    // Wait for the version reply to clear the bus before the dump goes out.
    mode = "vd";
    sfSendVersionAndWait(id, 700, fwVer, sizeof(fwVer), sn, sizeof(sn), NULL);
    verStr   = (fwVer[0] == 'v' || fwVer[0] == 'V') ? fwVer + 1 : fwVer;
    fwVerNum = atoi(verStr);
    char f[16]; snprintf(f, sizeof(f), "m%dd\n", id);
    char alt[40] = "";
    if (fwVerNum >= 15 && sn[0]) snprintf(alt, sizeof(alt), "mXD%s\n", sn);
    gotReply = sfReadDump(id, f, 1300, rawDump, sizeof(rawDump), NULL, NULL, alt[0] ? alt : NULL);
  }
  gDump.waitId = -1;  // disarm capture
  // Snapshot the 'A'-only extras the parse left behind (n/a == -99 for the v+d
  // path or a stale read). Safe to read now: the slot is disarmed, so no later
  // reply can overwrite them before we format.
  int aAutoHome   = gDump.autoHome;
  int aCurIndex   = gDump.curIndex;
  int aReportedId = gDump.reportedId;
  // Configurable flap set from the v31+ 'A' tail (-99 / "" when not provided).
  // gDump.flapChars holds raw Windows-1252 bytes; convert to JSON-safe UTF-8 so
  // euro/accented glyphs survive in the JSON response (up to 3 bytes each).
  int aFlapCount  = gDump.flapCount;
  static char aFlapChars[SF_MAX_FLAPS * 3 + 4];   // static: off taskWeb stack
  flapToJsonUtf8((const char*)gDump.flapChars, strlen((const char*)gDump.flapChars),
                   aFlapChars, sizeof(aFlapChars));

  // Read the freshest version/serial the reply left in the registry.
  xSemaphoreTake(sfMutex, portMAX_DELAY);
  SFModule* mf = sfFindById((uint8_t)id);
  if (mf) { strlcpy(sn, mf->serialNum, sizeof(sn)); strlcpy(fwVer, mf->fwVersion, sizeof(fwVer)); }
  xSemaphoreGive(sfMutex);

  // JSON-escape the dump, then format the reply (static buffers: off taskWeb's
  // stack; the synchronous server serves one request at a time). sn is validated
  // alphanumeric and fwVer is a version token, so neither needs escaping.
  static char escDump[TX_MAX_BYTES * 2];
  size_t ei = 0;
  for (const char* p2 = rawDump; *p2 && ei < sizeof(escDump) - 2; p2++) {
    if (*p2 == '"' || *p2 == '\\') escDump[ei++] = '\\';
    escDump[ei++] = *p2;
  }
  escDump[ei] = 0;
  static char out[TX_MAX_BYTES * 2 + 256];
  snprintf(out, sizeof(out),
           "{\"ok\":true,\"id\":%d,\"ver\":\"%s\",\"sn\":\"%s\",\"dump\":\"%s\","
           "\"autoHome\":%d,\"curIndex\":%d,\"reportedId\":%d,"
           "\"flapCount\":%d,\"flapChars\":\"%s\",\"stale\":%s,\"mode\":\"%s\"}",
           id, fwVer, sn, escDump, aAutoHome, aCurIndex, aReportedId,
           aFlapCount, aFlapChars, gotReply ? "false" : "true", mode);
  server.send(200, "application/json", out);
}

/* POST /api/flap/probe  {"id":5,"rounds":3}  -- see ProbeState in modules.h.
   Returns at once; the run happens on its own task and the browser polls
   GET /api/flap/probe/status. */
static void handleApiProbe() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
    sendJsonError(400, "Bad JSON"); return;
  }
  int id = doc["id"] | -99;
  if (id < 0 || id > 254) { sendJsonError(400, "id required (0-254)"); return; }
  int rounds = doc["rounds"] | 3;
  // A motor test (or a calibration measure) owns the bus for tens of seconds. A probe run
  // alongside one gets no replies and would report a healthy module as "nothing answered" --
  // which is worse than no diagnostic at all.
  if (gDiag.jobActive || gCalib.jobActive || gSoak.active) {
    sendJsonError(409, "a self-test or soak is still running on the bus -- wait for it to finish");
    return;
  }
  if (gProbe.active) {
    char busy[80];
    snprintf(busy, sizeof(busy), "{\"ok\":false,\"error\":\"probe already running for module %d\"}", (int)gProbe.id);
    server.send(409, "application/json", busy);
    return;
  }
  if (!sfProbeStart(id, rounds)) { sendJsonError(500, "could not start probe"); return; }
  busHold("probe", BUS_BUSY, 60000);          // the task renews and releases it
  char out[64];
  snprintf(out, sizeof(out), "{\"ok\":true,\"started\":true,\"id\":%d}", id);
  server.send(200, "application/json", out);
}

// GET /api/flap/probe/status -- progress while running, then the result.
static void handleApiProbeStatus() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  static char out[480];
  int n = snprintf(out, sizeof(out),
    "{\"ok\":true,\"state\":\"%s\",\"id\":%d,\"step\":%d,\"total\":%d,"
    "\"elapsed\":%lu,\"drops\":%lu,\"steps\":[",
    gProbe.active ? "running" : (gProbe.done ? "done" : "idle"),
    (int)gProbe.id, (int)gProbe.step, (int)gProbe.rounds * PROBE_STEPS,
    (unsigned long)(gProbe.active ? millis() - gProbe.startedMs : gProbe.elapsedMs),
    (unsigned long)gProbe.dropsDuring);
  for (int i = 0; i < PROBE_STEPS && n > 0 && n < (int)sizeof(out); i++) {
    n += snprintf(out + n, sizeof(out) - n,
      "%s{\"cmd\":\"%c\",\"tries\":%d,\"ok\":%d,\"bytes\":%d}",
      i ? "," : "", gProbe.s[i].cmd, (int)gProbe.s[i].tries,
      (int)gProbe.s[i].ok, (int)gProbe.s[i].bytes);
  }
  snprintf(out + n, sizeof(out) - n, "]}");
  server.send(200, "application/json", out);
}

/* GET /api/bus -- who holds the bus. POST /api/bus/hold {"reason":"backup","seconds":30}
   takes or renews a BUSY lease (the dashboard renews one during a backup sweep and while the
   Calibration tab is open); POST /api/bus/release {"reason":"backup"} drops it. Leases are
   capped so a forgotten renewal expires on its own. Reasons the firmware owns cannot be taken
   or released this way. */
static bool busReasonIsClientOwned(const char* r) {
  return strcmp(r, "restore") && strcmp(r, "maintenance") && strcmp(r, "probe") &&
         strcmp(r, "soak") && strcmp(r, "diagnostics") && strcmp(r, "identify");
}
static void handleApiBus() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  static char out[560];   // six holds at their longest are ~430 bytes
  busStatusJson(out, sizeof(out));
  server.send(200, "application/json", out);
}
static void handleApiBusHold() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) { sendJsonError(400, "Bad JSON"); return; }
  const char* reason = doc["reason"] | "";
  int secs = doc["seconds"] | 30;
  if (!reason[0] || strlen(reason) >= BUS_REASON_MAX) { sendJsonError(400, "reason required (1-19 chars)"); return; }
  if (!busReasonIsClientOwned(reason)) { sendJsonError(400, "that reason is owned by the firmware"); return; }
  if (secs < 5) secs = 5;
  if (secs > 300) secs = 300;        // a client must keep renewing; nothing is held forever by accident
  // The client's address goes with the hold: it is what identifies this client as the
  // operator afterwards when its request tag does not reach us (see busIsOperator).
  if (!busHold(reason, BUS_BUSY, (unsigned long)secs * 1000UL,
               (uint32_t)server.client().remoteIP())) { sendJsonError(503, "no free hold slot"); return; }
  static char out[560];   // six holds at their longest are ~430 bytes
  busStatusJson(out, sizeof(out));
  server.send(200, "application/json", out);
}
static void handleApiBusRelease() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) { sendJsonError(400, "Bad JSON"); return; }
  const char* reason = doc["reason"] | "";
  if (!reason[0]) { sendJsonError(400, "reason required"); return; }
  // A client may drop its own lease freely. It may also FORCE a firmware hold open -- the way
  // out when something has left the wall paused and the operator is looking at a banner with
  // no end in sight. A restore is the exception: interrupting one mid-write corrupts a
  // module's EEPROM, and it has its own cancel endpoint that stops it safely.
  bool force = doc["force"] | false;
  if (!busReasonIsClientOwned(reason)) {
    if (!force) { sendJsonError(400, "that reason is owned by the firmware (send force to override)"); return; }
    if (!strcmp(reason, "restore")) { sendJsonError(409, "a restore cannot be released -- cancel it instead"); return; }
    if (!strcmp(reason, "soak") && gSoak.active) sfSoakCancel();   // stop the job, not just its hold
    printf("[BUS] '%s' force-released by %s\n", reason, server.client().remoteIP().toString().c_str());
  }
  busRelease(reason);
  static char out[560];   // six holds at their longest are ~430 bytes
  busStatusJson(out, sizeof(out));
  server.send(200, "application/json", out);
}

/* POST /api/flap/soak {"minutes":10} -- see SoakState in modules.h. Returns at once; the
   run happens on its own task. POST /api/flap/soak/cancel stops it after the current query.
   GET /api/flap/soak/status streams progress and the per-module table. */
static void handleApiSoak() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  int minutes = 10;
  if (server.hasArg("plain") && server.arg("plain").length()) {
    JsonDocument doc;
    if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) { sendJsonError(400, "Bad JSON"); return; }
    minutes = doc["minutes"] | 10;
  }
  if (gSoak.active) { sendJsonError(409, "a soak test is already running"); return; }
  if (gProbe.active || gDiag.jobActive || gCalib.jobActive) {
    sendJsonError(409, "a probe, self-test or calibration is still running on the bus"); return;
  }
  if (!sfSoakStart(minutes)) { sendJsonError(500, "could not start the soak test (no provisioned modules?)"); return; }
  char out[80];
  snprintf(out, sizeof(out), "{\"ok\":true,\"started\":true,\"modules\":%d,\"minutes\":%d}",
           (int)gSoak.modules, minutes < 1 ? 1 : (minutes > 60 ? 60 : minutes));
  server.send(200, "application/json", out);
}
/* GET /api/flap/soak/log -- the raw bus traffic of the last soak test, as a text file.
   Always there after a run, clean or not: a trace from a healthy wall is the baseline a broken
   one is read against. ?meta=1 reports what is stored without sending it. */
static void handleApiSoakLog() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  size_t bytes = 0;
  char first[160] = "";
  const bool have = traceFileInfo(&bytes, first, sizeof(first));
  if (server.hasArg("meta")) {
    char buf[260];
    if (have) {
      char esc[180]; size_t e = 0;
      for (const char* p = first; *p && e < sizeof(esc) - 2; p++) {   // it is a header line, but quote it safely
        if (*p == '"' || *p == '\\') esc[e++] = '\\';
        esc[e++] = *p;
      }
      esc[e] = 0;
      snprintf(buf, sizeof(buf), "{\"ok\":true,\"exists\":true,\"bytes\":%u,\"header\":\"%s\"}",
               (unsigned)bytes, esc);
    } else {
      snprintf(buf, sizeof(buf), "{\"ok\":true,\"exists\":false}");
    }
    server.send(200, "application/json", buf);
    return;
  }
  if (!have) { sendJsonError(404, "no soak trace stored"); return; }
  server.sendHeader("Content-Disposition", "attachment; filename=\"splitflap-soak-trace.txt\"");
  server.client().setConnectionTimeout(2000);
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/plain", "");
  traceEmitFile([](const char* c) { server.sendContent(c); wdgWebMs = millis(); });
  server.sendContent("");
}

/* The modules' own firmware, updated over the bus (see modfw.h).
   PUT  /api/modules/firmware         store firmware-update.bin (15,360 bytes, CRC checked)
   GET  /api/modules/firmware         what is stored, and which modules could take it
   POST /api/modules/firmware/start   {"ids":[...]} or {} for every eligible module
   GET  /api/modules/firmware/status  progress, per module
   POST /api/modules/firmware/cancel  stop after the current frame
   POST /api/modules/firmware/probe   {"id":N} -- ask one module's bootloader how it is doing */
static File     mfFile;
static size_t   mfRecvd = 0;
static int      mfErr   = 0;
static char     mfWhy[72] = "";
static void mfAbort(int code) {
  mfErr = code;
  if (mfFile) mfFile.close();
  FFat.remove(MODFW_TMP);
}
static void handleApiModFwRaw() {
  HTTPRaw& raw = server.raw();
  wdgWebMs = millis();
  switch (raw.status) {
    case RAW_START: {
      mfRecvd = 0; mfErr = 0; mfWhy[0] = 0;
      const size_t len = (size_t)server.clientContentLength();
      if (!sfFsReady)                 { mfErr = 503; break; }
      if (gModFw.phase != MODFW_IDLE && gModFw.phase < MODFW_DONE) { mfErr = 409; break; }
      if (len != MODFW_IMAGE_BYTES)   { mfErr = 400; break; }   // the image is exactly this long
      FFat.remove(MODFW_TMP);
      mfFile = FFat.open(MODFW_TMP, "w");
      if (!mfFile) mfErr = 507;
      break;
    }
    case RAW_WRITE:
      if (mfErr || !mfFile) break;
      if (mfRecvd + raw.currentSize > MODFW_IMAGE_BYTES) { mfAbort(413); break; }
      if (mfFile.write(raw.buf, raw.currentSize) != raw.currentSize) { mfAbort(507); break; }
      mfRecvd += raw.currentSize;
      break;
    case RAW_END: {
      if (mfErr) { mfAbort(mfErr); break; }
      mfFile.close();
      if (mfRecvd != MODFW_IMAGE_BYTES) { mfAbort(400); break; }
      uint16_t crc = 0;
      if (!modfwValidateFile(MODFW_TMP, &crc, mfWhy, sizeof(mfWhy))) { mfAbort(422); break; }
      FFat.remove(MODFW_FILE);
      if (!FFat.rename(MODFW_TMP, MODFW_FILE)) { mfAbort(507); break; }
      modfwImageForget();
      printf("[MODFW] image stored: %u bytes, CRC %04X, firmware v%d\n",
             (unsigned)mfRecvd, crc, modfwImageVersion(MODFW_FILE));
      break;
    }
    case RAW_ABORTED: mfAbort(400); break;
  }
}
static void handleApiModFwPut() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (mfErr) {
    char buf[160];
    snprintf(buf, sizeof(buf), "{\"ok\":false,\"error\":\"%s\"}",
             mfWhy[0] ? mfWhy : (mfErr == 400 ? "the image must be exactly 15360 bytes" : "upload failed"));
    server.send(mfErr, "application/json", buf);
    return;
  }
  mfSendStatus();
}
static void handleApiModFwDelete() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (gModFw.phase != MODFW_IDLE && gModFw.phase < MODFW_DONE) { sendJsonError(409, "an update is running"); return; }
  if (sfFsReady) FFat.remove(MODFW_FILE);
  modfwImageForget();
  server.send(200, "application/json", "{\"ok\":true,\"deleted\":true}");
}
/* Streamed, because a wall can hold 255 modules and a row apiece does not belong in a static
   buffer. At 18 modules a fixed 256-byte reply truncated mid-row. */
static void mfSendStatus() {
  server.client().setConnectionTimeout(1500);
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "application/json", "");
  modfwStatusEmit([](const char* c) { server.sendContent(c); wdgWebMs = millis(); });
  server.sendContent("");
}
static void handleApiModFwGet() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  mfSendStatus();
}
static void handleApiModFwStatus() { handleApiModFwGet(); }
static void handleApiModFwStart() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  int ids[MAX_MODULES]; int n = 0;
  if (server.hasArg("plain") && server.arg("plain").length()) {
    JsonDocument doc;
    if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) { sendJsonError(400, "Bad JSON"); return; }
    JsonArrayConst a = doc["ids"].as<JsonArrayConst>();
    for (JsonVariantConst v : a) { if (n < MAX_MODULES) ids[n++] = v.as<int>(); }
  }
  char err[96] = "";
  if (!modfwStart(n ? ids : NULL, n, err, sizeof(err))) { sendJsonError(409, err[0] ? err : "cannot start"); return; }
  mfSendStatus();
}
static void handleApiModFwCancel() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (gModFw.phase == MODFW_IDLE || gModFw.phase >= MODFW_DONE) { sendJsonError(409, "no update running"); return; }
  modfwCancel();
  server.send(200, "application/json", "{\"ok\":true,\"cancelling\":true}");
}
static void handleApiModFwProbe() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) { sendJsonError(400, "Bad JSON"); return; }
  const int id = doc["id"] | -1;
  if (id < 0 || id > 254) { sendJsonError(400, "id required (0-254)"); return; }
  uint8_t ver = 0, reason = 0, flags = 0, board = 0; uint16_t img = 0; int held = 0;
  if (!modfwProbe(id, &ver, &reason, &flags, &img, &held, &board)) {
    char buf[160];
    snprintf(buf, sizeof(buf),
      "{\"ok\":true,\"id\":%d,\"inBootloader\":false,\"note\":\"no answer: the module is running its firmware, or has no bootloader\"}", id);
    server.send(200, "application/json", buf);
    return;
  }
  char buf[250];
  snprintf(buf, sizeof(buf),
    "{\"ok\":true,\"id\":%d,\"inBootloader\":true,\"bootloader\":%d,\"board\":%d,\"reason\":%d,"
    "\"flags\":%d,\"imageCrc\":\"%04X\",\"pagesHeld\":%d,\"pagesNeeded\":%d}",
    id, ver, board ? board : MODFW_BOARD_DEFAULT, reason, flags, img, held, MODFW_PAGES);
  server.send(200, "application/json", buf);
}

/* POST /api/flap/stats {"id":N} -- the module's own snapshot, and nothing else.
   /api/flap/diag returns the same figures but starts a Hall self-test with them, which spins
   the reel for twenty seconds. Since module firmware v33 the snapshot carries the counters
   that matter most for chasing a bus problem -- receive overflows, broadcast replies sent and
   late, checksum failures -- and reading those should not cost a motor test. Nothing here
   moves a flap. */
static void handleApiStats() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) { sendJsonError(400, "Bad JSON"); return; }
  int id = doc["id"] | -1;
  if (id < 0 || id > 254) { sendJsonError(400, "id required (0-254)"); return; }
  if (gProbe.active || gSoak.active) { sendJsonError(409, "a bus probe or soak is running -- wait for it to finish"); return; }
  if (!sfSendAndCaptureQ(id, 1000)) { sendJsonError(504, "no snapshot from that module"); return; }
  char out[300];
  snprintf(out, sizeof(out),
    "{\"ok\":true,\"id\":%d,\"resetCause\":%d,\"bootCount\":%d,\"vcc\":%d,\"eepromOk\":%d,"
    "\"curIndex\":%d,\"rxOverflows\":%d,\"bcastSent\":%d,\"bcastLate\":%d,\"crcErrors\":%d}",
    id, gDiag.q.reset, gDiag.q.boot, gDiag.q.vcc, gDiag.q.ee, gDiag.q.cur,
    gDiag.q.rxOv, gDiag.q.bcSent, gDiag.q.bcLate, gDiag.q.crcErr);
  server.send(200, "application/json", out);
}

/* GET /api/bus/incidents?max=50 -- the last anomalies the bus produced, newest first.
   A counter tells you six frames were discarded; this tells you which module had the bus, what
   it was being asked, how big the frame was and when -- the difference between a number and a
   lead. DELETE clears it, for after a repair. */
static void handleApiIncidents() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  int max = server.hasArg("max") ? server.arg("max").toInt() : 50;
  if (max < 1)   max = 1;
  if (max > 300) max = 300;
  server.client().setConnectionTimeout(1500);
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "application/json", "");
  incidentsEmit([](const char* c) { server.sendContent(c); wdgWebMs = millis(); }, max);
  server.sendContent("");
}
static void handleApiIncidentsClear() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  incidentsClear();
  server.send(200, "application/json", "{\"ok\":true,\"cleared\":true}");
}

/* GET /api/flap/soak/snapshot -- the calibration the soak test read before it wrote anything.
   With ?meta=1, just what is in the file; otherwise the file itself, as a download, so it can
   be kept or replayed later through the ordinary restore upload. */
static void handleApiSoakSnapshot() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  RestoreFileInfo info;
  char err[64] = "";
  bool ok = restoreValidateFile(SOAK_SNAPSHOT_FILE, &info, err, sizeof(err));
  if (server.hasArg("meta")) {
    char buf[224];
    if (ok) snprintf(buf, sizeof(buf),
              "{\"ok\":true,\"exists\":true,\"bytes\":%u,\"modules\":%d,\"entries\":%d,\"created\":\"%s\"}",
              (unsigned)info.bytes, info.modules, info.entries, info.created);
    else    snprintf(buf, sizeof(buf), "{\"ok\":true,\"exists\":false,\"error\":\"%s\"}", err);
    server.send(200, "application/json", buf);
    return;
  }
  if (!ok) { sendJsonError(404, err[0] ? err : "no snapshot stored"); return; }
  File f = FFat.open(SOAK_SNAPSHOT_FILE, "r");
  if (!f) { sendJsonError(500, "cannot open snapshot"); return; }
  server.sendHeader("Content-Disposition", "attachment; filename=\"splitflap-presoak.json\"");
  server.streamFile(f, "application/json");
  f.close();
}

/* POST /api/flap/soak/rollback -- put every module back to the calibration in that snapshot,
   through the same per-entry restore the boot restore uses. For the case the report calls out:
   a value the soak wrote that could not be confirmed put back. */
static void handleApiSoakRollback() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (gSoak.active) { sendJsonError(409, "the soak test is still running"); return; }
  char err[80] = "";
  if (!restoreStartFrom(SOAK_SNAPSHOT_FILE, 0, "soak", err, sizeof(err))) {
    sendJsonError(409, err[0] ? err : "cannot start");
    return;
  }
  server.send(200, "application/json", "{\"ok\":true,\"started\":true,\"source\":\"soak snapshot\"}");
}

/* POST /api/flap/soak/cancel
   Answers once the bus is actually free, not merely once the flag is set: "cancelled" should
   mean the wall is yours again. The task wakes out of whatever it was waiting on and releases
   the hold on its way out; all this does is wait for that, briefly, so the reply can say so.
   The one thing it waits through is a write that has to be put back. */
static void handleApiSoakCancel() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!gSoak.active) { sendJsonError(409, "no soak test running"); return; }
  const unsigned long t0 = millis();
  sfSoakCancel();
  while (gSoak.active && millis() - t0 < 5000UL) { wdgWebMs = millis(); delay(20); }
  // `heldBy` matters: the soak's own hold is gone by now, but the bus can still be held by
  // something else entirely (an open Calibration tab, the manual switch), and "not free"
  // without saying by what reads like the cancel failed.
  char out[128];
  snprintf(out, sizeof(out), "{\"ok\":true,\"cancelled\":true,\"busFree\":%s,\"heldBy\":\"%s\",\"ms\":%lu}",
           busBusy() ? "false" : "true", busReason(), millis() - t0);
  server.send(200, "application/json", out);
}
static void handleApiSoakStatus() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.client().setConnectionTimeout(1500);
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "application/json", "");
  static char chunk[1400]; size_t cl = 0;
  auto put = [&](const char* s) {
    size_t n = strlen(s);
    if (cl + n >= sizeof(chunk)) { chunk[cl] = 0; server.sendContent(chunk); cl = 0; wdgWebMs = millis(); }
    memcpy(chunk + cl, s, n); cl += n;
  };
  char head[400];
  unsigned long now = millis();
  long remaining = gSoak.active ? (long)((gSoak.deadlineMs - now + 999) / 1000) : 0;
  if (remaining < 0) remaining = 0;
  snprintf(head, sizeof(head),
    "{\"ok\":true,\"state\":\"%s\",\"modules\":%d,\"passes\":%d,\"queries\":%d,\"failures\":%d,"
    "\"elapsed\":%lu,\"remaining\":%ld,\"drops\":%lu,\"rejects\":%lu,"
    "\"writes\":%d,\"restoreFail\":%d,\"dups\":%d,\"stray\":%d,"
    "\"snap\":{\"running\":%s,\"ok\":%s,\"done\":%d,\"total\":%d,\"modules\":%d,\"err\":\"%s\"},\"rows\":[",
    gSoak.active ? "running" : (gSoak.done ? (gSoak.cancel ? "cancelled" : "done") : "idle"),
    (int)gSoak.modules, (int)gSoak.passes, (int)gSoak.queries, (int)gSoak.failures,
    (unsigned long)(gSoak.active ? now - gSoak.startedMs : gSoak.elapsedMs), remaining,
    (unsigned long)(gSoak.active ? rxDropped - gSoak.dropsBefore : gSoak.dropsDuring),
    (unsigned long)(gSoak.active ? sfParseRejects - gSoak.rejectsBefore : gSoak.rejectsDuring),
    (int)gSoak.writes, (int)gSoak.restoreFail, (int)gSoak.dups, (int)gSoak.stray,
    gSoak.snapRunning ? "true" : "false", gSoak.snapOkFlag ? "true" : "false",
    (int)gSoak.snapDone, (int)gSoak.snapTotal, (int)gSoak.snapOk, gSoak.snapErr);
  put(head);
  if (gSoak.rows) {
    static char row[360];
    for (int i = 0; i < gSoak.modules; i++) {
      const SoakRow& r = gSoak.rows[i];
      int n = snprintf(row, sizeof(row),
        "%s{\"id\":%d,\"v\":[%d,%d],\"Q\":[%d,%d],\"d\":[%d,%d],\"A\":[%d,%d],\"W\":[%d,%d],\"V\":[%d,%d],\"B\":[%d,%d],"
        "\"max\":%d,\"streak\":%d,\"worst\":%d,\"alt\":%d,\"bad\":%d,\"dup\":%d,\"ww\":%d,"
        "\"fw\":%d,\"late\":%d,\"drops\":%d",
        i ? "," : "", r.id, r.ok[0], r.tries[0], r.ok[1], r.tries[1], r.ok[2], r.tries[2], r.ok[3], r.tries[3],
        r.ok[4], r.tries[4], r.ok[5], r.tries[5], r.ok[6], r.tries[6],
        (int)r.maxLen, (int)r.streak, (int)r.worstStreak, (int)r.altered, (int)r.mangled, (int)r.dup, (int)r.wWhy,
        (int)r.fw, (int)r.late, (int)r.drops);
      if (r.altered)   // what the write leg found before it first wrote, so a hand repair is possible
        n += snprintf(row + n, sizeof(row) - n, ",\"orig\":{\"ho\":%d,\"idx\":%d,\"pos\":%d}",
                      (int)r.origHo, (int)r.origIdx, (int)r.origPos);
      snprintf(row + n, sizeof(row) - n, "}");
      put(row);
    }
  }
  put("]}");
  if (cl) { chunk[cl] = 0; server.sendContent(chunk); }
  server.sendContent("");
}

// POST /api/flap/identify
static void handleApiIdentify() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  DBG("[API] identify all -- clearing registry and broadcasting m*v\n");
  busHold("identify", BUS_BUSY, 20000);       // the staggered reply train must not be stepped on
  // Wipe both the in-memory list and the persisted copy, then re-discover.
  sfModulesClear();
  rs485SendStr("m*v\n");
  server.send(200, "application/json", "{\"ok\":true}");
}

// POST /api/mqtt/test {host?,port?,user?,pass?} -- tries the given (or saved)
// broker settings WITHOUT touching the live connection, so settings can be
// verified before saving. Two phases: TCP reachability (3s cap), then a real
// MQTT CONNECT/CONNACK using a throwaway client. Runs on taskWeb (8KB stack;
// the temporary client objects are small and its packet buffer is heap).
static void handleApiMqttTest() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  char host[64]; int port = cfg.mqttPort;
  char user[48], pass[64];
  strlcpy(host, cfg.mqttHost, sizeof(host));
  strlcpy(user, cfg.mqttUser, sizeof(user));
  strlcpy(pass, cfg.mqttPass, sizeof(pass));
  if (server.hasArg("plain") && server.arg("plain").length() > 1) {
    JsonDocument doc;
    if (deserializeJson(doc, server.arg("plain")) == DeserializationError::Ok) {
      if (doc["host"].is<const char*>()) strlcpy(host, doc["host"] | "", sizeof(host));
      if (doc["port"].is<int>())         port = doc["port"] | cfg.mqttPort;
      if (doc["user"].is<const char*>()) strlcpy(user, doc["user"] | "", sizeof(user));
      // A blank password is the form's untouched box, i.e. "the one you have" -- as long as
      // it is for the stored username. Testing with an empty one instead reported "bad
      // credentials" for a configuration that was working, which sent people to retype it.
      const char* p = doc["pass"] | "";
      if (p[0] || strcmp(user, cfg.mqttUser) != 0) strlcpy(pass, p, sizeof(pass));
    }
  }
  if (!host[0]) { sendJsonError(400, "no broker host configured"); return; }
  DBG("[MQTT] testing %s:%d\n", host, port);

  wdgWebMs = millis();
  WiFiClient testNet;
  // Phase 1: TCP reachability with an explicit 3s cap.
  if (!testNet.connect(host, (uint16_t)port, 3000)) {
    server.send(200, "application/json",
      "{\"ok\":false,\"tcp\":false,\"mqtt\":false,"
      "\"error\":\"TCP connect failed (host/port unreachable)\"}");
    return;
  }
  wdgWebMs = millis();
  // Phase 2: real MQTT CONNECT on the already-open socket. PubSubClient skips
  // its own TCP connect when the client is connected, so this only exchanges
  // CONNECT/CONNACK. CONNACK from a live broker arrives in milliseconds.
  PubSubClient testMq(testNet);
  testMq.setBufferSize(128);   // CONNECT/CONNACK only -- keep the heap use tiny
  // PubSubClient waits for the CONNACK in a loop that never yields, for its socket timeout --
  // 15 s by default. Something that accepts the TCP connection and then says nothing (a TLS
  // listener, the wrong service on that port, a proxy with a dead backend) therefore pinned
  // this task for 15 s with the idle task starved, and the task watchdog (5 s, panic) reset
  // the board: pressing "Test" on a wrong port rebooted the gateway. 3 s is inside the
  // watchdog and far longer than any live broker takes.
  testMq.setSocketTimeout(3);
  bool mqOk;
  if (user[0]) mqOk = testMq.connect("sfgw-test", user, pass);
  else         mqOk = testMq.connect("sfgw-test");
  int state = testMq.state();
  testMq.disconnect();
  testNet.stop();
  wdgWebMs = millis();

  const char* why = "";
  switch (state) {                       // PubSubClient state codes
    case  0: why = "connected";                       break;
    case  1: why = "bad protocol version";            break;
    case  2: why = "client id rejected";              break;
    case  3: why = "broker unavailable";              break;
    case  4: why = "bad username or password";        break;
    case  5: why = "not authorized";                  break;
    case -2: why = "network failed during handshake"; break;
    case -4: why = "broker did not respond (timeout)";break;
    default: why = "connection failed";               break;
  }
  char out[160];
  snprintf(out, sizeof(out),
    "{\"ok\":%s,\"tcp\":true,\"mqtt\":%s,\"state\":%d,\"detail\":\"%s\"}",
    mqOk ? "true" : "false", mqOk ? "true" : "false", state, why);
  server.send(200, "application/json", out);
}

// GET/POST /api/maintenance
static void handleApiMaintenance() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  // GET returns current state; POST {"on":true|false} sets it.
  if (server.method() == HTTP_POST) {
    if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
    JsonDocument doc;
    if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
      sendJsonError(400, "Bad JSON"); return;
    }
    if (!doc["on"].is<bool>()) { sendJsonError(400, "'on' (bool) required"); return; }
    gMaintenanceMode = doc["on"].as<bool>();
    // The manual switch is one hold among the automatic ones (bus.h): busy, with no expiry,
    // for a long session no single operation covers. Turning it off releases only this hold.
    if (gMaintenanceMode) busHold("maintenance", BUS_BUSY, 0); else busRelease("maintenance");
    printf("[MAINT] Maintenance mode %s\n", gMaintenanceMode ? "ENABLED" : "disabled");
    mqttPublishStateTopics();
  }
  char out[40];
  snprintf(out, sizeof(out), "{\"ok\":true,\"on\":%s}",
           gMaintenanceMode ? "true" : "false");
  server.send(200, "application/json", out);
}

// GET returns Quiet Time state; POST {"on":true|false} sets it.
static void handleApiQuiet() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (server.method() == HTTP_POST) {
    if (contentGate()) return;     // quiet ON homes the wall: content, by any other name
    if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
    JsonDocument doc;
    if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
      sendJsonError(400, "Bad JSON"); return;
    }
    if (!doc["on"].is<bool>()) { sendJsonError(400, "'on' (bool) required"); return; }
    bool on = doc["on"].as<bool>();
    // The schedule wins inside its window: refuse a manual OFF here too (see the
    // MQTT handler for the rationale). Disable the schedule to override.
    if (!on && quietSchedInWindow()) {
      printf("[QUIET] REST quiet OFF ignored -- schedule active (in window)\n");
    } else {
      sfSetQuietTime(on);
    }
    mqttPublishStateTopics();
  }
  // homeCheck: whether every reel reached its blank flap the last time quiet began (modules.h).
  char chk[176];
  sfHomeCheckJson(chk, sizeof(chk));
  char out[232];
  snprintf(out, sizeof(out), "{\"ok\":true,\"on\":%s,\"homeCheck\":%s}",
           gQuietTime ? "true" : "false", chk);
  server.send(200, "application/json", out);
}

// GET/POST /api/quiet/schedule  -- daily Quiet-Time schedule (v3.0).
// The schedule is evaluated once a second in taskRTC; when the current local
// time enters/leaves the window, Quiet Time is toggled automatically.
static void handleApiQuietSchedule() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (server.method() == HTTP_POST) {
    if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
    JsonDocument doc;
    if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
      sendJsonError(400, "Bad JSON"); return;
    }
    if (doc["enabled"].is<bool>())        cfg.quietSchedEnabled = doc["enabled"].as<bool>();
    if (doc["start"].is<const char*>())   strlcpy(cfg.quietStart, doc["start"].as<const char*>(), sizeof(cfg.quietStart));
    if (doc["end"].is<const char*>())     strlcpy(cfg.quietEnd,   doc["end"].as<const char*>(),   sizeof(cfg.quietEnd));
    if (doc["days"].is<int>())            cfg.quietDays = (uint8_t)(doc["days"].as<int>() & 0x7F);
    if (doc["offset"].is<int>()) {        // browser's UTC offset (minutes east of UTC)
      int o = doc["offset"].as<int>();
      if (o < -720) o = -720;             // clamp to the valid TZ range (UTC-12:00 .. UTC+14:00)
      if (o >  840) o =  840;
      cfg.quietTzOffsetMin = (int16_t)o;
    }
    saveConfig();
    DBG("[CFG] Quiet schedule %s %s-%s days=0x%02X tzoff=%dmin\n",
        cfg.quietSchedEnabled ? "on" : "off", cfg.quietStart, cfg.quietEnd,
        cfg.quietDays, (int)cfg.quietTzOffsetMin);
  }
  JsonDocument out;
  out["enabled"] = cfg.quietSchedEnabled;
  out["start"]   = cfg.quietStart;
  out["end"]     = cfg.quietEnd;
  out["days"]    = cfg.quietDays;
  out["offset"]  = cfg.quietTzOffsetMin;   // browser's UTC offset, echoed back for the client
  char buf[128];
  serializeJson(out, buf, sizeof(buf));
  server.send(200, "application/json", buf);
}

/* The dashboard's own tabs, as deep links (the hash the nav's router accepts --
   NOT the pane id: "calibration", not "calib"). Advertised to the companion at
   registration so its nav can link exactly the tabs this firmware has, instead of
   a list hard-coded over there that goes stale whenever this one changes. Keep in
   step with the <nav> in web_ui.h and the M map beside it. -- v3.4 */
static const char* const GW_TAB_ID[]  = {"modules", "display", "calibration",
                                         "monitor", "settings", "status"};
static const char* const GW_TAB_LBL[] = {"Modules", "Display", "Calibration",
                                         "Monitor", "Settings", "Status"};
static const size_t GW_TAB_N = sizeof(GW_TAB_ID) / sizeof(GW_TAB_ID[0]);

// Store the tab list a companion advertised, re-serialised into gCompanionTabs.
// Anything malformed, oversized, or over the caps leaves the buffer EMPTY rather
// than half-filled: the dashboard then falls back to its built-in companion tabs,
// which is the same behaviour as an older companion that advertises nothing.
static void storeCompanionTabs(JsonArrayConst tabs) {
  gCompanionTabs[0] = '\0';
  if (tabs.isNull() || tabs.size() == 0 || tabs.size() > COMPANION_TABS_MAX_N) return;

  JsonDocument out;
  JsonArray arr = out.to<JsonArray>();
  for (JsonObjectConst t : tabs) {
    const char* id  = t["id"].is<const char*>()    ? t["id"].as<const char*>()    : nullptr;
    const char* lbl = t["label"].is<const char*>() ? t["label"].as<const char*>() : nullptr;
    if (!id || !lbl || !id[0] || !lbl[0]) return;
    if (strlen(id) > COMPANION_TAB_ID_MAX || strlen(lbl) > COMPANION_TAB_LBL_MAX) return;
    // The id lands in a URL hash and the label in the nav, so keep both to plain
    // printable ASCII -- no quotes, no control characters, nothing to escape.
    for (const char* p = id; *p; p++)
      if (!isalnum((unsigned char)*p) && *p != '-' && *p != '_') return;
    for (const char* p = lbl; *p; p++)
      if ((unsigned char)*p < 0x20 || (unsigned char)*p > 0x7e || *p == '"' || *p == '\\') return;
    JsonObject e = arr.add<JsonObject>();
    e["id"]    = id;
    e["label"] = lbl;
  }
  if (measureJson(out) >= sizeof(gCompanionTabs)) return;   // would not fit: advertise nothing
  serializeJson(out, gCompanionTabs, sizeof(gCompanionTabs));
}

// GET/POST /api/companion  -- the companion app registers its URL here (v3.0)
// and heartbeats its running status. The URL is persisted (only rewritten to
// NVS when it changes, to avoid flash wear from heartbeats); the status is
// runtime-only. An empty url deregisters.
//
// v3.4: the POST may carry `tabs` -- the deep links the companion's own UI has --
// and the response always carries `gwTabs`, this firmware's. Either side may say
// nothing (an older peer), in which case the other falls back to its built-in list.
static void handleApiCompanion() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (server.method() == HTTP_POST) {
    if (!server.hasArg("plain")) { sendJsonError(400, "No body"); return; }
    JsonDocument doc;
    if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
      sendJsonError(400, "Bad JSON"); return;
    }
    if (doc["url"].is<const char*>()) {
      const char* url = doc["url"].as<const char*>();
      if (strcmp(url, cfg.companionUrl) != 0) {
        // Apply to RAM now -- the companion tabs must light up immediately -- but do
        // NOT saveConfig() here. Two companions registering against one gateway flip
        // this value on every heartbeat, and an unconditional save made that an NVS
        // write every ~30 s for as long as both were up. taskNetwork persists it once
        // the value has held still (COMPANION_SAVE_DEBOUNCE_MS); a contested URL never
        // reaches flash, which is what we want.
        strlcpy(cfg.companionUrl, url, sizeof(cfg.companionUrl));
        gCompanionUrlDirty   = true;
        gCompanionUrlDirtyMs = millis();   // restart the clock on EVERY change
        DBG("[CFG] Companion URL set to %s\n", cfg.companionUrl);
      }
      if (url[0] == '\0') {                                                      // deregister
        gCompanionStatus[0] = '\0'; gCompanionTabs[0] = '\0'; gCompanionSeenMs = 0;
      } else gCompanionSeenMs = millis();
    }
    // A companion that advertises its tabs re-sends them on every heartbeat, so
    // this is a plain overwrite. One that never mentions `tabs` leaves whatever we
    // hold alone -- a heartbeat carrying only a status must not wipe the list.
    if (doc["tabs"].is<JsonArrayConst>()) storeCompanionTabs(doc["tabs"].as<JsonArrayConst>());
    if (doc["status"].is<const char*>()) {
      // Copy + sanitise so the string is always JSON-safe when echoed back.
      const char* st = doc["status"].as<const char*>();
      size_t n = 0;
      for (size_t i = 0; st[i] && n < sizeof(gCompanionStatus) - 1; i++) {
        char c = st[i];
        if (c == '"' || c == '\\') c = '\'';
        if ((unsigned char)c < 0x20) c = ' ';
        gCompanionStatus[n++] = c;
      }
      gCompanionStatus[n] = '\0';
      gCompanionSeenMs = millis();
    }
  }
  JsonDocument out;
  out["url"]    = cfg.companionUrl;
  out["status"] = gCompanionStatus;
  // The companion's tabs, for the dashboard's nav. Already valid JSON (we wrote
  // it with serializeJson), so splice it in verbatim rather than re-parsing it.
  // Empty array = this companion never advertised any; the dashboard then uses
  // its built-in list.
  out["tabs"]   = serialized(gCompanionTabs[0] ? gCompanionTabs : "[]");
  // ...and ours, for the companion's nav.
  JsonArray gw = out["gwTabs"].to<JsonArray>();
  for (size_t i = 0; i < GW_TAB_N; i++) {
    JsonObject e = gw.add<JsonObject>();
    e["id"]    = GW_TAB_ID[i];
    e["label"] = GW_TAB_LBL[i];
  }
  // Sized for the worst case: a full-size companion list (384) + our gwTabs (~300)
  // + the URL (128) + the status (80) + keys. A String would heap-allocate on every
  // heartbeat, and the dashboard polls this endpoint every 4 s.
  char buf[COMPANION_TABS_MAX + 768];
  serializeJson(out, buf, sizeof(buf));
  server.send(200, "application/json", buf);
}

/* ----------------------------------------------------------
   Companion settings blob  (v3.1)

   A stateless companion keeps its settings/playlists/triggers here instead of on
   its own disk. The payload is gzip(minified JSON) whose schema belongs entirely
   to the companion -- the gateway stores the bytes verbatim and never parses them.

   The body is binary, which rules out server.arg("plain"): the WebServer copies a
   non-form body through String(char*), so it would stop at the first NUL byte --
   and a gzip header carries one at offset 3. Instead the PUT registers an upload
   callback, which makes the WebServer take its "raw" path and stream the body to
   us in HTTP_RAW_BUFLEN chunks. handleApiCompanionSettingsRaw writes those chunks
   straight to a temp file; handleApiCompanionSettingsPut then sends the response.
---------------------------------------------------------- */
static File   compFile;          // temp file, open across the RAW_WRITE chunks
static size_t compRecvd = 0;     // bytes written so far this request
static int    compErr   = 0;     // 0 = ok, else the HTTP status to report

// Give up on the transfer: close + delete the temp file, remember the status.
// The WebServer keeps draining the socket either way (we cannot stop its read
// loop), so every later chunk is simply dropped and the response still lands.
static void compAbort(int status) {
  if (compFile) compFile.close();
  if (sfFsReady) FFat.remove(COMPANION_TMP);
  compErr = status;
}

// PUT /api/companion/settings -- raw body callback (one call per chunk)
static void handleApiCompanionSettingsRaw() {
  HTTPRaw& raw = server.raw();
  wdgWebMs = millis();          // a slow client must not trip the web watchdog

  switch (raw.status) {
    case RAW_START: {
      compRecvd = 0;
      compErr   = 0;
      size_t len = (size_t)server.clientContentLength();
      // Decide before opening anything, so a bad request never touches flash.
      if (!sfFsReady)                  { compErr = 503; break; }  // no filesystem mounted
      if (len == 0)                    { compErr = 400; break; }  // nothing to store
      if (len > COMPANION_MAX_BYTES)   { compErr = 413; break; }
      FFat.remove(COMPANION_TMP);                                 // clear a stale temp file
      compFile = FFat.open(COMPANION_TMP, "w");
      if (!compFile) compErr = 507;
      break;
    }

    case RAW_WRITE:
      if (compErr || !compFile) break;                         // already failed -- drain
      // Content-Length was checked up front, but a body may overrun it; re-check
      // so a lying header still cannot fill the flash.
      if (compRecvd + raw.currentSize > COMPANION_MAX_BYTES) { compAbort(413); break; }
      if (compFile.write(raw.buf, raw.currentSize) != raw.currentSize) { compAbort(507); break; }
      compRecvd += raw.currentSize;
      break;

    case RAW_END:
      if (compErr) { compAbort(compErr); break; }              // reuse the cleanup path
      compFile.close();
      // A truncated body (fewer bytes than promised) must not overwrite good settings.
      if (compRecvd != (size_t)server.clientContentLength()) { compAbort(400); break; }
      // Publish atomically: the old blob survives intact until the rename lands.
      FFat.remove(COMPANION_FILE);
      if (!FFat.rename(COMPANION_TMP, COMPANION_FILE)) { compAbort(507); break; }
      DBG("[CFG] Companion settings stored (%u bytes)\n", (unsigned)compRecvd);
      break;

    case RAW_ABORTED:
      compAbort(400);
      break;
  }
}

// PUT /api/companion/settings -- response, after the raw body has been consumed
static void handleApiCompanionSettingsPut() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  int err = compErr;
  compErr = 0;                  // never leak this request's verdict into the next
  switch (err) {
    case 0:   break;
    case 400: sendJsonError(400, "Empty or truncated body"); return;
    case 413: sendJsonError(413, "Settings blob too large"); return;
    case 503: sendJsonError(503, "No filesystem");         return;
    default:  sendJsonError(507, "Write failed");          return;
  }
  char buf[64];
  snprintf(buf, sizeof(buf), "{\"ok\":true,\"bytes\":%u}", (unsigned)compRecvd);
  server.send(200, "application/json", buf);
}

// GET /api/companion/settings -- hand the stored blob back byte-for-byte
static void handleApiCompanionSettingsGet() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.sendHeader("Cache-Control", "no-store");
  if (!sfFsReady || !FFat.exists(COMPANION_FILE)) { sendJsonError(404, "No settings stored"); return; }
  File f = FFat.open(COMPANION_FILE, "r");
  if (!f) { sendJsonError(404, "No settings stored"); return; }
  size_t n = f.size();
  if (n == 0) { f.close(); sendJsonError(404, "No settings stored"); return; }

  wdgWebMs = millis();
  server.client().setConnectionTimeout(3000);   // cap per-write blocking (see handleRoot:
                                               // setTimeout() here was a no-op)
  server.setContentLength(n);
  // Deliberately NOT "Content-Encoding: gzip": these bytes are the payload, not a
  // transfer encoding of it. Declaring the encoding would make HTTP clients gunzip
  // the body transparently, and the companion -- which decompresses itself -- would
  // then be handed plain JSON it tries to decompress again.
  server.send(200, "application/gzip", "");
  uint8_t buf[512];
  while (size_t got = f.read(buf, sizeof(buf))) {
    server.sendContent((const char*)buf, got);
    wdgWebMs = millis();
  }
  f.close();
}

/* ----------------------------------------------------------
   Restore on boot (v3.12) -- see restore.h
---------------------------------------------------------- */
static void sendRestoreStatus(int code) {
  static char out[640];   // static: off taskWeb's stack
  restoreStatusJson(out, sizeof(out), true);
  server.send(code, "application/json", out);
}

// GET /api/restore -- the setting, the stored file, and the progress of the current/last run
static void handleApiRestoreGet() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  sendRestoreStatus(200);
}

// POST /api/restore/run {"delay":0} -- replay the stored backup now (delay in seconds)
static void handleApiRestoreRun() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  int delay = 0;
  if (server.hasArg("plain") && server.arg("plain").length()) {
    JsonDocument doc;
    if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
      sendJsonError(400, "Bad JSON"); return;
    }
    delay = doc["delay"] | 0;
    if (delay < 0) delay = 0;
    if (delay > RESTORE_MAX_DELAY_S) delay = RESTORE_MAX_DELAY_S;
  }
  char err[64];
  if (!restoreStart((unsigned long)delay * 1000UL, "manual", err, sizeof(err))) {
    sendJsonError(restoreBusy() ? 409 : 404, err); return;
  }
  sendRestoreStatus(200);
}

// POST /api/restore/cancel -- stop a running replay after its current step
static void handleApiRestoreCancel() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!restoreCancel()) { sendJsonError(409, "no restore running"); return; }
  sendRestoreStatus(200);
}

// DELETE /api/restore/backup -- forget the stored backup (the setting is left as it is;
// an enabled restore with no file simply logs and skips at boot, without locking anything)
static void handleApiRestoreBackupDelete() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!restoreDeleteFile()) { sendJsonError(409, "restore in progress"); return; }
  sendRestoreStatus(200);
}

/* PUT /api/restore/backup -- store a calibration backup for restore-on-boot.
   Streams the body the same way the companion blob does (raw path, temp file, rename): a
   JSON body has no NUL byte, but a 64-module backup is ~45 KB and the String path would
   drag that through the internal heap. Unlike the blob this one is PARSED before it is
   accepted -- the temp file must be a backup with at least one usable module, and only
   then is it renamed over the live copy, so a bad upload never replaces a good backup. */
static File   rbFile;            // temp file, open across the RAW_WRITE chunks
static size_t rbRecvd = 0;       // bytes written so far this request
static int    rbErr   = 0;       // 0 = ok, else the HTTP status to report
static char   rbWhy[64] = "";    // validation failure reason (422)

static void rbAbort(int status) {
  if (rbFile) rbFile.close();
  if (sfFsReady) FFat.remove(RESTORE_TMP);
  rbErr = status;
}

static void handleApiRestoreBackupRaw() {
  HTTPRaw& raw = server.raw();
  wdgWebMs = millis();
  switch (raw.status) {
    case RAW_START: {
      rbRecvd = 0; rbErr = 0; rbWhy[0] = 0;
      size_t len = (size_t)server.clientContentLength();
      if (!sfFsReady)               { rbErr = 503; break; }
      if (restoreBusy())            { rbErr = 409; break; }   // not under a running replay
      if (len == 0)                 { rbErr = 400; break; }
      if (len > RESTORE_MAX_BYTES)  { rbErr = 413; break; }
      FFat.remove(RESTORE_TMP);
      rbFile = FFat.open(RESTORE_TMP, "w");
      if (!rbFile) rbErr = 507;
      break;
    }
    case RAW_WRITE:
      if (rbErr || !rbFile) break;                             // already failed -- drain
      if (rbRecvd + raw.currentSize > RESTORE_MAX_BYTES) { rbAbort(413); break; }
      if (rbFile.write(raw.buf, raw.currentSize) != raw.currentSize) { rbAbort(507); break; }
      rbRecvd += raw.currentSize;
      break;
    case RAW_END: {
      if (rbErr) { rbAbort(rbErr); break; }
      rbFile.close();
      if (rbRecvd != (size_t)server.clientContentLength()) { rbAbort(400); break; }
      RestoreFileInfo info;
      if (!restoreValidateFile(RESTORE_TMP, &info, rbWhy, sizeof(rbWhy))) { rbAbort(422); break; }
      wdgWebMs = millis();
      FFat.remove(RESTORE_FILE);
      if (!FFat.rename(RESTORE_TMP, RESTORE_FILE)) { rbAbort(507); break; }
      restoreRefreshFileInfo();
      printf("[RESTORE] backup stored: %d module(s), %u bytes\n",
             gRestoreFile.modules, (unsigned)rbRecvd);
      break;
    }
    case RAW_ABORTED:
      rbAbort(400);
      break;
  }
}

static void handleApiRestoreBackupPut() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  int err = rbErr;
  rbErr = 0;                    // never leak this request's verdict into the next
  switch (err) {
    case 0:   break;
    case 400: sendJsonError(400, "Empty or truncated body"); return;
    case 409: sendJsonError(409, "restore in progress");     return;
    case 413: sendJsonError(413, "Backup too large");        return;
    case 422: sendJsonError(422, rbWhy);                     return;
    case 503: sendJsonError(503, "No filesystem");           return;
    default:  sendJsonError(507, "Write failed");            return;
  }
  sendRestoreStatus(200);
}

static void handleApiPerf() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  const bool reset = server.hasArg("reset");
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "application/json", "");
  perfEmit([](const char* c) { server.sendContent(c); });
  server.sendContent("");
  if (reset) perfReset();
}

// GET /api/mqtt/log -- the connection history (mqtt.h): what the broker session and the WiFi
// link under it have done, newest first, and the last drop on its own so a run of retries
// cannot push it out of sight. Read-only, never gated.
static void connEventJson(const ConnEvent& e, uint8_t bootNow, uint32_t nowEpoch, uint32_t nowUp,
                          char* out, size_t len) {
  char why[96];
  connEventWhy(e, why, sizeof(why));
  // How long ago: by the clock when both ends have one, else by uptime within this boot.
  long ago = -1;
  if (e.epoch && nowEpoch >= e.epoch)   ago = (long)(nowEpoch - e.epoch);
  else if (e.boot == bootNow && nowUp >= e.upS) ago = (long)(nowUp - e.upS);
  int n = snprintf(out, len,
    "{\"kind\":\"%s\",\"t\":%lu,\"up\":%lu,\"ago\":%ld,\"thisBoot\":%s,\"rc\":%d,\"n\":%u,"
    "\"rssi\":%d,\"why\":\"%s\"",
    connEventKind(e.kind), (unsigned long)e.epoch, (unsigned long)e.upS, ago,
    e.boot == bootNow ? "true" : "false", (int)e.rc, (unsigned)e.n, (int)e.rssi, why);
  if (n < 0 || (size_t)n >= len) { strlcpy(out, "{}", len); return; }
  if (e.kind == CEV_SETTINGS) {
    const IPAddress ip(e.arg);
    n += snprintf(out + n, len - n, ",\"ip\":\"%s\",\"password\":\"%s\"", ip.toString().c_str(),
                  (e.flags & CSET_PASS_CHANGED) ? "changed" : (e.flags & CSET_PASS_CLEARED) ? "cleared" :
                  (e.flags & CSET_PASS_KEPT) ? "kept" : "unchanged");
  } else if (e.kind == CEV_MQTT_FAILED) {
    // Link evidence (mqtt.h): at how many of the folded attempts the router answered a ping,
    // and how long since a web request last got through. Absent on rows that were not probed.
    if (e.flags & CLNK_PROBED) {
      n += snprintf(out + n, len - n, ",\"routerOk\":%u,\"routerSilent\":%u,\"routerKnown\":%s,\"noIp\":%s",
                    (unsigned)e.gwOk, (unsigned)e.gwNo, (e.flags & CLNK_NOBASE) ? "false" : "true",
                    (e.flags & CLNK_NOIP) ? "true" : "false");
      if (e.webIdle != 0xFFFF) n += snprintf(out + n, len - n, ",\"webIdle\":%u", (unsigned)e.webIdle);
    }
  } else if (e.kind != CEV_BOOT && e.kind != CEV_REJOIN) {
    // seconds the state that just ended had lasted: the session (lost/closed), the outage
    // (mqtt-up, wifi-up), the association (wifi-down)
    n += snprintf(out + n, len - n, ",\"after\":%lu", (unsigned long)e.arg);
  }
  if ((size_t)n < len - 1) { out[n++] = '}'; out[n] = 0; }
}

static void handleApiMqttLog() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  static ConnEvent ev[CONN_LOG_SIZE];           // taskWeb only: not on its stack
  ConnEvent drop; uint8_t boot = 0;
  const int n = connLogCopy(ev, CONN_LOG_SIZE, &drop, &boot);
  const uint32_t nowEpoch = (uint32_t)rtcEpochNow();
  const uint32_t nowUp    = (uint32_t)(millis() / 1000UL);
  static char row[360];
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "application/json", "");
  snprintf(row, sizeof(row),
    "{\"ok\":true,\"configured\":%s,\"connected\":%s,\"forS\":%lu,\"passwordSet\":%s,"
    "\"connects\":%lu,\"drops\":%lu,\"failures\":%lu,\"uptime\":%lu,\"now\":%lu,\"lastDrop\":",
    cfg.mqttHost[0] ? "true" : "false", gMqttUp ? "true" : "false",
    gMqttSinceMs ? (unsigned long)((millis() - gMqttSinceMs) / 1000UL) : (unsigned long)nowUp,
    cfg.mqttPass[0] ? "true" : "false",
    (unsigned long)gMqttConnects, (unsigned long)gMqttDrops, (unsigned long)gMqttFails,
    (unsigned long)nowUp, (unsigned long)nowEpoch);
  server.sendContent(row);
  if (drop.kind == CEV_MQTT_LOST) { connEventJson(drop, boot, nowEpoch, nowUp, row, sizeof(row)); server.sendContent(row); }
  else server.sendContent("null");
  server.sendContent(",\"events\":[");
  for (int i = 0; i < n; i++) {
    if (i) server.sendContent(",");
    connEventJson(ev[i], boot, nowEpoch, nowUp, row, sizeof(row));
    server.sendContent(row);
  }
  server.sendContent("]}");
  server.sendContent("");
}

void webInit() {
  static const char* COLLECT_HDRS[] = { "If-None-Match", "X-SF-Client" };
  server.collectHeaders(COLLECT_HDRS, 2);   // conditional GETs, and the dashboard's X-SF-Client tag
  // Every request is timed and attributed (perf.h). The address is taken BEFORE the handler
  // runs: by the time it returns the client may already be gone.
  server.addMiddleware([](WebServer& s, Middleware::Callback next) {
    const uint32_t ip = (uint32_t)s.client().remoteIP();
    // TCP_NODELAY on every accepted socket. The server writes a response as several small
    // sends -- a chunked sendContent() alone is three (size line, data, CRLF) -- and with
    // Nagle on, each send after the first WAITS for the previous one to be ACKed. On this board
    // that ACK arrives over WiFi, so every extra send cost 20-300 ms of this task doing
    // nothing: /api/flap/modules, five sendContent calls for 2.7 KB, averaged 322 ms and
    // peaked at 1.7 s, during which the one-connection server served nobody else.
    s.client().setNoDelay(true);
    server.chunkReset();                 // nothing from an abandoned response leaks into this one
    char uri[40];
    strlcpy(uri, s.uri().c_str(), sizeof(uri));        // cleared once the handler returns
    // A JSON body is parsed into the INTERNAL heap, after the server has already read all of
    // it into a String there: a 40 KB body costs ~40 KB twice, on a board with ~110 KB free
    // and a supervisor that reboots under 20. The largest legitimate one (a 512-frame batch,
    // a 255-cell page) is under 10 KB. The big uploads -- firmware, a backup, the companion's
    // settings -- are streamed to flash by their own handlers and never appear as "plain".
    if (s.clientContentLength() > 24576 && s.hasArg("plain")) {
      s.sendHeader("Access-Control-Allow-Origin", "*");
      s.send(413, "application/json", "{\"ok\":false,\"error\":\"request body too large (24 KB max)\"}");
      perfNoteRequest(uri, ip, 0, 0);
      return true;
    }
    const uint32_t low0 = ESP.getMinFreeHeap();
    const uint32_t t0 = millis();
    const bool r = next();
    const uint32_t low1 = ESP.getMinFreeHeap();
    perfNoteRequest(uri, ip, millis() - t0, low1 < low0 ? low1 : 0);
    return r;
  });
  server.on("/api/perf",             HTTP_GET,     handleApiPerf);
  server.on("/",                     HTTP_GET,     handleRoot);
  server.on("/favicon.svg",          HTTP_GET,     handleFavicon);
  server.on("/logo.svg",             HTTP_GET,     handleLogo);
  // v3.5: one route per UI language, "/lang/<code>". Registering them individually
  // (rather than parsing a path parameter) keeps the URI matcher plain and makes an
  // unknown code fall through to the normal 404. English is never registered -- it is
  // the text already in the page.
  for (size_t i = 0; i < UI_LANG_COUNT; i++) {
    server.on((String("/lang/") + UI_LANGS[i].code).c_str(), HTTP_GET, [i]() { handleLang(i); });
  }
  server.on("/ota",                  HTTP_GET,     handleOTAPage);
  server.on("/api/ota/upload",       HTTP_POST,    sendOTAUploadResult, handleOTAUpload);
  server.on("/api/rs485/messages",   HTTP_GET,     handleApiMessages);
  server.on("/api/rs485/send",       HTTP_POST,    CONTENTGATED(handleApiSend));
  server.on("/api/rs485/send",       HTTP_OPTIONS, handleOptions);
  server.on("/api/rs485/batch",      HTTP_POST,    CONTENTGATED(handleApiSendBatch));
  server.on("/api/rs485/batch",      HTTP_OPTIONS, handleOptions);
  server.on("/api/flap/modules",     HTTP_GET,     handleApiModules);
  server.on("/api/display/state",    HTTP_GET,     handleApiDisplayState);
  server.on("/api/display/cells",    HTTP_POST,    CONTENTGATED(handleApiDisplayCells));
  server.on("/api/display/cells",    HTTP_OPTIONS, handleOptions);
  server.on("/api/flap/identify",    HTTP_POST,    BUSGATED(handleApiIdentify));
  server.on("/api/flap/identify",    HTTP_OPTIONS, handleOptions);
  server.on("/api/flap/char",        HTTP_POST,    CONTENTGATED(handleApiChar));
  server.on("/api/flap/char",        HTTP_OPTIONS, handleOptions);
  server.on("/api/flap/index",       HTTP_POST,    CONTENTGATED(handleApiIndex));
  server.on("/api/flap/index",       HTTP_OPTIONS, handleOptions);
  server.on("/api/flap/text",        HTTP_POST,    CONTENTGATED(handleApiText));
  server.on("/api/flap/text",        HTTP_OPTIONS, handleOptions);
  server.on("/api/flap/home",        HTTP_POST,    MAINTGATED(handleApiHome));
  server.on("/api/flap/home",        HTTP_OPTIONS, handleOptions);
  server.on("/api/flap/calibrate",   HTTP_POST,    BUSGATED(handleApiCalibrate));
  server.on("/api/flap/calibrate",   HTTP_OPTIONS, handleOptions);
  server.on("/api/flap/calibrate/status", HTTP_GET, handleApiCalibrateStatus);
  server.on("/api/flap/diag",        HTTP_POST,    BUSGATED(handleApiDiag));
  server.on("/api/flap/diag",        HTTP_OPTIONS, handleOptions);
  server.on("/api/flap/diag/mech",   HTTP_POST,    BUSGATED(handleApiDiagMech));
  server.on("/api/flap/diag/mech",   HTTP_OPTIONS, handleOptions);
  server.on("/api/flap/diag/status", HTTP_GET,     handleApiDiagStatus);
  server.on("/api/flap/probe",       HTTP_POST,    BUSGATED(handleApiProbe));
  server.on("/api/flap/probe",       HTTP_OPTIONS, handleOptions);
  server.on("/api/flap/probe/status",HTTP_GET,     handleApiProbeStatus);
  server.on("/api/flap/soak",        HTTP_POST,    BUSGATED(handleApiSoak));
  server.on("/api/flap/soak",        HTTP_OPTIONS, handleOptions);
  server.on("/api/flap/soak/cancel", HTTP_POST,    handleApiSoakCancel);
  server.on("/api/flap/soak/status", HTTP_GET,     handleApiSoakStatus);
  server.on("/api/flap/soak/snapshot", HTTP_GET,    handleApiSoakSnapshot);
  server.on("/api/modules/firmware",        HTTP_GET,     handleApiModFwGet);
  server.on("/api/modules/firmware",        HTTP_PUT,     handleApiModFwPut, handleApiModFwRaw);
  server.on("/api/modules/firmware",        HTTP_DELETE,  handleApiModFwDelete);
  server.on("/api/modules/firmware",        HTTP_OPTIONS, handleOptions);
  server.on("/api/modules/firmware/start",  HTTP_POST,    BUSGATED(handleApiModFwStart));
  server.on("/api/modules/firmware/start",  HTTP_OPTIONS, handleOptions);
  server.on("/api/modules/firmware/status", HTTP_GET,     handleApiModFwStatus);
  server.on("/api/modules/firmware/cancel", HTTP_POST,    handleApiModFwCancel);
  server.on("/api/modules/firmware/probe",  HTTP_POST,    BUSGATED(handleApiModFwProbe));
  server.on("/api/modules/firmware/probe",  HTTP_OPTIONS, handleOptions);
  server.on("/api/flap/stats",         HTTP_POST,    BUSGATED(handleApiStats));
  server.on("/api/flap/stats",         HTTP_OPTIONS, handleOptions);
  server.on("/api/flap/soak/log",      HTTP_GET,     handleApiSoakLog);
  server.on("/api/bus/incidents",      HTTP_GET,     handleApiIncidents);
  server.on("/api/bus/incidents",      HTTP_DELETE,  handleApiIncidentsClear);
  server.on("/api/bus/incidents",      HTTP_OPTIONS, handleOptions);
  server.on("/api/flap/soak/rollback", HTTP_POST,   BUSGATED(handleApiSoakRollback));
  server.on("/api/flap/soak/rollback", HTTP_OPTIONS, handleOptions);
  server.on("/api/bus",              HTTP_GET,     handleApiBus);
  server.on("/api/bus/rate",         HTTP_GET,     handleApiBusRate);
  server.on("/api/bus/rate",         HTTP_POST,    handleApiBusRate);
  server.on("/api/bus/rate",         HTTP_OPTIONS, handleOptions);
  server.on("/api/bus/hold",         HTTP_POST,    handleApiBusHold);
  server.on("/api/bus/hold",         HTTP_OPTIONS, handleOptions);
  server.on("/api/bus/release",      HTTP_POST,    handleApiBusRelease);
  server.on("/api/bus/release",      HTTP_OPTIONS, handleOptions);
  server.on("/api/flap/version",     HTTP_POST,    BUSGATED(handleApiVersion));
  server.on("/api/flap/version",     HTTP_OPTIONS, handleOptions);
  server.on("/api/flap/provision",   HTTP_POST,    BUSGATED(handleApiProvision));
  server.on("/api/flap/deprovision", HTTP_POST,    BUSGATED(handleApiDeprovision));
  server.on("/api/flap/deprovision", HTTP_OPTIONS, handleOptions);
  server.on("/api/flap/homebysn",        HTTP_POST,    MAINTGATED(handleApiHomeBySN));
  server.on("/api/flap/homebysn",        HTTP_OPTIONS, handleOptions);
  server.on("/api/flap/provision",       HTTP_OPTIONS, handleOptions);
  server.on("/api/flap/homeoffset",      HTTP_POST,    BUSGATED(handleApiHomeOffset));
  server.on("/api/flap/homeoffset",      HTTP_OPTIONS, handleOptions);
  server.on("/api/flap/totalsteps",      HTTP_POST,    BUSGATED(handleApiTotalSteps));
  server.on("/api/flap/totalsteps",      HTTP_OPTIONS, handleOptions);
  server.on("/api/flap/nudge",           HTTP_POST,    BUSGATED(handleApiNudge));
  server.on("/api/flap/nudge",           HTTP_OPTIONS, handleOptions);
  server.on("/api/flap/goto",            HTTP_POST,    BUSGATED(handleApiGoto));
  server.on("/api/flap/goto",            HTTP_OPTIONS, handleOptions);
  server.on("/api/flap/writepos",        HTTP_POST,    BUSGATED(handleApiWritePos));
  server.on("/api/flap/writepos",        HTTP_OPTIONS, handleOptions);
  server.on("/api/flap/autohome",        HTTP_POST,    BUSGATED(handleApiAutoHome));
  server.on("/api/flap/autohome",        HTTP_OPTIONS, handleOptions);
  server.on("/api/flap/erase",           HTTP_POST,    BUSGATED(handleApiErase));
  server.on("/api/flap/erase",           HTTP_OPTIONS, handleOptions);
  server.on("/api/flap/factoryreset",    HTTP_POST,    BUSGATED(handleApiFactoryReset));
  server.on("/api/flap/factoryreset",    HTTP_OPTIONS, handleOptions);
  server.on("/api/flap/dump",              HTTP_POST,    BUSGATED(handleApiDump));
  server.on("/api/flap/dump",              HTTP_OPTIONS, handleOptions);
  server.on("/api/flap/all",               HTTP_POST,    BUSGATED(handleApiAll));
  server.on("/api/flap/all",               HTTP_OPTIONS, handleOptions);
  server.on("/api/flap/dumpbysn",          HTTP_POST,    BUSGATED(handleApiDumpBySN));
  server.on("/api/flap/dumpbysn",        HTTP_OPTIONS, handleOptions);
  server.on("/api/flap/factoryresetbysn",HTTP_POST,    BUSGATED(handleApiFactoryResetBySN));
  server.on("/api/flap/factoryresetbysn",HTTP_OPTIONS, handleOptions);
  server.on("/api/flap/restorebysn",     HTTP_POST,    BUSGATED(handleApiRestoreBySN));
  server.on("/api/flap/restorebysn",     HTTP_OPTIONS, handleOptions);
  server.on("/api/flap/flapconfig",      HTTP_POST,    BUSGATED(handleApiFlapConfig));
  server.on("/api/flap/flapconfig",      HTTP_OPTIONS, handleOptions);
  server.on("/api/capabilities",     HTTP_GET,     handleApiCapabilities);
  server.on("/api/capabilities",     HTTP_OPTIONS, handleOptions);
  server.on("/api/status",           HTTP_GET,     handleApiStatus);
  server.on("/api/mqtt/test",        HTTP_POST,    handleApiMqttTest);
  server.on("/api/mqtt/test",        HTTP_OPTIONS, handleOptions);
  server.on("/api/mqtt/log",         HTTP_GET,     handleApiMqttLog);
  server.on("/api/maintenance",      HTTP_GET,     handleApiMaintenance);
  server.on("/api/maintenance",      HTTP_POST,    handleApiMaintenance);
  server.on("/api/maintenance",      HTTP_OPTIONS, handleOptions);
  server.on("/api/quiet",            HTTP_GET,     handleApiQuiet);
  server.on("/api/quiet",            HTTP_POST,    handleApiQuiet);
  server.on("/api/quiet",            HTTP_OPTIONS, handleOptions);
  server.on("/api/quiet/schedule",   HTTP_GET,     handleApiQuietSchedule);
  server.on("/api/quiet/schedule",   HTTP_POST,    handleApiQuietSchedule);
  server.on("/api/quiet/schedule",   HTTP_OPTIONS, handleOptions);
  server.on("/api/companion",        HTTP_GET,     handleApiCompanion);
  server.on("/api/companion",        HTTP_POST,    handleApiCompanion);
  server.on("/api/companion",        HTTP_OPTIONS, handleOptions);
  // v3.1 blob store. Passing the 4th (upload) callback is what puts the PUT on the
  // WebServer's raw-body path, so the binary gzip arrives intact.
  server.on("/api/companion/settings", HTTP_GET,     handleApiCompanionSettingsGet);
  server.on("/api/companion/settings", HTTP_PUT,     handleApiCompanionSettingsPut,
                                                     handleApiCompanionSettingsRaw);
  server.on("/api/companion/settings", HTTP_OPTIONS, handleOptions);
  // v3.12 restore-on-boot. The PUT takes the raw-body path (4th arg), like the companion blob.
  server.on("/api/restore",          HTTP_GET,     handleApiRestoreGet);
  server.on("/api/restore",          HTTP_OPTIONS, handleOptions);
  server.on("/api/restore/run",      HTTP_POST,    handleApiRestoreRun);
  server.on("/api/restore/run",      HTTP_OPTIONS, handleOptions);
  server.on("/api/restore/cancel",   HTTP_POST,    handleApiRestoreCancel);
  server.on("/api/restore/cancel",   HTTP_OPTIONS, handleOptions);
  server.on("/api/restore/backup",   HTTP_PUT,     handleApiRestoreBackupPut,
                                                   handleApiRestoreBackupRaw);
  server.on("/api/restore/backup",   HTTP_DELETE,  handleApiRestoreBackupDelete);
  server.on("/api/restore/backup",   HTTP_OPTIONS, handleOptions);
  server.on("/api/config",           HTTP_GET,     handleApiConfigGet);
  server.on("/api/config/wifi",      HTTP_POST,    handleApiConfigWifi);
  server.on("/api/config/wifi",      HTTP_OPTIONS, handleOptions);
  server.on("/api/config/mqtt",      HTTP_POST,    handleApiConfigMqtt);
  server.on("/api/config/mqtt",      HTTP_OPTIONS, handleOptions);
  server.on("/api/config/rs485",     HTTP_POST,    handleApiConfigRS485);
  server.on("/api/config/rs485",     HTTP_OPTIONS, handleOptions);
  server.on("/api/config/settings",  HTTP_POST,    handleApiConfigSettings);
  server.on("/api/config/settings",  HTTP_OPTIONS, handleOptions);
  server.begin();
  printf("[Web] HTTP server %s (port 80)\n",
         server.listening() ? "started" : "FAILED to bind -- taskWeb will retry");
}

// server.begin() is called exactly once, at boot, and its result was never checked; a silent bind
// failure there refuses every request for the whole uptime because nothing re-calls begin(). This
// is that retry. listening() is the ground truth (NetworkServer::_listening), so on a healthy
// server this is a no-op -- it re-establishes the listener only when it is genuinely down, which
// also recovers the case where begin() ran (at setup) before the network stack was ready. Called
// every 20s from taskWeb. Returns true when the listener is live.
bool webEnsureListening() {
  if (server.listening()) return true;
  printf("[Web] port 80 listener is down -- re-establishing\n");
  server.begin();
  const bool up = server.listening();
  printf("[Web] listener %s\n", up ? "restored" : "still down (will retry)");
  return up;
}
