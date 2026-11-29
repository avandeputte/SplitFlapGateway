#include "gateway.h"



// rs485.cpp -- RS-485 half-duplex bus layer.
// Owns the UART (rs485Begin), the single send choke point (rs485Send: strips/
// re-frames every outbound command, enforces the bus-quiet collision guard and
// Quiet Time, and logs to the monitor ring), and the PSRAM-backed diagnostic
// ring buffer the web Bus Monitor reads. Frame-classification helpers here are
// file-private. rs485Send is serialized by txMutex across tasks.
// ---- file-private forward declarations ----
static bool sfFrameIsDisplayMotion(const uint8_t* data, size_t len);
static bool sfIsDirectVersionQuery(const uint8_t* data, size_t len);
static char sfFrameCmd(const uint8_t* data, size_t len, int* outAddr);
static size_t sfKnownCommandLen(const uint8_t* data, size_t len);
static uint32_t buildSerialConfig();
static void sfQuietCapturePending(const uint8_t* data, size_t len);
static volatile TaskHandle_t quietPass = NULL;   // see rs485SendThroughQuiet
static void sfTrackFromFrame(const uint8_t* data, size_t len);

// Allocate the monitor ring (PSRAM preferred). Call once from setup() before
// any task that pushes to the ring is started.
// Allocate a large buffer in PSRAM (preferred) or internal RAM (fallback),
// zeroed. Logs where it landed. Returns NULL only if both allocations fail.
uint16_t sfCrc16(const uint8_t* data, size_t len) {
  uint16_t crc = 0xFFFF;
  for (size_t i = 0; i < len; i++) {
    crc ^= (uint16_t)data[i] << 8;
    for (int b = 0; b < 8; b++) crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
  }
  return crc;
}

void rs485SendChecked(const char* frame) {
  if (!frame || !frame[0]) return;
  size_t n = strlen(frame);
  while (n && (frame[n-1] == '\n' || frame[n-1] == '\r')) n--;   // the CRC covers the frame only
  if (!n || n + CRC_PREFIX_BYTES + 2 > TX_MAX_BYTES) return;
  // The frame is built in ONE static buffer (it is up to 1 KB, and the callers are on small
  // stacks), and this is called from taskWeb, taskNetwork, taskRS485 and every job task. The
  // buffer used to be filled BEFORE rs485Send took the transmit lock, so two callers could
  // overlap: the first, still waiting for a quiet bus, then sent the second's bytes under its
  // own length. The lock is held from the first byte written to the last byte sent. Order is
  // chkMutex -> txMutex, and nothing that holds txMutex ever comes back here.
  static uint8_t out[TX_MAX_BYTES];
  static SemaphoreHandle_t chkMutex = NULL;
  static portMUX_TYPE      chkInit  = portMUX_INITIALIZER_UNLOCKED;
  if (!chkMutex) {
    SemaphoreHandle_t m = xSemaphoreCreateMutex();
    portENTER_CRITICAL(&chkInit);
    if (!chkMutex) { chkMutex = m; m = NULL; }
    portEXIT_CRITICAL(&chkInit);
    if (m) vSemaphoreDelete(m);                      // lost the race to create it
  }
  if (chkMutex) xSemaphoreTake(chkMutex, portMAX_DELAY);
  const uint16_t crc = sfCrc16((const uint8_t*)frame, n);
  int w = snprintf((char*)out, sizeof(out), "~%04X", crc);
  memcpy(out + w, frame, n);
  w += (int)n;
  out[w++] = '\n';                                   // always terminated, by the format's rule
  rs485Send(out, (size_t)w, true);                   // raw: the framing is ours, not the normalizer's
  if (chkMutex) xSemaphoreGive(chkMutex);
}

void* psramAlloc(const char* name, size_t bytes) {
  void* p = NULL;
  if (psramFound()) p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
  if (p) {
    printf("[MEM] %s in PSRAM (%u bytes)\n", name, (unsigned)bytes);
  } else {
    p = malloc(bytes);   // fallback: internal RAM
    printf("[MEM] %s in internal RAM (%u bytes)%s\n", name, (unsigned)bytes,
           psramFound() ? " -- PSRAM alloc failed" : " -- no PSRAM");
  }
  if (p) memset(p, 0, bytes);
  return p;
}

