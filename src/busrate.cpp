#include "gateway.h"

// busrate.cpp -- see busrate.h for what a bus rate is and why changing it is a procedure.

const uint32_t BUS_RATES[BUS_RATE_COUNT] = { 9600, 19200, 38400, 57600, 115200 };
BusRateState gBusRate;

enum : uint8_t { JOB_NONE = 0, JOB_SWITCH, JOB_RECOVER, JOB_CHECK, JOB_PARK, JOB_DOWN, JOB_LISTEN };
static TaskHandle_t       hTaskBR   = NULL;
static volatile uint8_t   brJob     = JOB_NONE;
static volatile uint32_t  brJobRate = 0;
static volatile bool      brBusy    = false;   // a procedure is running, on whichever task
static volatile bool      brBootChecked = false;
static uint32_t           brListenWall  = 9600;      // the rate to return to after listening
static unsigned long      brLastListenMs = 0;
static unsigned long      brLastAskMs    = 0;        // supervisor: last version nudge

// Why the wall may not leave 9600.
enum : uint8_t { BRB_NONE = 0, BRB_NOMODULES, BRB_UNPROVISIONED, BRB_UNREAD, BRB_NOBOARD,
                 BRB_FIRMWARE, BRB_BOARD };
struct Blocker { uint8_t why; int id; int fw; int board; char sn[21]; };

// The one reply slot for 'B'. Only a rate job asks, one module at a time.
static struct { volatile int waitId = -1; volatile unsigned long ts = 0; volatile uint32_t rate = 0; } brAns;

bool busRateValid(uint32_t rate) {
  for (int i = 0; i < BUS_RATE_COUNT; i++) if (BUS_RATES[i] == rate) return true;
  return false;
}

unsigned long busWireMs(size_t bytes) {
  const uint32_t r = gBusRate.uart ? gBusRate.uart : 9600;
  return (unsigned long)(((uint64_t)bytes * 10000ULL + r - 1) / r);
}

unsigned long busSlotMs(char cmd) {
  const uint32_t r = gBusRate.uart ? gBusRate.uart : 9600;
  return (cmd == 'A') ? 130UL + 570UL * 9600UL / r : 40UL + 60UL * 9600UL / r;
}

// Empty the receiver HERE, at the moment of the change, and only ask the bus task to forget
// its half-collected line. The first version left the draining to the bus task as well: it
// got round to it a few milliseconds later, by which time the reply to the next frame had
// started to arrive, and threw the head of that away -- the first module asked after every
// rate change "did not answer", and one reply was parsed without its checksum prefix.
static void brFlushRx() {
  while (rs485.available()) rs485.read();
  gRxFlushReq = true;
}

void busUartSet(uint32_t rate) {
  if (!busRateValid(rate)) return;
  if (txMutex) xSemaphoreTake(txMutex, portMAX_DELAY);
  rs485.flush();                         // the last byte is on the wire...
  vTaskDelay(pdMS_TO_TICKS(5));          // ...and the module has had time to act on its frame
  if (gBusRate.uart != rate) {
    rs485.updateBaudRate(rate);
    gBusRate.uart = rate;
    brFlushRx();                         // whatever the receiver holds was sampled at the old rate
  }
  gBusRate.listening = false;            // a deliberate change ends a listen, whoever asked
  if (txMutex) xSemaphoreGive(txMutex);
}

// With txMutex held, on the way to the wire. A frame must never go out at the listening
// rate: that would be the gateway talking at 9600 to a wall that is not there.
void busRateBeforeTx() {
  if (!gBusRate.listening) return;
  if (gBusRate.uart != brListenWall) {
    rs485.updateBaudRate(brListenWall);
    gBusRate.uart = brListenWall;
    brFlushRx();
  }
  gBusRate.listening = false;
}

void busRateNoteTx(const uint8_t* data, size_t len) {
  const unsigned long now = millis();
  gBusRate.lastTxMs = now ? now : 1;
  // Does this frame turn a reel? A module that is turning parses the switch late and can
  // miss the frame that confirms it, so the switch waits for these to be over.
  size_t i = (len > 5 && data[0] == '~') ? 5 : 0;
  if (i + 2 >= len || data[i] != 'm') return;
  i++;
  if (data[i] == 'X') return;
  while (i < len && (data[i] == '*' || (data[i] >= '0' && data[i] <= '9'))) i++;
  if (i >= len) return;
  switch ((char)data[i]) {
    case '-': case '+': case 'h': case 'c': case 'g': case 's': case 'T': case 'M': case 'F':
      gBusRate.lastMotionMs = now ? now : 1;
      break;
    default: break;
  }
}

