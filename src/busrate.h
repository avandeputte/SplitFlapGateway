// busrate.h -- the rate the WALL runs at, and getting every module there together. (v4.7)
//
// From module firmware v37 a v5 module can run the bus faster than 9600 baud, up to 115200,
// and is switched at runtime with 'B'. The rate is a property of the whole bus: one module
// left behind is deaf, and a gateway at the wrong rate is deaf to all of them. So `busRate`
// is not a UART setting. Changing it runs a procedure (module firmware README -> B, and
// tools/busrate.py there, which this follows step for step):
//
//   switch    m*B<rate> at the old rate, the UART to the new one, m*v999 to confirm it, then
//             every module is asked m<id>B. A module that missed it is fetched from the old
//             rate (or from 9600) one at a time, each visit kept far under the 2 s after which
//             the modules already switched would give up and fall back.
//   recovery  four seconds of traffic at 9600. Every module at another rate hears nothing but
//             framing errors, and drops to 9600 by itself -- whatever state the wall was in.
//
// What the modules guarantee, and this relies on:
//   - a new rate is on trial for 10 s; the first frame FOR that module at the new rate
//     confirms and saves it, otherwise it goes back;
//   - a module away from 9600 that hears 2 s of nothing but another rate drops to 9600;
//   - the bootloader always talks at 9600.
//
// A wall may only leave 9600 if EVERY module the gateway knows can follow: board v5 and
// firmware v37 or later. A supervisor (busRateTick) keeps that true afterwards:
//   - a module that can never follow (a v4 board, older firmware) appears  -> the wall is
//     brought to 9600 and the setting goes back to 9600;
//   - a module that cannot be judged yet (unprovisioned, version not read) -> the wall is
//     PARKED at 9600, the setting kept, and it returns by itself once every module is eligible.
// That second case is also how a new module gets onto a fast wall: a blank module advertises
// at 9600, which a gateway at 115200 never hears, so now and then -- while nothing is being
// sent -- the gateway listens at 9600 for a quarter of a minute. Listening disturbs nobody.

#ifndef SFGW_BUSRATE_H
#define SFGW_BUSRATE_H

#include "common.h"

#define BUS_RATE_COUNT        5
extern const uint32_t BUS_RATES[BUS_RATE_COUNT];     // 9600 19200 38400 57600 115200
#define MODULE_FW_BUSRATE     37       // first module firmware with 'B'
#define BUSRATE_BOARD         5        // the only board whose transceiver is on a hardware USART

#define BUSRATE_TRIAL_MS      10000UL  // the module's BUS_TRIAL_MS
#define BUSRATE_REPLY_MS      250UL    // a direct reply starts ~30 ms after the frame
#define BUSRATE_RECOVER_MS    4000UL   // > the module's 2 s, with plenty of bytes
#define BUSRATE_ROUNDS        3        // tries at fetching a module that missed the switch
#define BUSRATE_SETTLE_MS     6000UL   // since the last frame that moves a reel, before switching
#define BUSRATE_LISTEN_MS     16000UL  // an advertisement comes every 10-15 s
#define BUSRATE_LISTEN_EVERY  600000UL // look for strays this often on an idle fast wall
#define BUSRATE_LISTEN_IDLE   30000UL  // ... and only after this long without sending anything

enum BusRatePhase : uint8_t {
  BRP_IDLE = 0, BRP_WAITING, BRP_SWITCHING, BRP_CONFIRMING, BRP_RETRYING, BRP_RECOVERING,
  BRP_CHECKING, BRP_LISTENING
};
enum BusRateOutcome : uint8_t {
  BRO_NONE = 0,     // nothing has been tried since the gateway started
  BRO_OK,           // every module confirmed the rate
  BRO_PARTIAL,      // some did not: `missing` names them, the rest are at the new rate
  BRO_REFUSED,      // not started: a module cannot follow (message names it)
  BRO_RECOVERED,    // the wall was brought to 9600 by recovery
  BRO_CHECKED       // the start-up check found every module at the configured rate
};

struct BusRateState {
  volatile uint32_t uart     = 9600;        // the rate the UART is at NOW
  volatile uint8_t  phase    = BRP_IDLE;
  volatile uint8_t  outcome  = BRO_NONE;
  volatile uint32_t from     = 0, to = 0;   // of the last switch
  volatile uint16_t asked    = 0, confirmed = 0;
  uint8_t           missing[32] = {0};      // bit per id: asked, and not at `to`
  char              msg[120] = "";          // the last outcome, in words
  volatile unsigned long endMs = 0;
  volatile uint32_t endEpoch  = 0;
  volatile bool     parked    = false;      // held at 9600 although the setting is faster
  char              parkWhy[96] = "";
  volatile unsigned long lastMotionMs = 0;  // last frame sent that turns a reel
  volatile unsigned long lastTxMs     = 0;  // last frame sent at all
  volatile bool     listening = false;      // UART at 9600 to hear strays; any send ends it
  volatile unsigned long advHeardMs = 0;    // an advertisement was parsed (millis)
};
extern BusRateState gBusRate;

bool busRateValid(uint32_t rate);
static inline uint32_t busUartRate() { return gBusRate.uart; }
// Milliseconds `bytes` take on the wire at the rate the UART is at now (8N1: ten bits a byte).
unsigned long busWireMs(size_t bytes);
// A module's broadcast reply slot at the current rate: 'v' = 40 + 60 x 9600/rate,
// 'A' = 130 + 570 x 9600/rate, in integer milliseconds (the module's own formula).
unsigned long busSlotMs(char cmd);
// Move the UART to `rate`: waits until the last byte sent is on the wire, plus 5 ms. The
// receive side drops whatever partial line it held. Never call with txMutex held.
void busUartSet(uint32_t rate);

// Can the wall leave 9600? False names the module that blocks it. `transient` (may be NULL)
// is set when the blocker may yet become eligible: unprovisioned, or its version unread.
bool busRateEligible(char* why, size_t whyLen, bool* transient = NULL);

// The setting. Validates, checks eligibility, stores it and starts the switch in the
// background. False, with a reason, when it is refused or the bus is busy.
bool busRateRequest(uint32_t rate, char* err, size_t errLen);
// Recovery, then the switch back to the configured rate. For a wall in an unknown state.
bool busRateRecoverRequest(char* err, size_t errLen);
// Run the start-up check now (it also runs once by itself after boot).
bool busRateCheckRequest(char* err, size_t errLen);
// Listen at 9600 for unprovisioned modules now, instead of waiting for the next round.
bool busRateListenRequest(char* err, size_t errLen);
bool busRateBusy();                              // a job is running

void busRateInit();                              // once from setup(), after loadConfig()
void busRateTick();                              // taskNetwork, about once a second

// For a job that owns the bus already and must leave the wall's rate for a while (the module
// firmware update). Both block. busRateRestoreAfter() is recovery, then the switch back to
// the configured rate if every module can still follow, else the setting returns to 9600.
void busRateRestoreAfter(const char* holdReason);

// Hooks.
void busRateNoteReply(int id, uint32_t rate);    // a 'B' reply, or the tail of a 'Q' (taskRS485)
void busRateBeforeTx();                          // rs485Send, with txMutex held
void busRateNoteTx(const uint8_t* data, size_t len);   // rs485Send, after the frame went out

// {"configured":115200,"uart":115200,"rates":[...],"eligible":true,"blocker":"","state":"idle",
//  "parked":false,"parkedWhy":"","last":{...}}
void busRateJson(char* out, size_t outLen);

#endif // SFGW_BUSRATE_H