// Allocate the large runtime buffers in PSRAM to free internal RAM (which the
// WiFi/TCP stack needs during a web-OTA upload). Call once from setup() before
// any task or registry init touches these buffers. ~58 KB moved off internal
// RAM in total (monitor ring + MQTT queue + module registry).
void psramAllocInit() {
  msgRing   = (RS485Msg*) psramAlloc("monitor ring", sizeof(RS485Msg) * MSG_RING_SIZE);
  mqttQueue = (MqttQItem*) psramAlloc("MQTT queue",   sizeof(MqttQItem) * MQTT_Q_SIZE);
  sfModules = (SFModule*) psramAlloc("module registry", sizeof(SFModule) * MAX_MODULES);
  txQueue   = (TxQItem*)  psramAlloc("scheduled TX",  sizeof(TxQItem)   * TXQ_SIZE);
}

// Enqueue one frame for paced delivery at dueMs. SPSC ring: taskWeb is the only producer,
// taskRS485 the only consumer, guarded by txQMutex (never held across the actual rs485Send,
// which takes txMutex -- txMutex is never nested under txQMutex).
static uint32_t txQLastDue = 0;          // due time of the newest queued frame (under txQMutex)

uint32_t rs485PaceStart(uint32_t stepMs) {
  uint32_t due = millis();
  if (!txQueue || !txQMutex) return due;
  if (xSemaphoreTake(txQMutex, pdMS_TO_TICKS(10)) != pdTRUE) return due;
  if (txQTail != txQHead) {                              // frames still waiting: queue behind them
    const uint32_t after = txQLastDue + stepMs;
    if ((int32_t)(after - due) > 0) due = after;
  }
  xSemaphoreGive(txQMutex);
  return due;
}

bool rs485SendScheduled(const uint8_t* data, size_t len, uint32_t dueMs) {
  if (!txQueue || !txQMutex) return false;
  if (len == 0 || len > TXQ_FRAME_MAX) return false;   // too long -> caller sends inline
  bool ok = false;
  if (xSemaphoreTake(txQMutex, pdMS_TO_TICKS(10)) != pdTRUE) return false;
  int next = (txQHead + 1) % TXQ_SIZE;
  if (next != txQTail) {                                 // room (one slot kept empty)
    txQueue[txQHead].dueMs = dueMs;
    txQueue[txQHead].len   = (uint16_t)len;
    memcpy(txQueue[txQHead].data, data, len);
    txQHead = next;
    txQLastDue = dueMs;
    ok = true;
  }
  xSemaphoreGive(txQMutex);
  return ok;                                             // false (full) -> caller inlines
}

// Drain every frame whose due time has arrived, oldest first. Due times within a batch are
// monotonic, so checking the tail is enough. The frame is copied out UNDER the lock and sent
// AFTER releasing it: rs485Send takes txMutex, and holding txQMutex across it would stall the
// producer (taskWeb) for the whole send.
void rs485PollScheduled(uint32_t now) {
  if (!txQueue || !txQMutex) return;
  for (;;) {
    uint8_t buf[TXQ_FRAME_MAX];
    size_t  len = 0;
    if (xSemaphoreTake(txQMutex, pdMS_TO_TICKS(10)) != pdTRUE) return;
    if (txQTail != txQHead && (int32_t)(now - txQueue[txQTail].dueMs) >= 0) {
      len = txQueue[txQTail].len;
      memcpy(buf, txQueue[txQTail].data, len);
      txQTail = (txQTail + 1) % TXQ_SIZE;
    }
    xSemaphoreGive(txQMutex);
    if (!len) return;                                    // nothing due
    rs485Send(buf, len, false);
  }
}

void ringPush(const RS485Msg& m) {
  if (!msgMutex || !msgRing) return;
  xSemaphoreTake(msgMutex, portMAX_DELAY);
  msgRing[msgHead] = m;
  msgHead = (msgHead + 1) % MSG_RING_SIZE;
  msgSeq  = msgSeq + 1;
  if (traceActive()) traceFrame(m.dir, m.data, m.len, m.fullLen ? m.fullLen : m.len);
  xSemaphoreGive(msgMutex);
}

// Log a synthetic "command received" row (dir 'C') just above the TX frames it
// produces, so a single REST batch or MQTT send is visible as one line in the
// monitor. origin is 'R' (REST) or 'M' (MQTT); desc is a short human label.
// This is a UI-log marker only -- it is not published to the MQTT rx/tx mirror.
void ringPushCommand(char origin, const char* desc) {
  RS485Msg m;
  m.timestamp = millis();
  m.dir       = 'C';
  m.origin    = origin;
  m.sanitized = false;
  size_t n = desc ? strlen(desc) : 0;
  if (n > RING_FRAME_BYTES) n = RING_FRAME_BYTES;
  if (n) memcpy(m.data, desc, n);
  m.len     = n;
  m.fullLen = n;
  rtcFormatTime(m.wallTime, sizeof(m.wallTime));
  m.epoch = rtcEpochNow();
  ringPush(m);
}