void busRateNoteReply(int id, uint32_t rate) {
  if (id < 0 || id > 254 || !busRateValid(rate)) return;
  if (sfMutex) xSemaphoreTake(sfMutex, portMAX_DELAY);
  SFModule* m = sfFindById((uint8_t)id);
  if (m) m->busRate = rate;
  if (sfMutex) xSemaphoreGive(sfMutex);
  if (brAns.waitId == id) { brAns.rate = rate; brAns.ts = millis() | 1; }
}

/* ---- eligibility ---------------------------------------------------------------------- */
static uint8_t brBlocker(Blocker* b) {
  Blocker x; memset(&x, 0, sizeof(x)); x.id = -1;
  int known = 0;
  if (sfMutex) xSemaphoreTake(sfMutex, portMAX_DELAY);
  // The worst blocker wins: one that can never follow outranks one that may yet.
  for (int i = 0; i < sfModuleCount; i++) {
    const SFModule& m = sfModules[i];
    known++;
    uint8_t why = BRB_NONE;
    const char* v = (m.fwVersion[0] == 'v' || m.fwVersion[0] == 'V') ? m.fwVersion + 1 : m.fwVersion;
    const int fw = atoi(v);
    if (!m.provisioned || m.id == 255)          why = BRB_UNPROVISIONED;
    else if (fw <= 0)                           why = BRB_UNREAD;
    else if (fw < MODULE_FW_BUSRATE)            why = BRB_FIRMWARE;
    else if (m.board == 0)                      why = BRB_NOBOARD;   // v37 always says: not asked by 'v' yet
    else if (m.board != BUSRATE_BOARD)          why = BRB_BOARD;
    if (why > x.why) {
      x.why = why; x.id = (m.provisioned && m.id != 255) ? (int)m.id : -1;
      x.fw = fw; x.board = m.board;
      strlcpy(x.sn, m.serialNum, sizeof(x.sn));
    }
  }
  if (sfMutex) xSemaphoreGive(sfMutex);
  if (!known) x.why = BRB_NOMODULES;
  if (b) *b = x;
  return x.why;
}

static const char* brBlockerCode(uint8_t why) {
  switch (why) {
    case BRB_NOMODULES:     return "no-modules";
    case BRB_UNPROVISIONED: return "unprovisioned";
    case BRB_UNREAD:        return "unread";
    case BRB_NOBOARD:       return "no-board";
    case BRB_FIRMWARE:      return "firmware";
    case BRB_BOARD:         return "board";
    default:                return "";
  }
}

static void brBlockerText(const Blocker& b, char* out, size_t len) {
  switch (b.why) {
    case BRB_NOMODULES:     strlcpy(out, "no modules are known yet", len); break;
    case BRB_UNPROVISIONED: snprintf(out, len, "module %s is not provisioned yet", b.sn[0] ? b.sn : "?"); break;
    case BRB_UNREAD:        snprintf(out, len, "module %d has not reported its firmware version", b.id); break;
    case BRB_NOBOARD:       snprintf(out, len, "module %d has not reported its board", b.id); break;
    case BRB_FIRMWARE:      snprintf(out, len, "module %d runs firmware v%d; a faster bus needs v%d",
                                     b.id, b.fw, MODULE_FW_BUSRATE); break;
    case BRB_BOARD:         snprintf(out, len, "module %d is a v%d board; only v%d boards can run faster",
                                     b.id, b.board, BUSRATE_BOARD); break;
    default:                if (len) out[0] = 0; break;
  }
}

bool busRateEligible(char* why, size_t whyLen, bool* transient) {
  Blocker b;
  const uint8_t w = brBlocker(&b);
  if (transient) *transient = (w == BRB_UNPROVISIONED || w == BRB_UNREAD || w == BRB_NOBOARD ||
                               w == BRB_NOMODULES);
  if (why && whyLen) brBlockerText(b, why, whyLen);
  return w == BRB_NONE;
}

/* ---- the pieces ----------------------------------------------------------------------- */
static void brHold(const char* hold) { if (hold) busHold(hold, BUS_EXCLUSIVE, 60000UL); }

