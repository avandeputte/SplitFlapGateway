// rs485.h -- RS-485 bus: monitor ring, low-level UART, and the send API.

#ifndef SFGW_RS485_H
#define SFGW_RS485_H

#include "common.h"

/* ----------------------------------------------------------
   Message ring buffer
---------------------------------------------------------- */
struct RS485Msg {
  unsigned long timestamp;
  char          dir;            // 'T' transmitted to bus, 'R' received from a module, 'C' inbound REST/MQTT command marker
  char          origin;         // 'C' rows only: 'R' REST or 'M' MQTT (0 for TX/RX)
  bool          sanitized;      // TX only: true if the gateway trimmed trailing junk past a complete command
  uint8_t       data[RING_FRAME_BYTES];
  size_t        len;            // bytes STORED here (capped at RING_FRAME_BYTES)
  size_t        fullLen;        // bytes actually on the wire; > len means the row is truncated
  char          wallTime[24];   // gateway-TZ string (MQTT / serial debug)
  unsigned long epoch;          // UTC epoch at capture (0 if RTC not valid);
                                // the web UI renders this in the BROWSER's
                                // local timezone -- no gateway TZ config needed
};

// ---- owned globals (defined in globals.cpp) ----
extern SemaphoreHandle_t txMutex;
extern StaticSemaphore_t txMutexBuf;
extern RS485Msg* msgRing;
extern volatile int msgHead;
/* Sequence numbers, not slot indices: with a ring this size a reader that goes away for a
   while must be able to tell that frames were overwritten before it came back, which a bare
   index cannot express. msgSeq counts every frame ever pushed; msgPollSeq is the next one a
   reader wants. The difference is the backlog, and a backlog larger than the ring is the
   amount that was missed. */
extern volatile uint32_t msgSeq;
extern volatile uint32_t msgPollSeq;
extern StaticSemaphore_t msgMutexBuf;
extern SemaphoreHandle_t msgMutex;
extern HardwareSerial rs485;
extern volatile unsigned long rxCount;
extern volatile unsigned long txCount;
extern volatile unsigned long sfParseRejects;
// Bus health (v3.14). A reply that overruns the receive accumulator, or never reaches its
// newline, used to be dropped in silence -- indistinguishable from a module that said nothing,
// which is exactly the case that is hard to debug. Count it, and remember how big the largest
// frame we have actually seen is, so "the module is quiet" and "the module answered with 612
// bytes and we binned it" stop looking the same.
extern volatile unsigned long rxDropped;   // frames discarded: too long, or no terminator
extern volatile unsigned long rxDropBytes; // bytes in the most recent such frame
extern volatile unsigned long rxMaxLen;    // longest COMPLETE frame received since boot
extern volatile unsigned long rxLastLen;   // length of the most recent complete frame

void psramAllocInit();
// A large buffer in PSRAM (internal RAM as a fallback), zeroed. Internal RAM is what the
// WiFi/TCP stack lives on during a web-OTA upload -- anything big that is not on a hot path
// belongs here instead.
void* psramAlloc(const char* name, size_t bytes);
void ringPush(const RS485Msg& m);
void ringPushCommand(char origin, const char* desc);  // log an inbound REST/MQTT command ('C' row)
// Stream the frames captured since the last call as a JSON array. The rows are emitted in
// bounded chunks through `emit` rather than returned as one String: a full ring of
// whole-frame rows is ~150 KB once escaped, which has no business on the internal heap.
void ringDrain(void (*emit)(const char* chunk));
void rs485Begin();
void rs485Send(const uint8_t* data, size_t len, bool raw = false);
/* CRC-16/CCITT-FALSE: polynomial 0x1021, initial value 0xFFFF, no reflection, no final XOR.
   The check value for "123456789" is 0x29B1. This is the module firmware's definition. */
uint16_t sfCrc16(const uint8_t* data, size_t len);
/* Send `frame` (no terminator) as ~HHHH<frame>\n. A checksummed frame must always carry its
   terminator: the module decides where the frame ends before it checks it. */
void rs485SendChecked(const char* frame);
// Checksummed traffic, counted for the Status tab: frames verified, and frames dropped because
// their checksum did not match. rxCrcFail climbing means the wire is corrupting frames.
extern volatile unsigned long rxCrcOk, rxCrcFail;
extern volatile bool rxLastChecked;      // was the most recently parsed reply checksummed?
void rs485SendStr(const char* s);
void rs485SendUnlogged(const char* s);   // see rs485.cpp
// Send a display-motion frame even though Quiet Time is on. For the home check only: it is
// the gateway finishing the blanking that Quiet Time asked for, not content.
void rs485SendThroughQuiet(const char* s);

// ---- scheduled (paced) outbound frames ----
// /api/rs485/batch paces a cascade so modules receive frames staggered (the companion's
// animation styles rely on it). It used to do that with delay() between sends -- INSIDE
// the web handler, on taskWeb. On the one-connection-at-a-time WebServer that froze the
// whole HTTP server for the batch's duration (up to 8 s), during which concurrent
// connections piled up in lwIP's accept queue holding TCP window buffers. On the LED-panel
// port this drove min-free internal heap toward exhaustion; here the heap is roomier but
// the freeze itself (an 8 s unresponsive web UI on a big batch) is reason enough to fix.
//
// So pacing moves OFF taskWeb: the handler stamps each frame with a due time and enqueues
// it here, then returns immediately. taskRS485 -- which already wakes every 5 ms -- sends
// each frame when its due time arrives. The web server never blocks; the cascade is
// unchanged (the 5 ms tick quantises step_ms, which is 5..30 ms anyway).
// One slot more than the largest batch (512 frames): a frame that did not fit used to be sent
// inline at once -- AHEAD of the 127 queued before it, and unpaced. 640 x 54 B = 35 KB of PSRAM.
#define TXQ_SIZE       640
#define TXQ_FRAME_MAX  48      // display/index/home frames fit; longer ones send inline
struct TxQItem { uint32_t dueMs; uint16_t len; uint8_t data[TXQ_FRAME_MAX]; };
extern TxQItem* txQueue;                 // PSRAM ring (SPSC: taskWeb in, taskRS485 out)
extern volatile int txQHead, txQTail;
extern SemaphoreHandle_t txQMutex;
extern StaticSemaphore_t txQMutexBuf;
// Enqueue one frame for delivery at dueMs (millis timebase). Returns false if it will not
// fit (too long, or queue full) -- caller should then send it inline via rs485Send.
bool rs485SendScheduled(const uint8_t* data, size_t len, uint32_t dueMs);
// When a new paced run should start: now, or `stepMs` after the last frame still waiting in
// the queue. Each request used to start its own clock at millis(), so a second batch arriving
// while the first was still draining was already "due" frame by frame as the first finished,
// and went out back to back -- the unpaced burst that pacing exists to prevent.
uint32_t rs485PaceStart(uint32_t stepMs);
// Send every queued frame whose due time has arrived. Called by taskRS485 each tick.
void rs485PollScheduled(uint32_t now);

#endif // SFGW_RS485_H