void ringDrain(void (*emit)(const char* chunk)) {
  if (!msgMutex || !msgRing) { emit("[]"); return; }
  xSemaphoreTake(msgMutex, portMAX_DELAY);
  const uint32_t head = msgSeq;
  xSemaphoreGive(msgMutex);

  // Where this reader is, what it missed, and how much of the backlog to hand over now.
  uint32_t cur    = msgPollSeq;
  uint32_t missed = 0;
  if (head - cur > MSG_RING_SIZE) {          // the producer lapped us: those frames are gone
    missed = head - cur - MSG_RING_SIZE;
    cur    = head - MSG_RING_SIZE;
  }
  uint32_t avail = head - cur;
  uint32_t take  = avail > RING_DRAIN_MAX ? RING_DRAIN_MAX : avail;

  // One static scratch for the escaped frame, one for the outgoing chunk. Static, not stack:
  // a whole frame expands to ~3 KB as UTF-8, and taskWeb (the only caller) has ~4 KB of
  // headroom. Single caller, no reentrancy.
  static char utf8[RING_FRAME_BYTES * 3 + 1];
  static char chunk[1400];        // ~ one TCP segment, like the module-list streamer
  size_t cl = 0;
  #define RING_FLUSH() do { if (cl) { chunk[cl] = 0; emit(chunk); cl = 0; } } while (0)
  #define RING_PUT(str) do { const char* _s = (str); size_t _n = strlen(_s); \
      if (cl + _n >= sizeof(chunk)) RING_FLUSH(); \
      if (_n >= sizeof(chunk)) { emit(_s); } \
      else { memcpy(chunk + cl, _s, _n); cl += _n; } } while (0)

  RING_PUT("[");
  bool first = true;
  char num[24];
  if (missed) {      // say so in the log itself rather than leaving a silent hole
    char gap[96];
    snprintf(gap, sizeof(gap),
             "{\"ts\":0,\"ep\":0,\"wt\":\"\",\"dir\":\"C\",\"src\":\"S\",\"command\":\"%lu frame(s) not shown -- the monitor was not being read\",\"len\":0}",
             (unsigned long)missed);
    RING_PUT(gap);
    first = false;
  }
  for (uint32_t k = 0; k < take; k++) {
    // Copied out under the lock. Reading the slot in place raced the writer: when this reader
    // has been lapped, the first row it wants is the very next one taskRS485 overwrites, and a
    // row torn mid-copy (a length from one frame, bytes from another) broke that poll's JSON.
    static RS485Msg m;                       // static: ~1.1 KB, single caller (taskWeb)
    if (msgMutex) xSemaphoreTake(msgMutex, portMAX_DELAY);
    m = msgRing[(cur + k) % MSG_RING_SIZE];
    if (msgMutex) xSemaphoreGive(msgMutex);
    if (!first) RING_PUT(",");
    first = false;
    // JSON-safe UTF-8: escapes "/\, strips newlines, maps unprintable bytes to a space, and
    // renders high Windows-1252 flap bytes as their real glyph. The bus bytes are unchanged.
    flapToJsonUtf8((const char*)m.data, m.len, utf8, sizeof(utf8), ' ');
    RING_PUT("{\"ts\":");     snprintf(num, sizeof(num), "%lu", m.timestamp);      RING_PUT(num);
    RING_PUT(",\"ep\":");     snprintf(num, sizeof(num), "%lu", m.epoch);          RING_PUT(num);
    RING_PUT(",\"wt\":\"");    RING_PUT(m.wallTime);                                 RING_PUT("\"");
    RING_PUT(",\"dir\":\"");   { char d[2] = { m.dir, 0 }; RING_PUT(d); }            RING_PUT("\"");
    if (m.dir == 'C') { RING_PUT(",\"src\":\""); { char o[2] = { m.origin, 0 }; RING_PUT(o); } RING_PUT("\""); }
    RING_PUT(",\"command\":\"");RING_PUT(utf8);                                      RING_PUT("\"");
    RING_PUT(",\"len\":");    snprintf(num, sizeof(num), "%lu",
                                (unsigned long)(m.fullLen ? m.fullLen : m.len));    RING_PUT(num);
    if (m.fullLen > m.len) RING_PUT(",\"trunc\":1");   // only if a frame ever exceeds the ring entry
    if (m.sanitized)       RING_PUT(",\"san\":1");
    RING_PUT("}");
  }
  RING_PUT("]");
  RING_FLUSH();
  #undef RING_PUT
  #undef RING_FLUSH
  msgPollSeq = cur + take;    // resume here next time; the rest of the backlog waits
}
static uint32_t buildSerialConfig() {
  struct Entry { uint8_t d, p, s; uint32_t c; };
  static const Entry table[] = {
    {8,0,1,SERIAL_8N1},{8,0,2,SERIAL_8N2},
    {8,1,1,SERIAL_8E1},{8,1,2,SERIAL_8E2},
    {8,2,1,SERIAL_8O1},{8,2,2,SERIAL_8O2},
    {7,0,1,SERIAL_7N1},{7,0,2,SERIAL_7N2},
    {7,1,1,SERIAL_7E1},{7,1,2,SERIAL_7E2},
    {7,2,1,SERIAL_7O1},{7,2,2,SERIAL_7O2},
    {6,0,1,SERIAL_6N1},{5,0,1,SERIAL_5N1},
  };
  for (size_t i = 0; i < sizeof(table)/sizeof(table[0]); i++) {
    if (table[i].d == cfg.rs485DataBits &&
        table[i].p == cfg.rs485Parity   &&
        table[i].s == cfg.rs485StopBits) return table[i].c;
  }
  return SERIAL_8N1;
}