// Every provisioned id, ascending as the registry holds them.
static int brIds(uint8_t* ids) {
  int n = 0;
  if (sfMutex) xSemaphoreTake(sfMutex, portMAX_DELAY);
  for (int i = 0; i < sfModuleCount && n < 255; i++)
    if (sfModules[i].provisioned && sfModules[i].id != 255) ids[n++] = sfModules[i].id;
  if (sfMutex) xSemaphoreGive(sfMutex);
  return n;
}

// Send `frame` checksummed and wait for that module's 'B' reply. *rate gets what it said.
static bool brAsk(int id, const char* frame, uint32_t* rate) {
  // 20 ms of quiet before every frame of the procedure, as the reference does: a module that
  // has just changed rate, or just confirmed one (an EEPROM write), is given time to be back.
  const unsigned long quietUntil = gBusRate.lastTxMs + 20UL;
  while ((long)(millis() - quietUntil) < 0) vTaskDelay(pdMS_TO_TICKS(2));
  brAns.ts = 0; brAns.rate = 0; brAns.waitId = id;
  rs485SendChecked(frame);
  const unsigned long end = millis() + BUSRATE_REPLY_MS + busWireMs(24);
  while ((long)(millis() - end) < 0 && !brAns.ts) vTaskDelay(pdMS_TO_TICKS(5));
  const bool got = (brAns.ts != 0);
  brAns.waitId = -1;
  if (got && rate) *rate = brAns.rate;
  return got;
}
static bool brAskRate(int id, uint32_t want) {
  char f[12]; uint32_t r = 0;
  snprintf(f, sizeof(f), "m%dB", id);
  return brAsk(id, f, &r) && r == want;
}

static void brEnd(uint8_t outcome, const char* fmt, ...) {
  va_list ap; va_start(ap, fmt);
  vsnprintf(gBusRate.msg, sizeof(gBusRate.msg), fmt, ap);
  va_end(ap);
  gBusRate.outcome  = outcome;
  gBusRate.endMs    = millis();
  gBusRate.endEpoch = (uint32_t)rtcEpochNow();
  printf("[RATE] %s\n", gBusRate.msg);
  ringPushCommand('G', gBusRate.msg);
}

static void brSaveRate(uint32_t rate, const uint8_t* okMap) {
  cfg.rs485Baud = rate;
  if (okMap) memcpy(cfg.busOkMap, okMap, sizeof(cfg.busOkMap));
  saveConfig();
}