void rs485Begin() {
  // Enlarge the UART RX buffer BEFORE begin(). The default is 256 bytes, but a
  // full EEPROM dump response is ~565 bytes and streams in over ~590ms at 9600
  // baud. If taskRS485 is briefly preempted by other core-0 work while the frame
  // arrives, a 256-byte buffer (plus the 128-byte HW FIFO) can overflow and the
  // driver silently DROPS bytes -- producing mid-frame corruption. A 1024-byte
  // buffer holds a full frame with margin. Must be set before begin() to apply.
  rs485.setRxBufferSize(1024);
  rs485.begin(cfg.rs485Baud, buildSerialConfig(), RS485_RX_PIN, RS485_TX_PIN);
  gBusRate.uart = cfg.rs485Baud;
  rs485.setPins(-1, -1, -1, RS485_EN_PIN);
  rs485.setMode(UART_MODE_RS485_HALF_DUPLEX);
  DBG("[RS485] baud=%lu\n", cfg.rs485Baud);
}

// Inspect an outbound frame and update per-module display tracking. This runs
// for EVERY transmitted frame (called from rs485Send), so a well-formed display
// command sent through a raw path -- the Bus Monitor "Send Frame" box, the
// /api/rs485/send endpoint, or the MQTT splitflap/send topic -- updates tracking
// exactly like the high-level helpers do. Recognized forms:
//   m<id>-<char>  / m*-<char>   show character (broadcast with '*')
//   m<id>+<idx>   / m*+<idx>    show flap index (char becomes unknown)
//   m<id>h        / m*h         home (char becomes unknown)
// Anything else (provisioning mX..., version/dump/tuning commands, responses)
// is ignored. addr -1 means broadcast. Takes sfMutex internally; never call
// while already holding it.
static void sfTrackFromFrame(const uint8_t* data, size_t len) {
  // Minimum "m" + addr + cmd = 3 chars (e.g. "m*h"). Must start with 'm'.
  if (len < 3 || data[0] != 'm') return;
  // The provisioning/by-serial frames all use a literal 'X' as the address
  // token (mXadv, mXack, mXI, mXH, mXD, mXW, mXF). Those never change a known
  // module's displayed character, so skip them outright.
  if (data[1] == 'X') return;

  size_t i = 1;
  int addr;
  if (data[i] == '*') {            // broadcast
    addr = -1;
    i++;
  } else if (data[i] >= '0' && data[i] <= '9') {
    long v = 0;
    while (i < len && data[i] >= '0' && data[i] <= '9') {
      v = v * 10 + (data[i] - '0');
      i++;
      if (v > 254) return;         // out of valid id range -> not a display cmd
    }
    addr = (int)v;
  } else {
    return;                        // not an address we recognize
  }
  if (i >= len) return;
  char cmd = (char)data[i];

  if (cmd == '-') {                // show character: next byte is the char
    if (i + 1 >= len) return;
    char c = (char)data[i + 1];    // ASCII or a Windows-1252 high byte (euro/accents)
    if (!isFlapByte((uint8_t)c)) return;
    // Record for the display wall so it shows every written cell -- provisioned
    // or not, straight from the frame (independent of the module registry).
    if (addr < 0) memset(gWallChars, c, sizeof(gWallChars));       // broadcast
    else if (addr < (int)sizeof(gWallChars)) gWallChars[addr] = c;
    sfTrackChar(addr, c);
  } else if (cmd == '+') {         // show index: record index, char unknown
    long idx = 0;
    size_t j = i + 1;
    if (j >= len || data[j] < '0' || data[j] > '9') return;  // need a number
    while (j < len && data[j] >= '0' && data[j] <= '9') {
      idx = idx * 10 + (data[j] - '0');
      j++;
      if (idx > 63) { idx = -1; break; }   // out of flap range -> unknown
    }
    if (xSemaphoreTake(sfMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
      if (addr < 0) {
        for (int k = 0; k < sfModuleCount; k++) {
          if (sfModules[k].provisioned) {
            sfModules[k].flapIndex = (int)idx;
            sfModules[k].flapChar  = 0;
          }
        }
      } else {
        SFModule* m = sfFindById((uint8_t)addr);
        if (m) { m->flapIndex = (int)idx; m->flapChar = 0; }
      }
      xSemaphoreGive(sfMutex);
    }
  } else if (cmd == 'h' &&         // home: char becomes unknown.
             (i + 1 >= len || data[i + 1] == '\n' || data[i + 1] == '\r')) {
    // Guard against false matches: 'h' must be the whole command, not a prefix
    // of something else. (There is no other 'h...' display command, but this
    // keeps the matcher strict.)
    if (addr < 0) memset(gWallChars, 0, sizeof(gWallChars));        // broadcast home
    else if (addr < (int)sizeof(gWallChars)) gWallChars[addr] = 0;  // -> blank cell
    sfTrackChar(addr, 0);
  }
}

// Parse the address + command of an outbound frame for Quiet Time. Returns the
// command char (or 0 if not a normal addressed display frame) and sets *outAddr
// to the module id, or -1 for broadcast ('*'). Mirrors sfTrackFromFrame's
// address parsing. Used only to classify display-motion frames.
static char sfFrameCmd(const uint8_t* data, size_t len, int* outAddr) {
  *outAddr = -2;
  if (len < 3 || data[0] != 'm') return 0;
  if (data[1] == 'X') return 0;          // by-serial provisioning frame
  size_t i = 1;
  int addr;
  if (data[i] == '*') { addr = -1; i++; }
  else if (data[i] >= '0' && data[i] <= '9') {
    long v = 0;
    while (i < len && data[i] >= '0' && data[i] <= '9') {
      v = v * 10 + (data[i] - '0'); i++;
      if (v > 254) return 0;
    }
    addr = (int)v;
  } else return 0;
  if (i >= len) return 0;
  *outAddr = addr;
  return (char)data[i];
}

// True if the frame is normal display motion that Quiet Time should suppress:
// show character ('-'), show index ('+'), or home ('h'). Deliberate calibration
// moves (calibrate 'c', goto 'g', nudge 's') are intentionally NOT suppressed,
// since they only originate from an operator actively calibrating.
static bool sfFrameIsDisplayMotion(const uint8_t* data, size_t len) {
  int addr;
  char cmd = sfFrameCmd(data, len, &addr);
  if (cmd == 0) return false;
  if (cmd == '-' || cmd == '+') return true;
  if (cmd == 'h') {
    // 'h' must be the whole command (mXh / m*h), not a prefix of something else.
    size_t i = 1;
    if (data[i] == '*') i++;
    else { while (i < len && data[i] >= '0' && data[i] <= '9') i++; }
    size_t after = i + 1;   // byte after the 'h'
    if (after >= len || data[after] == '\n' || data[after] == '\r') return true;
  }
  return false;
}

// Remember the display the host requested while Quiet Time is on, so the reels
// can resync when it turns off. Only show-char/show-index frames carry display
// intent worth replaying; home is suppressed but not queued.
static void sfQuietCapturePending(const uint8_t* data, size_t len) {
  int addr;
  char cmd = sfFrameCmd(data, len, &addr);
  size_t i = 1; if (data[i]=='*') i++; else { while (i<len && data[i]>='0' && data[i]<='9') i++; }
  if (xSemaphoreTake(sfMutex, pdMS_TO_TICKS(50)) != pdTRUE) return;
  if (cmd == '-') {
    if (i + 1 < len) {
      char c = (char)data[i + 1];
      if (addr < 0) {
        for (int k = 0; k < sfModuleCount; k++)
          if (sfModules[k].provisioned) { sfModules[k].pendChar=c; sfModules[k].pendIndex=-1; sfModules[k].hasPend=true; }
      } else {
        SFModule* m = sfFindById((uint8_t)addr);
        if (m) { m->pendChar=c; m->pendIndex=-1; m->hasPend=true; }
      }
    }
  } else if (cmd == '+') {
    long idx = 0; size_t j = i + 1; bool got=false;
    while (j < len && data[j] >= '0' && data[j] <= '9') { idx = idx*10 + (data[j]-'0'); j++; got=true; if (idx>63){idx=-1;break;} }
    if (got) {
      if (addr < 0) {
        for (int k = 0; k < sfModuleCount; k++)
          if (sfModules[k].provisioned) { sfModules[k].pendChar=0; sfModules[k].pendIndex=(int)idx; sfModules[k].hasPend=true; }
      } else {
        SFModule* m = sfFindById((uint8_t)addr);
        if (m) { m->pendChar=0; m->pendIndex=(int)idx; m->hasPend=true; }
      }
    }
  }
  xSemaphoreGive(sfMutex);
}

// True iff `data[0..len)` (caller strips trailing CR/LF first) is a DIRECT,
// numeric-id firmware-version query "m<id>v" with no payload after the 'v'.
// This is the one frame the gateway must transmit WITHOUT a newline terminator
// (see sfQueryVersion() for the half-duplex turnaround reason). Broadcast "m*v",
// by-serial "mX.." frames, and anything with bytes after the 'v' are NOT matched
// and so keep their terminator.
/* The ONE frame the gateway ships without a terminator: a direct, numeric-id version query.
   Everything else keeps its newline, because framing every command is the safer default.
   Why this one is different, and why the exception stays narrow:
     A module acts on the command letter itself and answers immediately. A trailing newline is
     still clocking out while that reply starts, and the gateway is deaf while it transmits, so
     the reply's first bytes are lost. Measured on a v32 module at 9600 baud: "m5v" answered
     40 times out of 40, "m5v\n" answered 0 times out of 40.
     The module firmware authors expected the same race on Q, d and A. It does not show: those
     replies take milliseconds to prepare (an ADC read for Q, EEPROM assembly for d and A),
     which is far longer than the ~1 ms terminator, and "m5Q\n" also answered 40 out of 40. So
     they keep their terminators. If a module ever answers them fast enough to collide, the
     symptom is a reply missing its leading 'm' in the incident log, and this is where to
     widen the exception. */
static bool sfIsDirectVersionQuery(const uint8_t* data, size_t len) {
  int addr;
  if (sfFrameCmd(data, len, &addr) != 'v') return false;   // command must be 'v'
  if (addr < 0) return false;                              // numeric id only (reject m*v)
  size_t i = 1;                                            // locate the command char:
  while (i < len && data[i] >= '0' && data[i] <= '9') i++; //   skip 'm', then the digits
  return (i + 1 == len);                                   // 'v' must be the final byte
}

// Given a frame `data[0..len)` (caller strips trailing CR/LF first), return the
// length of the longest prefix that forms a COMPLETE, well-formed known command.
// Bytes beyond that are extraneous and the caller may trim them -- so "m4vDSassa"
// collapses to "m4v" instead of leaning on the module to ignore the junk. This is
// grammar ENFORCEMENT, not guessing: each command's payload shape is fixed by the
// (frozen) protocol. Frames we can't model confidently -- by-serial "mX.." frames
// and any unrecognized command char -- return the full length UNCHANGED, so a
// long restore map or a future command is never truncated. The raw-send bypass
// skips this entirely.
static size_t sfKnownCommandLen(const uint8_t* data, size_t len) {
  if (len < 2 || data[0] != 'm') return len;        // not an m-frame: leave as-is
  if (data[1] == 'X') return len;                   // by-serial frame: pass through untouched
  size_t i = 1;
  bool wildcard = false;
  if (data[i] == '*') {                             // wildcard address
    wildcard = true;
    i++;
  } else if (data[i] >= '0' && data[i] <= '9') {    // numeric id (0..254)
    long v = 0;
    while (i < len && data[i] >= '0' && data[i] <= '9') { v = v*10 + (data[i]-'0'); i++; }
    if (v > 254) return len;                         // invalid id: don't touch
  } else {
    return len;                                      // malformed address: leave as-is
  }
  if (i >= len) return len;                           // no command char yet: leave as-is
  char cmd = (char)data[i];
  i++;                                                // consume the command char
  switch (cmd) {
    // Zero-payload commands: complete the instant the command char is read.
    case 'h': case 'c': case 'd':
    case 'e': case 'R': case 'F':
      return i;                                       // trim anything after
    // Version query and combined all-fields dump ('A', v25+): zero-payload when
    // addressed by a numeric id, but a wildcard broadcast may carry an optional
    // "<lo>-<hi>" range (m*v0-49 / m*A0-49) -- pass those through untrimmed.
    case 'v': case 'A':
      return wildcard ? len : i;
    // Show one character: keep exactly one payload byte.
    case '-':
      if (i < len) i++;
      return i;
    // Numeric-payload commands: keep the leading run of digits.
    case '+': case 'o': case 't': case 's':
    case 'g': case 'a': case 'i': {
      size_t d = i;
      while (d < len && data[d] >= '0' && data[d] <= '9') d++;
      return (d == i) ? len : d;                      // no digits where expected: leave as-is
    }
    // Write calibrated position "<index>:<pos>" -- two numeric fields.
    case 'w': {
      size_t d = i;
      while (d < len && data[d] >= '0' && data[d] <= '9') d++;        // index
      if (d == i || d >= len || data[d] != ':') return len;          // malformed: leave as-is
      d++;                                                            // ':'
      size_t p = d;
      while (d < len && data[d] >= '0' && data[d] <= '9') d++;        // position
      return (d == p) ? len : d;                                      // no position digits: leave
    }
    default:
      return len;                                     // unknown command: pass through
  }
}

void rs485Send(const uint8_t* data, size_t len, bool raw) {
  if (!len || len > TX_MAX_BYTES) return;

  // --- Wire framing + sanitization (single choke point for every send path) --
  // Normal path: the gateway owns wire correctness so callers never have to:
  //   1) strip any trailing CR/LF the caller supplied,
  //   2) trim anything past a complete, well-formed known command, so a stray
  //      "m4vDSassa" becomes "m4v" rather than relying on the module to ignore
  //      the junk (see sfKnownCommandLen), then
  //   3) re-add exactly one '\n' terminator -- EXCEPT a direct numeric-id version
  //      query "m<id>v", which must ship bare to dodge the half-duplex turnaround
  //      collision (see sfQueryVersion). So "m1v", "m1v\n", "m1v\r\n", and even
  //      "m1vJUNK" all leave as bare "m1v", while "m5-A" and "m9o2832" leave
  //      correctly newline-terminated (which also spares payload commands the
  //      module's 50 ms idle-timeout wait).
  // Raw path (raw==true -- the Bus Monitor "Raw" toggle, or {"raw":true} on the
  // REST/MQTT send): transmit the caller's exact bytes verbatim, with no trim and
  // no terminator change -- a deliberate debugging escape hatch. Bus-collision
  // guarding, Quiet Time, tracking, logging, and the monitor ring still apply.
  size_t bare;
  bool   appendNL;
  bool   sanitized = false;     // true if sfKnownCommandLen trimmed trailing junk
  if (raw) {
    bare     = len;     // verbatim -- no stripping, no sanitizing
    appendNL = false;   // no terminator added
  } else {
    bare = len;
    while (bare > 0 && (data[bare-1] == '\n' || data[bare-1] == '\r')) bare--;
    if (!bare) return;                                  // nothing but terminators
    size_t preSan = bare;
    bare      = sfKnownCommandLen(data, bare);          // trim trailing junk
    sanitized = (bare < preSan);                        // bytes past a complete command were dropped
    appendNL  = !sfIsDirectVersionQuery(data, bare);    // version query => ship bare
  }
  if (!bare) return;

  // An internal symbol code (flapsym.h) is an artefact of decoding ♥ from UTF-8, not a flap.
  // Every display path either resolves it against a module's reel or converts it to its wire
  // letter; one that escaped would ask a module for flap 0x01, which it would answer by
  // hunting. Refuse the frame here -- the single door every send path goes through -- so a bug
  // upstream stops at the gateway instead of on the wall.
  if (flapFrameShowsInternal(data, bare)) {
    DBG("[TX] refused: unresolved symbol code in a show frame\n");
    return;
  }

  // Quiet Time: swallow normal display-motion frames so the flaps stay still.
  // The request is acknowledged (we return as if sent) and the desired display
  // is remembered for resync; nothing reaches the bus and tracking is unchanged.
  if (gQuietTime && quietPass != xTaskGetCurrentTaskHandle() && sfFrameIsDisplayMotion(data, bare)) {
    sfQuietCapturePending(data, bare);
    DBG("[QUIET] suppressed display frame (%u bytes)\n", (unsigned)bare);
    return;
  }
  // Collision avoidance on the half-duplex bus: if modules are mid-response
  // (e.g. the staggered reply train after a broadcast m*v), transmitting now
  // would fight their drivers, corrupting bytes and destroying the newline
  // terminators (observed as glued/garbled frames and poisoned serial numbers).
  // Hold off until the bus has been quiet for TX_BUS_GUARD_MS, bounded by
  // TX_BUS_WAIT_CAP_MS so we always make progress.
  //
  // From here through the monitor-ring push is the bus-touching critical section.
  // txMutex serializes it across taskWeb / taskNetwork / taskRS485 so two senders
  // can't interleave bytes on the UART. There are no early returns inside, so the
  // mutex is always released. (Held across sfTrackFromFrame/ringPush, which take
  // sfMutex/msgMutex -- order is txMutex -> {sfMutex,msgMutex}, never inverted.)
  if (txMutex) xSemaphoreTake(txMutex, portMAX_DELAY);
  {
    // gLastRxMs is advanced by taskRS485's read loop -- which is not running if the sender
    // IS taskRS485 (a scheduled frame, a deferred query), or if taskRS485 is parked behind
    // txMutex waiting for us. In both cases the marker froze, the guard saw a "quiet" bus
    // 12 ms later and transmitted into the middle of a module's 600-byte reply. So the wait
    // watches the UART itself: bytes arriving while we stand here count as activity whoever
    // is, or is not, reading them.
    unsigned long waitStart = millis();
    int pending = rs485.available();
    while (millis() - gLastRxMs < TX_BUS_GUARD_MS &&
           millis() - waitStart < TX_BUS_WAIT_CAP_MS) {
      vTaskDelay(pdMS_TO_TICKS(2));
      const int a = rs485.available();
      if (a > pending) gLastRxMs = millis();
      pending = a;
    }
  }
  busRateBeforeTx();                                        // never talk at the listening rate
  rs485.write(data, bare);                                  // the bare command...
  if (appendNL) { const uint8_t nl = '\n'; rs485.write(&nl, 1); }  // ...+ terminator unless version query
  rs485.flush();
  busRateNoteTx(data, bare);
  txCount++;
  // Update per-module display tracking from this frame. Doing it here -- the
  // single point every outbound frame passes through -- means raw sends are
  // tracked exactly like the high-level helpers, with no per-path duplication.
  sfTrackFromFrame(data, bare);
  gDisplayDirty = true;   // HA display sensor refresh (network task, rate-limited)
  // Log the transmitted frame (the command without a trailing terminator, for
  // readability -- the raw path may carry one). The monitor ring below keeps the
  // exact on-wire bytes. Cap the debug buffer at MSG_MAX_BYTES; long frames truncate.
  { char dbg[MSG_MAX_BYTES];
    size_t dlen = bare;
    while (dlen > 0 && (data[dlen-1] == '\n' || data[dlen-1] == '\r')) dlen--;
    if (dlen > sizeof(dbg) - 1) dlen = sizeof(dbg) - 1;
    memcpy(dbg, data, dlen); dbg[dlen] = '\0';
    DBG("[TX] %s%s\n", dbg, sanitized ? "  (sanitized)" : ""); }
  RS485Msg m;
  m.timestamp = millis();
  m.dir = 'T';
  m.origin = 0;          // origin only labels 'C' (command) rows, not bus TX/RX
  m.sanitized = sanitized;
  // Reconstruct the on-wire frame for the monitor ring (bare command plus the
  // terminator we actually sent), bounded to MSG_MAX_BYTES. This keeps TX ring
  // entries consistent with RX entries, which carry their own '\n'.
  size_t ringLen = (bare > RING_FRAME_BYTES) ? RING_FRAME_BYTES : bare;
  memcpy(m.data, data, ringLen);
  if (appendNL && ringLen < RING_FRAME_BYTES) m.data[ringLen++] = '\n';
  m.len     = ringLen;
  m.fullLen = bare + (appendNL ? 1 : 0);   // true on-wire length, even when the row is capped
  rtcFormatTime(m.wallTime, sizeof(m.wallTime));
  m.epoch = rtcEpochNow();   // UTC epoch; web UI renders in browser-local time
  ringPush(m);
  mqttPublishMsg(m);
  if (txMutex) xSemaphoreGive(txMutex);
}

// Straight to the wire: no monitor row, no MQTT copy, no tracking. For the bus-rate recovery,
// which says the same thing eighty times in four seconds to modules that cannot read it.
void rs485SendUnlogged(const char* s) {
  if (!s || !s[0]) return;
  if (txMutex) xSemaphoreTake(txMutex, portMAX_DELAY);
  busRateBeforeTx();
  rs485.write((const uint8_t*)s, strlen(s));
  rs485.flush();
  txCount++;
  gBusRate.lastTxMs = millis() | 1;
  if (txMutex) xSemaphoreGive(txMutex);
}

// Send a null-terminated ASCII string on RS485
void rs485SendStr(const char* s) {
  rs485Send((const uint8_t*)s, strlen(s));
}

// The one frame allowed to move a reel while Quiet Time is on: the home check's second home
// for a module that missed the broadcast (modules.cpp). The pass is the CALLING TASK, not a
// flag, so a display frame another task sends in the same instant is still suppressed.
void rs485SendThroughQuiet(const char* s) {
  quietPass = xTaskGetCurrentTaskHandle();
  rs485SendStr(s);
  quietPass = NULL;
}