// Wait until nothing is queued and no reel can still be turning.
static void brWaitIdle(const char* hold) {
  gBusRate.phase = BRP_WAITING;
  const unsigned long t0 = millis();
  while (millis() - t0 < 30000UL) {
    const bool queued = (txQHead != txQTail);
    const unsigned long lm = gBusRate.lastMotionMs;
    if (!queued && (!lm || millis() - lm >= BUSRATE_SETTLE_MS)) break;
    brHold(hold);
    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

// Recovery: four seconds of 9600. Every module at another rate hears framing errors and
// nothing else, and drops to 9600 by itself. Leaves the UART at 9600.
static void brRecover(const char* hold) {
  gBusRate.phase = BRP_RECOVERING;
  brHold(hold);
  busUartSet(9600);
  ringPushCommand('G', "bus rate recovery: m*v999 every 50 ms at 9600 for 4 s");
  const unsigned long t0 = millis();
  while (millis() - t0 < BUSRATE_RECOVER_MS) {
    rs485SendUnlogged("m*v999\n");       // a broadcast nobody answers; 80 of them are not news
    vTaskDelay(pdMS_TO_TICKS(50));
  }
  if (sfMutex) xSemaphoreTake(sfMutex, portMAX_DELAY);
  for (int i = 0; i < sfModuleCount; i++) sfModules[i].busRate = 0;   // none of it is known now
  if (sfMutex) xSemaphoreGive(sfMutex);
  printf("[RATE] recovery done: the wall is at 9600\n");
}

// The switch, from whatever the UART is at to `to`. Returns how many modules are missing;
// `okMap` (32 bytes) gets a bit per module confirmed at `to`.
static int brSwitch(uint32_t to, const char* hold, uint8_t* okMap) {
  const uint32_t from = gBusRate.uart;
  static uint8_t ids[255], todo[255];
  const int n = brIds(ids);
  memset(gBusRate.missing, 0, sizeof(gBusRate.missing));
  memset(okMap, 0, 32);
  gBusRate.from = from; gBusRate.to = to;
  gBusRate.asked = (uint16_t)n; gBusRate.confirmed = 0;
  printf("[RATE] switching the wall from %lu to %lu (%d module(s))\n",
         (unsigned long)from, (unsigned long)to, n);

  brWaitIdle(hold);
  brHold(hold);
  gBusRate.phase = BRP_SWITCHING;
  char f[24];
  unsigned long started = millis();
  if (from != to) {
    snprintf(f, sizeof(f), "m*B%lu", (unsigned long)to);
    rs485SendChecked(f);                 // at the old rate; every module switches, on trial
    busUartSet(to);                      // last byte on the wire + 5 ms, then follow them
    started = millis();
    vTaskDelay(pdMS_TO_TICKS(20));       // the modules change rate on the terminator; let them
    rs485SendStr("m*v999\n");            // nobody answers; everybody who switched is confirmed
  }

  gBusRate.phase = BRP_CONFIRMING;
  int k = 0, ok = 0;
  for (int i = 0; i < n; i++) {
    if (brAskRate(ids[i], to)) { ok++; okMap[ids[i] / 8] |= (uint8_t)(1 << (ids[i] % 8)); }
    else todo[k++] = ids[i];
    gBusRate.confirmed = (uint16_t)ok;
  }

  /* The ones that did not answer. Ten seconds after the switch their trial is over, so each
     is at the old rate (or never left it), or at 9600 if it heard two seconds of the new one
     meanwhile. One at a time: visit it where it is, tell it the rate, come straight back and
     ask it again -- which confirms it, and is the clean line that keeps the modules already
     here from counting toward their own two seconds. */
  uint32_t other[2]; int no = 0;
  if (from != to)                    other[no++] = from;
  if (to != 9600 && from != 9600)    other[no++] = 9600;
  for (int round = 1; round <= BUSRATE_ROUNDS && k && no; round++) {
    gBusRate.phase = BRP_RETRYING;
    printf("[RATE] %d module(s) not at %lu yet -- retry %d\n", k, (unsigned long)to, round);
    while ((long)(millis() - (started + BUSRATE_TRIAL_MS + 500UL)) < 0) {
      brHold(hold);
      vTaskDelay(pdMS_TO_TICKS(100));
    }
    int left = 0;
    for (int i = 0; i < k; i++) {
      const int id = todo[i];
      brHold(hold);
      for (int r = 0; r < no; r++) {
        busUartSet(other[r]);
        uint32_t said = 0;
        snprintf(f, sizeof(f), "m%dB%lu", id, (unsigned long)to);
        if (brAsk(id, f, &said) && said == to) break;
      }
      busUartSet(to);
      if (brAskRate(id, to)) { ok++; okMap[id / 8] |= (uint8_t)(1 << (id % 8)); }
      else todo[left++] = (uint8_t)id;
      gBusRate.confirmed = (uint16_t)ok;
      started = millis();
    }
    k = left;
  }
  for (int i = 0; i < k; i++) gBusRate.missing[todo[i] / 8] |= (uint8_t)(1 << (todo[i] % 8));
  return k;
}

static void brListMissing(char* out, size_t len) {
  size_t w = 0; int shown = 0, total = 0;
  if (len) out[0] = 0;
  for (int id = 0; id < 255; id++) {
    if (!(gBusRate.missing[id / 8] & (1 << (id % 8)))) continue;
    total++;
    if (shown < 12 && w + 6 < len) { w += snprintf(out + w, len - w, "%s%d", shown ? ", " : "", id); shown++; }
  }
  if (total > shown && w + 8 < len) snprintf(out + w, len - w, " and %d more", total - shown);
}

// Switch to `to` and file the outcome. The setting is stored with the result.
static void brSwitchAndReport(uint32_t to, const char* hold) {
  uint8_t okMap[32];
  int missing = brSwitch(to, hold, okMap);
  if (missing && to == 9600) {
    // Going DOWN there is a surer way than fetching them one by one: every module that is
    // not at 9600 gets there by itself once it has heard two seconds of it.
    brRecover(hold);
    static uint8_t ids[255];
    const int n = brIds(ids);
    missing = 0;
    memset(gBusRate.missing, 0, sizeof(gBusRate.missing));
    int ok = 0;
    for (int i = 0; i < n; i++) {
      if (brAskRate(ids[i], 9600)) { ok++; okMap[ids[i] / 8] |= (uint8_t)(1 << (ids[i] % 8)); }
      else { missing++; gBusRate.missing[ids[i] / 8] |= (uint8_t)(1 << (ids[i] % 8)); }
    }
    gBusRate.confirmed = (uint16_t)ok;
  }
  brSaveRate(to, okMap);
  gBusRate.parked = false; gBusRate.parkWhy[0] = 0;
  if (!missing) {
    brEnd(BRO_OK, "the wall is at %lu: %u of %u module(s) confirmed", (unsigned long)to,
          (unsigned)gBusRate.confirmed, (unsigned)gBusRate.asked);
  } else {
    char list[64];
    brListMissing(list, sizeof(list));
    brEnd(BRO_PARTIAL, "the wall is at %lu, but %d module(s) did not follow: %s",
          (unsigned long)to, missing, list);
  }
}

// After a recovery the wall is at 9600. Take it back to the setting if every module can
// follow; hold it at 9600 if one cannot be judged yet; give the setting up if one never can.
static void brAfterRecover(const char* hold) {
  if (cfg.rs485Baud == 9600) {
    brEnd(BRO_RECOVERED, "the wall was brought to 9600");
    return;
  }
  Blocker b; char why[96];
  const uint8_t w = brBlocker(&b);
  brBlockerText(b, why, sizeof(why));
  if (w == BRB_NONE) { brSwitchAndReport(cfg.rs485Baud, hold); return; }
  if (w == BRB_FIRMWARE || w == BRB_BOARD) {
    brSaveRate(9600, NULL);
    gBusRate.parked = false; gBusRate.parkWhy[0] = 0;
    brEnd(BRO_REFUSED, "the wall stays at 9600 and the setting was put back: %s", why);
    return;
  }
  gBusRate.parked = true;
  strlcpy(gBusRate.parkWhy, why, sizeof(gBusRate.parkWhy));
  brEnd(BRO_RECOVERED, "the wall is held at 9600: %s", why);
}

void busRateRestoreAfter(const char* holdReason) {
  if (cfg.rs485Baud == 9600) { busUartSet(9600); return; }
  brBusy = true;
  brRecover(holdReason);
  brAfterRecover(holdReason);
  gBusRate.phase = BRP_IDLE;
  brBusy = false;
}

/* ---- the start-up check ---------------------------------------------------------------
   The UART opened at the configured rate. Do the modules answer there? A wall that was just
   powered up is still homing and answers nothing for half a minute, so silence is only
   believed once that time has passed. Only modules that were confirmed at the last switch
   are counted: one that was missing then, or has died since, must not send the whole wall
   through a recovery at every boot. */
static void brCheck(const char* hold) {
  if (cfg.rs485Baud == 9600) return;
  gBusRate.phase = BRP_CHECKING;
  static uint8_t ids[255];
  const int n = brIds(ids);
  bool anyMapped = false;
  for (size_t i = 0; i < sizeof(cfg.busOkMap); i++) if (cfg.busOkMap[i]) anyMapped = true;
  // `until` is an uptime: a power-on gets a minute, a restart of the gateway alone a quarter
  // of one (its modules never stopped), and a check asked for later has no boot to wait out.
  const unsigned long until = (millis() > 120000UL) ? millis() + 3000UL
                            : (esp_reset_reason() == ESP_RST_POWERON ? 60000UL : 15000UL);
  int silent = 0, counted = 0;
  for (;;) {
    silent = 0; counted = 0;
    brHold(hold);
    for (int i = 0; i < n; i++) {
      const int id = ids[i];
      if (anyMapped && !(cfg.busOkMap[id / 8] & (1 << (id % 8)))) continue;
      counted++;
      if (!brAskRate(id, cfg.rs485Baud)) silent++;
    }
    if (!silent || (long)(millis() - until) >= 0) break;
    vTaskDelay(pdMS_TO_TICKS(4000));
  }
  if (!counted) { gBusRate.phase = BRP_IDLE; return; }
  if (!silent) {
    brEnd(BRO_CHECKED, "start-up check: all %d module(s) answer at %lu", counted,
          (unsigned long)cfg.rs485Baud);
    return;
  }
  printf("[RATE] start-up check: %d of %d module(s) silent at %lu -- recovering\n",
         silent, counted, (unsigned long)cfg.rs485Baud);
  brRecover(hold);
  brAfterRecover(hold);
}

/* ---- listening for strays -------------------------------------------------------------
   A blank module advertises at 9600. Listening there changes nothing on the wall -- only
   talking would -- and any frame that has to go out ends the listen first (busRateBeforeTx). */
static void brListen() {
  const unsigned long advBefore = gBusRate.advHeardMs;
  if (txMutex) xSemaphoreTake(txMutex, portMAX_DELAY);
  rs485.flush();
  vTaskDelay(pdMS_TO_TICKS(5));
  brListenWall = gBusRate.uart;
  if (brListenWall != 9600) { rs485.updateBaudRate(9600); gBusRate.uart = 9600; brFlushRx(); }
  gBusRate.listening = true;
  if (txMutex) xSemaphoreGive(txMutex);
  gBusRate.phase = BRP_LISTENING;
  const unsigned long t0 = millis();
  while (millis() - t0 < BUSRATE_LISTEN_MS && gBusRate.listening &&
         gBusRate.advHeardMs == advBefore) vTaskDelay(pdMS_TO_TICKS(50));
  if (txMutex) xSemaphoreTake(txMutex, portMAX_DELAY);
  busRateBeforeTx();                     // back to the wall's rate, unless a send already did it
  if (txMutex) xSemaphoreGive(txMutex);
  brLastListenMs = millis() | 1;
  if (gBusRate.advHeardMs != advBefore)
    printf("[RATE] heard an unprovisioned module at 9600\n");
}

/* ---- jobs ----------------------------------------------------------------------------- */
static void taskBusRate(void* pv) {
  const uint8_t  job  = brJob;
  const uint32_t rate = brJobRate;
  static const char* kHold = "busrate";
  if (job != JOB_LISTEN) { brHold(kHold); traceBegin("bus rate"); }
  switch (job) {
    case JOB_SWITCH:  brSwitchAndReport(rate, kHold); break;
    case JOB_RECOVER: brRecover(kHold); brAfterRecover(kHold); break;
    case JOB_CHECK:   brCheck(kHold); break;
    case JOB_PARK:
      brRecover(kHold);
      gBusRate.parked = true;
      brEnd(BRO_RECOVERED, "the wall is held at 9600: %s", gBusRate.parkWhy);
      break;
    case JOB_DOWN: {
      char why[96]; strlcpy(why, gBusRate.parkWhy, sizeof(why));
      if (gBusRate.uart != 9600) brRecover(kHold);
      brSaveRate(9600, NULL);
      gBusRate.parked = false; gBusRate.parkWhy[0] = 0;
      brEnd(BRO_REFUSED, "the wall was brought back to 9600 and the setting with it: %s", why);
      break;
    }
    case JOB_LISTEN:  brListen(); break;
    default: break;
  }
  if (job != JOB_LISTEN) { traceEnd(gBusRate.msg); busRelease(kHold); }
  gBusRate.phase = BRP_IDLE;
  brJob = JOB_NONE;
  brBusy = false;
  hTaskBR = NULL;
  vTaskDelete(NULL);
}

bool busRateBusy() { return brBusy || hTaskBR != NULL; }

static bool brStart(uint8_t job, uint32_t rate, char* err, size_t errLen) {
  if (busRateBusy()) { if (err) strlcpy(err, "a bus rate change is already running", errLen); return false; }
  brBusy = true; brJob = job; brJobRate = rate;
  if (xTaskCreatePinnedToCore(taskBusRate, "BusRate", 6144, NULL, 1, &hTaskBR, 1) != pdPASS) {
    hTaskBR = NULL; brBusy = false; brJob = JOB_NONE;
    if (err) strlcpy(err, "could not start the bus rate task", errLen);
    return false;
  }
  return true;
}

// Is anything else using the bus in a way a rate change would wreck?
static bool brBusFree(char* err, size_t errLen) {
  if (gOtaInProgress)  { if (err) strlcpy(err, "a firmware update is in progress", errLen); return false; }
  if (modfwRunning())  { if (err) strlcpy(err, "a module firmware update is running", errLen); return false; }
  if (restoreBusy() || gSoak.active || gProbe.active || gDiag.jobActive || gCalib.jobActive || busBusy()) {
    if (err) snprintf(err, errLen, "the bus is busy (%s)", busReason()[0] ? busReason() : "a test");
    return false;
  }
  return true;
}

bool busRateRequest(uint32_t rate, char* err, size_t errLen) {
  if (!busRateValid(rate)) { strlcpy(err, "rate must be 9600, 19200, 38400, 57600 or 115200", errLen); return false; }
  if (busRateBusy()) { strlcpy(err, "a bus rate change is already running", errLen); return false; }
  if (rate != 9600) {
    char why[96];
    if (!busRateEligible(why, sizeof(why))) {
      snprintf(err, errLen, "the wall stays at 9600: %s", why);
      brEnd(BRO_REFUSED, "%lu refused: %s", (unsigned long)rate, why);
      return false;
    }
  }
  if (!brBusFree(err, errLen)) return false;
  if (gBusRate.listening) busUartSet(brListenWall);
  if (rate == gBusRate.uart && rate == 9600) {
    // Nothing to switch: the wall is at 9600 already (parked, or it never left).
    brSaveRate(9600, NULL);
    gBusRate.parked = false; gBusRate.parkWhy[0] = 0;
    brEnd(BRO_OK, "the wall is at 9600");
    return true;
  }
  return brStart(JOB_SWITCH, rate, err, errLen);
}

bool busRateRecoverRequest(char* err, size_t errLen) {
  if (!brBusFree(err, errLen)) return false;
  return brStart(JOB_RECOVER, 0, err, errLen);
}
bool busRateCheckRequest(char* err, size_t errLen) {
  if (cfg.rs485Baud == 9600) { strlcpy(err, "the wall is set to 9600: there is nothing to check", errLen); return false; }
  if (!brBusFree(err, errLen)) return false;
  return brStart(JOB_CHECK, 0, err, errLen);
}
bool busRateListenRequest(char* err, size_t errLen) {
  if (gBusRate.uart == 9600) { strlcpy(err, "the bus is at 9600 already: new modules are heard as they are", errLen); return false; }
  if (!brBusFree(err, errLen)) return false;
  return brStart(JOB_LISTEN, 0, err, errLen);
}

void busRateInit() {
  if (!busRateValid(cfg.rs485Baud)) {
    printf("[RATE] stored bus rate %lu is not one a wall can run at -- using 9600\n", cfg.rs485Baud);
    cfg.rs485Baud = 9600;
  }
  gBusRate.uart = cfg.rs485Baud;
}

/* ---- the supervisor --------------------------------------------------------------------
   Keeps "every module the gateway knows can follow" true after the switch, and returns a
   parked wall to its rate. Runs on taskNetwork; everything that touches the bus is handed
   to the job task. */
void busRateTick() {
  if (busRateBusy() || gOtaInProgress || modfwRunning()) return;
  if (millis() < 4000UL) return;
  if (restoreBusy() || gSoak.active || gProbe.active || gDiag.jobActive || gCalib.jobActive) return;
  if (cfg.rs485Baud == 9600) { gBusRate.parked = false; brBootChecked = true; return; }
  if (busBusy()) return;                                   // someone is working on the wall

  if (!brBootChecked) {
    brBootChecked = true;
    brStart(JOB_CHECK, 0, NULL, 0);
    return;
  }

  Blocker b; char why[96];
  const uint8_t w = brBlocker(&b);
  if (w == BRB_NONE) {
    // Everything can follow. A parked wall goes back to its rate -- once: if that switch
    // leaves modules behind it is reported, not repeated.
    if (gBusRate.parked) { gBusRate.parked = false; brStart(JOB_SWITCH, cfg.rs485Baud, NULL, 0); return; }
  } else if (w != BRB_NOMODULES) {
    brBlockerText(b, why, sizeof(why));
    if (w == BRB_FIRMWARE || w == BRB_BOARD) {             // it never will: give the rate up
      strlcpy(gBusRate.parkWhy, why, sizeof(gBusRate.parkWhy));
      brStart(JOB_DOWN, 0, NULL, 0);
      return;
    }
    if (!gBusRate.parked) {                                // it may yet: hold the wall at 9600
      strlcpy(gBusRate.parkWhy, why, sizeof(gBusRate.parkWhy));
      if (gBusRate.uart != 9600) { brStart(JOB_PARK, 0, NULL, 0); return; }
      gBusRate.parked = true;
    } else {
      strlcpy(gBusRate.parkWhy, why, sizeof(gBusRate.parkWhy));
    }
    // A provisioned module that has not said what it is: ask, now and then.
    if ((w == BRB_UNREAD || w == BRB_NOBOARD) && b.id >= 0 && millis() - brLastAskMs > 20000UL) {
      brLastAskMs = millis();
      sfQueryVersion(b.id);
    }
    return;
  }

  // An idle fast wall: listen for a blank module's advertisement now and then.
  if (!gBusRate.parked && gBusRate.uart == cfg.rs485Baud && gBusRate.uart != 9600 &&
      millis() - gBusRate.lastTxMs > BUSRATE_LISTEN_IDLE &&
      (!brLastListenMs || millis() - brLastListenMs > BUSRATE_LISTEN_EVERY) &&
      (brLastListenMs || millis() > 120000UL)) {
    brStart(JOB_LISTEN, 0, NULL, 0);
  }
}

/* ---- status --------------------------------------------------------------------------- */
static const char* brPhaseName(uint8_t p) {
  switch (p) {
    case BRP_WAITING:    return "waiting";
    case BRP_SWITCHING:  return "switching";
    case BRP_CONFIRMING: return "confirming";
    case BRP_RETRYING:   return "retrying";
    case BRP_RECOVERING: return "recovering";
    case BRP_CHECKING:   return "checking";
    case BRP_LISTENING:  return "listening";
    default:             return "idle";
  }
}
static const char* brOutcomeName(uint8_t o) {
  switch (o) {
    case BRO_OK:        return "ok";
    case BRO_PARTIAL:   return "partial";
    case BRO_REFUSED:   return "refused";
    case BRO_RECOVERED: return "recovered";
    case BRO_CHECKED:   return "checked";
    default:            return "none";
  }
}

void busRateJson(char* out, size_t outLen) {
  Blocker b;
  const uint8_t w = brBlocker(&b);
  char why[96]; brBlockerText(b, why, sizeof(why));
  char snEsc[24]; size_t e = 0;
  for (const char* p = b.sn; *p && e < sizeof(snEsc) - 1; p++)
    if (isalnum((unsigned char)*p)) snEsc[e++] = *p;
  snEsc[e] = 0;
  int n = snprintf(out, outLen,
    "{\"ok\":true,\"configured\":%lu,\"uart\":%lu,\"rates\":[9600,19200,38400,57600,115200],"
    "\"eligible\":%s,\"blocker\":{\"why\":\"%s\",\"id\":%d,\"sn\":\"%s\",\"fw\":%d,\"board\":%d,\"text\":\"%s\"},"
    "\"state\":\"%s\",\"busy\":%s,\"parked\":%s,\"parkedWhy\":\"%s\","
    "\"last\":{\"outcome\":\"%s\",\"from\":%lu,\"to\":%lu,\"asked\":%u,\"confirmed\":%u,"
    "\"message\":\"%s\",\"ago\":%lu,\"t\":%lu,\"missing\":[",
    (unsigned long)cfg.rs485Baud, (unsigned long)gBusRate.uart,
    w == BRB_NONE ? "true" : "false", brBlockerCode(w), b.id, snEsc, b.fw, b.board, why,
    brPhaseName(gBusRate.phase), busRateBusy() ? "true" : "false",
    gBusRate.parked ? "true" : "false", gBusRate.parked ? gBusRate.parkWhy : "",
    brOutcomeName(gBusRate.outcome), (unsigned long)gBusRate.from, (unsigned long)gBusRate.to,
    (unsigned)gBusRate.asked, (unsigned)gBusRate.confirmed, gBusRate.msg,
    gBusRate.outcome ? (unsigned long)((millis() - gBusRate.endMs) / 1000UL) : 0UL,
    (unsigned long)gBusRate.endEpoch);
  if (n < 0 || (size_t)n >= outLen) { strlcpy(out, "{\"ok\":false}", outLen); return; }
  bool first = true;
  for (int id = 0; id < 255 && (size_t)n + 8 < outLen; id++) {
    if (!(gBusRate.missing[id / 8] & (1 << (id % 8)))) continue;
    n += snprintf(out + n, outLen - n, "%s%d", first ? "" : ",", id);
    first = false;
  }
  if ((size_t)n + 4 < outLen) snprintf(out + n, outLen - n, "]}}");
  else strlcpy(out, "{\"ok\":false}", outLen);
}
