#include "gateway.h"



// modules.cpp -- split-flap module registry and protocol.
// Three concerns: (1) the in-RAM registry of known modules (sfUpsert/sfFindById
// ... under sfMutex) and its FATFS persistence; (2) command builders that emit
// the ASCII bus protocol via rs485Send (sfSendChar, sfHome, sfProvision, ...);
// (3) sfParseResponse, which decodes every inbound frame (version/dump/calib/
// diagnostics/advertisement/ack) and updates the registry or capture mailboxes.
// ---- file-private forward declarations ----
static SFModule* sfFindBySN(const char* sn);
static SFModule* sfUpsert(uint8_t id, const char* sn);
static bool sfApplyVersionFields(uint8_t id, const char* fwCopy, const char* sn,
                                 uint8_t board = 0);
static bool sfDedupeBySNLocked(const char* sn);
static bool sfNoteCorruptVersionReply(uint8_t id);
static bool sfValidSN(const char* sn);
static inline void sfTouch(SFModule* m);
static void sfRestoreBySN(const char* payload);
static void sfSetAutoHome(int addr, bool enable);
static void sfSetId(int currentAddr, int newId);
static void sfTrackCharLocked(int addr, char c);

/* ----------------------------------------------------------
   Split-flap protocol helpers
---------------------------------------------------------- */

// Find or create a module registry entry by ID
SFModule* sfFindById(uint8_t id) {
  for (int i = 0; i < sfModuleCount; i++)
    if (sfModules[i].id == id) return &sfModules[i];
  return NULL;
}

// Find module by serial number
static SFModule* sfFindBySN(const char* sn) {
  if (!sn || !sn[0]) return NULL;          // id 255 with no serial reaches here: see sfUpsert
  for (int i = 0; i < sfModuleCount; i++)
    if (strcmp(sfModules[i].serialNum, sn) == 0) return &sfModules[i];
  return NULL;
}

// A serial number is a module's true identity, but its id changes on
// (de)provision. A stale in-flight frame carrying an old id can briefly create a
// second registry entry for a serial we already track (seen as duplicate cards
// in the grid after a deprovision). This collapses any extra entries sharing a
// serial down to the FIRST one, keeping the registry's "one serial = one module"
// invariant. Caller MUST already hold sfMutex. Returns true if anything changed.
static bool sfDedupeBySNLocked(const char* sn) {
  if (!sn || !sn[0]) return false;
  int first = -1;
  bool changed = false;
  for (int i = 0; i < sfModuleCount; ) {
    if (strcmp(sfModules[i].serialNum, sn) == 0) {
      if (first < 0) { first = i; i++; continue; }
      // Duplicate: drop it (shift the tail down, stable order).
      for (int j = i; j < sfModuleCount - 1; j++) sfModules[j] = sfModules[j + 1];
      sfModuleCount--;
      memset(&sfModules[sfModuleCount], 0, sizeof(SFModule));
      changed = true;
    } else i++;
  }
  return changed;
}

// Bumped by sfModulesClear(), read by sfModulesSave(): a save that straddles a clear discards
// itself instead of resurrecting the registry that was just wiped.
static volatile uint32_t sfRegistryGen = 0;

// Add or update a module entry
static SFModule* sfUpsert(uint8_t id, const char* sn) {
  SFModule* m = (id != 255) ? sfFindById(id) : sfFindBySN(sn);
  bool isNew = false;
  if (!m) {
    if (sfModuleCount >= MAX_MODULES) return NULL;
    m = &sfModules[sfModuleCount++];
    memset(m, 0, sizeof(SFModule));
    m->id = id;
    m->flapIndex = -1;
    m->flapChar  = 0;
    // Its reel is not known yet, and memset would have said "0 flaps" -- which is a lie a
    // capabilities response would repeat. -99 means NOT KNOWN, and schedules the background
    // fill to go and ask. (A module loaded from FATFS overwrites both: its set is already
    // known, and asking again would spend ~2 s of bus time to learn what we wrote down.)
    m->flapCount = -99;
    m->flapChars[0] = 0;
    m->flapDueMs = millis() + FLAPSET_QUERY_MS;
    m->flapTries = 0;
    isNew = true;
  }
  if (sn && sn[0]) strlcpy(m->serialNum, sn, sizeof(m->serialNum));
  m->lastSeen = millis();
  m->probeMs  = 0;   // module is transmitting -> cancel any pending stale probe
  unsigned long ep = rtcEpochNow();
  if (ep) m->lastSeenEpoch = ep;
  if (isNew) sfModulesDirty = true;  // new module -> persist
  return m;
}
// Mount the FATFS partition. Format on first use if needed.
void sfFsInit(bool forceFormat) {
  // Panic-recovery (see main.cpp): when the supervisor has seen too many crash reboots in a row,
  // the FATFS is probably what keeps crashing the boot, so wipe it before mounting. FFat.format()
  // must run while UNMOUNTED, so it goes first -- before any begin().
  if (forceFormat) {
    printf("[RECOVERY] reformatting FATFS -- discarding possibly-corrupt state\n");
    FFat.format();
  }
  // Try to mount WITHOUT auto-format first (fast path on every normal boot).
  if (FFat.begin(false)) {
    sfFsReady = true;
    DBG("[MOD] FATFS mounted (%lu KB free)\n",
        (unsigned long)(FFat.freeBytes() / 1024));
    return;
  }
  // First boot after flashing: the partition is unformatted. Formatting a
  // ~10MB partition is a long blocking flash operation -- log it clearly so
  // the delay is expected, and so the watchdog boot grace period covers it.
  printf("[MOD] FATFS not formatted -- formatting now (one-time, may take a while)...\n");
  if (FFat.begin(true)) {       // true = format if mount fails
    sfFsReady = true;
    printf("[MOD] FATFS formatted and mounted (%lu KB free)\n",
           (unsigned long)(FFat.freeBytes() / 1024));
  } else {
    sfFsReady = false;
    printf("[MOD] FATFS mount/format failed -- module persistence disabled\n");
  }
}

// Save the current registry to the FATFS file.
// What reel does this module have, and how do we know?
//
//   REPORTED  it told us, in the v31+ tail of an 'A' reply. This is the only answer that is
//             evidence rather than inference.
//   ASSUMED   it is older than v31 and CANNOT tell us. It almost certainly has the reel its
//             firmware was built with (FLAPSET_DEFAULT), and saying so is far more useful than
//             saying nothing -- but "almost certainly" is not "reported", so /api/capabilities
//             lists these modules by id under "assumed" and lets the caller decide how much to
//             trust the guess. A gateway that folded the guess in silently would be lying at
//             exactly the moment someone had reflashed a module with a custom reel.
//   UNKNOWN   v31+, but it has not answered yet (the background fill has not reached it, or it
//             is off the bus). Not a guess and not a fact: excluded from the union entirely.
//
// Call with sfMutex HELD. `out` must have room for SF_MAX_FLAPS + 1.
FlapSetSource sfFlapSetOf(const SFModule& m, char* out) {
  if (m.flapCount > 0 && m.flapChars[0]) {
    strlcpy(out, m.flapChars, SF_MAX_FLAPS + 1);
    return FLAPSET_REPORTED;
  }
  // No set, and old enough to be unable to give one. atoi("") is 0, so an UNREAD version is not
  // mistaken for an ancient one -- that module is unknown, not assumed.
  if (m.fwVersion[0] && atoi(m.fwVersion) > 0 && atoi(m.fwVersion) < FLAPSET_FW_MIN) {
    strlcpy(out, FLAPSET_DEFAULT, SF_MAX_FLAPS + 1);
    return FLAPSET_ASSUMED;
  }
  out[0] = 0;
  return FLAPSET_UNKNOWN;
}

// The 255-record staging buffer the registry is written through and read back into. It is
// 26 KB, and it was a function-local `static` in each of the two functions below -- so 53 KB of
// INTERNAL RAM, permanently, for something used twice a minute at most. That is the memory a
// browser firmware upload needs: the WiFi/TCP stack queues what arrives while a chunk is being
// written to flash, and on a 1.5 MB image the low-water mark was under 6 KB. Same reasoning as
// psramAllocInit() and the capabilities scratch; allocated on first use, never freed. Save
// holds sfMutex while it fills this, and load runs at boot before any task exists, so the two
// never overlap.
static PersistedModule* persistBuf() {
  static PersistedModule* buf = NULL;
  if (!buf) buf = (PersistedModule*) psramAlloc("module persistence staging",
                                                sizeof(PersistedModule) * MAX_MODULES);
  return buf;
}

void sfModulesSave() {
  if (!sfFsReady) return;
  // Build a compact array of durable records under sfMutex.
  PersistedModule* recs = persistBuf();
  if (!recs) return;                         // no memory anywhere: better to skip than crash
  int n = 0;
  if (sfMutex) xSemaphoreTake(sfMutex, portMAX_DELAY);
  for (int i = 0; i < sfModuleCount && n < MAX_MODULES; i++) {
    const SFModule& m = sfModules[i];
    recs[n].id            = m.id;
    strlcpy(recs[n].serialNum, m.serialNum, sizeof(recs[n].serialNum));
    recs[n].provisioned   = m.provisioned;
    recs[n].acked         = m.acked;
    strlcpy(recs[n].fwVersion, m.fwVersion, sizeof(recs[n].fwVersion));
    recs[n].lastSeenEpoch = m.lastSeenEpoch;
    recs[n].board         = m.board;
    recs[n].flapCount     = m.flapCount;
    strlcpy(recs[n].flapChars, m.flapChars, sizeof(recs[n].flapChars));
    n++;
  }
  if (sfMutex) xSemaphoreGive(sfMutex);

  // Write to a temp file then rename, so a crash mid-write can't corrupt
  // the existing good copy.
  const uint32_t gen = sfRegistryGen;      // a Clear during this save must win (see below)
  File f = FFat.open(MODULES_FILE ".tmp", "w");
  if (!f) { printf("[MOD] registry save: cannot open the temp file\n"); return; }
  ModulesFileHeader hdr = { MODULES_MAGIC, n };
  size_t wrote = f.write((const uint8_t*)&hdr, sizeof(hdr));
  if (n > 0) wrote += f.write((const uint8_t*)recs, n * sizeof(PersistedModule));
  f.close();
  // Only a COMPLETE temp file may replace the good one. The results were ignored: on a full
  // filesystem (the trace alone can be 4 MB) a short temp file was renamed over the registry,
  // the next boot rejected it on its size, and the wall came up with no modules at all.
  if (wrote != sizeof(hdr) + (size_t)n * sizeof(PersistedModule)) {
    FFat.remove(MODULES_FILE ".tmp");
    printf("[MOD] registry save FAILED (wrote %u bytes) -- kept the previous file\n", (unsigned)wrote);
    return;
  }
  // "Clear all modules" removes the file. If it ran while this save was between its snapshot
  // and its rename, the rename put the pre-clear registry straight back.
  if (gen != sfRegistryGen) { FFat.remove(MODULES_FILE ".tmp"); return; }
  FFat.remove(MODULES_FILE);
  if (!FFat.rename(MODULES_FILE ".tmp", MODULES_FILE))
    printf("[MOD] registry save: rename failed -- the new copy is in " MODULES_FILE ".tmp\n");
  DBG("[MOD] Saved %d modules to FATFS\n", n);
}

// Load persisted modules from the FATFS file at boot, pruning stale entries.
void sfModulesLoad() {
  if (!sfFsReady) return;
  // A save replaces the file by remove-then-rename (FAT has no atomic replace). Power lost
  // between the two leaves only the temp file -- which is complete, or it would not have
  // been allowed to replace anything. Finish the job instead of booting with an empty wall.
  if (!FFat.exists(MODULES_FILE) && FFat.exists(MODULES_FILE ".tmp")) {
    printf("[MOD] finishing an interrupted registry save\n");
    FFat.rename(MODULES_FILE ".tmp", MODULES_FILE);
  }
  if (!FFat.exists(MODULES_FILE)) { DBG("[MOD] no saved module file\n"); return; }
  File f = FFat.open(MODULES_FILE, "r");
  if (!f) { DBG("[MOD] open for read failed\n"); return; }

  ModulesFileHeader hdr;
  if (f.read((uint8_t*)&hdr, sizeof(hdr)) != sizeof(hdr) ||
      hdr.magic != MODULES_MAGIC || hdr.count <= 0 || hdr.count > MAX_MODULES) {
    DBG("[MOD] bad/empty module file -- skipping\n");
    f.close();
    return;
  }
  PersistedModule* recs = persistBuf();
  if (!recs) { DBG("[MOD] no staging buffer -- module file not loaded\n"); return; }
  size_t want = (size_t)hdr.count * sizeof(PersistedModule);
  size_t got  = f.read((uint8_t*)recs, want);
  f.close();
  if (got != want) {
    DBG("[MOD] file size mismatch (%u != %u) -- skipping\n",
        (unsigned)got, (unsigned)want);
    return;
  }

  int loaded = 0, pruned = 0;
  if (sfMutex) xSemaphoreTake(sfMutex, portMAX_DELAY);
  for (int i = 0; i < hdr.count && sfModuleCount < MAX_MODULES; i++) {
    // The registry is permanent (v3.12): a record is never dropped for age. A module
    // not heard from in a long time is re-queried by sfModulesPruneStale, not forgotten,
    // so /api/capabilities and the module list are complete from the first second after
    // boot rather than after every module has been asked again.
    // Skip records whose SN fails validation: a bus collision before the
    // validation fix could have persisted a garbage SN (e.g. a glued frame
    // tail). Dropping the record here HEALS the registry -- the module
    // re-registers with its correct SN on its next version response.
    {
      char snChk[21];
      strlcpy(snChk, recs[i].serialNum, sizeof(snChk));
      if (snChk[0] && !sfValidSN(snChk)) {
        DBG("[MOD] dropping persisted record id=%d with corrupt SN\n", recs[i].id);
        pruned++;
        continue;
      }
    }
    SFModule* m = &sfModules[sfModuleCount++];
    memset(m, 0, sizeof(SFModule));
    m->id            = recs[i].id;
    strlcpy(m->serialNum, recs[i].serialNum, sizeof(m->serialNum));
    m->provisioned   = recs[i].provisioned;
    m->acked         = recs[i].acked;
    strlcpy(m->fwVersion, recs[i].fwVersion, sizeof(m->fwVersion));
    m->board         = recs[i].board;   // only a 'v' reply carries it; keep it across boots
    m->flapCount = recs[i].flapCount;                                  // ~90 s of bus time,
    strlcpy(m->flapChars, recs[i].flapChars, sizeof(m->flapChars));    // not re-read at boot
    m->lastSeenEpoch = recs[i].lastSeenEpoch;
    m->flapIndex     = -1;
    m->flapChar      = 0;
    m->lastSeen      = 0;   // not seen yet this boot
    loaded++;
  }
  if (sfMutex) xSemaphoreGive(sfMutex);
  DBG("[MOD] Loaded %d modules from FATFS (%d dropped as corrupt)\n", loaded, pruned);
}

// Wipe both the in-memory registry and the persisted file.
void sfModulesClear() {
  if (sfMutex) xSemaphoreTake(sfMutex, portMAX_DELAY);
  sfRegistryGen = sfRegistryGen + 1;       // invalidates a save already in flight
  sfModuleCount = 0;
  memset(sfModules, 0, sizeof(SFModule) * MAX_MODULES);
  if (sfMutex) xSemaphoreGive(sfMutex);
  if (sfFsReady) { FFat.remove(MODULES_FILE); FFat.remove(MODULES_FILE ".tmp"); }
  sfModulesDirty = false;
  DBG("[MOD] Registry cleared (memory + FATFS)\n");
}

// Two-phase stale handling, called periodically:
//   Phase 1: a module unseen for MODULE_STALE_SECS that isn't being probed is
//            sent a version query (m<id>v) and given MODULE_PROBE_GRACE_MS to
//            reply. A reply (sfTouch) clears the probe and keeps the module.
//   Phase 2: a probed module whose grace window has elapsed without a reply is
//            RE-probed, up to MODULE_PROBE_MAX_TRIES times, and only dropped
//            once all attempts are exhausted. One lost reply is not proof of
//            absence: modules only speak when addressed, and a single probe
//            reply is easily lost to a bus collision while the host is streaming
//            display frames on the half-duplex bus. Retrying across cycles lets
//            the reply land during a quieter moment before we evict a live,
//            still-displaying module.
// Version queries are sent OUTSIDE sfMutex (rs485Send re-takes the lock via
// frame tracking, so probing under it would deadlock): IDs to probe are
// collected under the lock, then queried after release.
// Two jobs, once a minute.
//
// PROVISIONED modules are RE-QUERIED, never removed (v3.12: this used to be a prune). One not
// heard from in MODULE_STALE_SECS gets a bare version query so its record (firmware, serial,
// last-seen) stays current and a swapped or re-flashed module is noticed. It is NEVER removed
// for not answering: the registry is permanent, and only Identify All, De-provision or a
// corrupt record takes an entry out. After MODULE_PROBE_MAX_TRIES unanswered queries the
// module is left alone for MODULE_REPROBE_BACKOFF_MS, then asked again. A reply (any frame ->
// sfTouch) clears the probe state.
//
// UNPROVISIONED modules are DROPPED after UNPROV_STALE_MS of not advertising. They are the
// opposite case: they announce themselves unprompted every 10-15 s, so silence is evidence
// rather than the absence of it.
void sfModulesPruneStale() {
  unsigned long nowEp = rtcEpochNow();
  unsigned long nowMs = millis();
  static uint8_t toProbe[MAX_MODULES];
  int probeN = 0;

  if (sfMutex) xSemaphoreTake(sfMutex, portMAX_DELAY);

  // Unprovisioned modules first, and they are the one kind that CAN be dropped for going
  // quiet: an advertising module speaks every 10-15 s on its own, so silence means it is no
  // longer there. (A provisioned module only speaks when addressed, which is why the registry
  // keeps those for ever and re-queries them instead.) Dropping them keeps the Modules tab
  // honest -- a module that was provisioned from another gateway, or simply unplugged, used to
  // sit in the list as a card for something that no longer exists.
  for (int i = sfModuleCount - 1; i >= 0; i--) {
    SFModule& m = sfModules[i];
    if (m.provisioned && m.id != 255) continue;
    // lastSeen is millis() of the last frame from it, 0 if it has not been heard THIS boot (a
    // restored record, or one just created). Either way the clock starts now and runs out in
    // UNPROV_STALE_MS.
    if (m.lastSeen == 0) { m.lastSeen = nowMs; continue; }
    if (nowMs - m.lastSeen < UNPROV_STALE_MS) continue;
    DBG("[MOD] unprovisioned %s has not advertised in %lu s -- dropped\n",
        m.serialNum[0] ? m.serialNum : "(no serial)", (nowMs - m.lastSeen) / 1000UL);
    for (int j = i; j < sfModuleCount - 1; j++) sfModules[j] = sfModules[j + 1];
    sfModuleCount--;
    memset(&sfModules[sfModuleCount], 0, sizeof(SFModule));
    sfModulesDirty = true;
  }

  // The re-query half needs a wall clock (last-seen is kept in RTC epoch so it survives a
  // reboot); the sweep above does not, and runs whether or not the clock has been set.
  if (!nowEp) { if (sfMutex) xSemaphoreGive(sfMutex); return; }

  for (int i = 0; i < sfModuleCount; i++) {
    SFModule& m = sfModules[i];
    if (!m.provisioned || m.id == 255) continue;   // an advertising module has no id to query
    bool stale = (m.lastSeenEpoch && nowEp > m.lastSeenEpoch &&
                  (nowEp - m.lastSeenEpoch) > MODULE_STALE_SECS);
    if (!stale) continue;
    if (m.probeMs != 0 && (long)(nowMs - m.probeMs) < 0) continue;   // grace / backoff pending
    if (m.probeTries >= MODULE_PROBE_MAX_TRIES) {
      // Still silent after the retries: back off, keep the record, try again later.
      m.probeTries = 0;
      m.probeMs    = nowMs + MODULE_REPROBE_BACKOFF_MS;
      DBG("[MOD] module %d silent after %d re-queries -- kept, next try in %lu min\n",
          m.id, MODULE_PROBE_MAX_TRIES, MODULE_REPROBE_BACKOFF_MS / 60000UL);
      continue;
    }
    if (probeN < MODULE_PROBE_BATCH) {
      // Bounded batch per cycle keeps the query burst short and collision-free;
      // further quiet modules are asked on later cycles.
      m.probeMs = nowMs + MODULE_PROBE_GRACE_MS;
      m.probeTries++;
      toProbe[probeN++] = m.id;
    }
  }
  if (sfMutex) xSemaphoreGive(sfMutex);

  // Send the probes now that the lock is released. SPACE THEM OUT: a module
  // answers a bare 'v' query synchronously and instantly, so firing them
  // back-to-back makes each reply collide with the next query on the half-duplex
  // bus -- the replies are lost and live modules get dropped despite being
  // "probed". A short gap lets each reply land and be parsed (sfTouch clears the
  // probe and refreshes lastSeen) before the next query goes out.
  for (int i = 0; i < probeN; i++) {
    DBG("[MOD] quiet module %d -- re-querying\n", toProbe[i]);
    sfQueryVersion(toProbe[i]);
    for (unsigned long w = 0; w < MODULE_PROBE_SPACING_MS; w += 10) {
      wdgNetMs = millis();                  // keep the net-task watchdog fed
      vTaskDelay(pdMS_TO_TICKS(10));
    }
  }
}

/* ----------------------------------------------------------
   Send split-flap commands
   All generate the ASCII bus protocol and call rs485SendStr()
---------------------------------------------------------- */

// Display a character on one module.  addr=-1 = broadcast.
// The gateway does NOT translate the character to a flap index -- the module
// firmware does that itself. We only ensure it is a printable ASCII byte and
// uppercase it (the flap set is uppercase), then send m<id>-<char> verbatim.
// Record the character a module is now displaying. addr<0 means a broadcast
// was sent, so every known module shows the same character -- update them all.
// Pass c=0 to mark the displayed character as unknown (e.g. after a home, when
// the module has left its previous flap but we can't name the new one without
// the module's flap table). flapIndex is cleared because the gateway tracks the
// character, not the index, on the char path. Caller must already hold sfMutex.
static void sfTrackCharLocked(int addr, char c) {
  if (addr < 0) {
    for (int i = 0; i < sfModuleCount; i++) {
      if (sfModules[i].provisioned) {
        sfModules[i].flapChar  = c;
        sfModules[i].flapIndex = -1;
      }
    }
  } else {
    SFModule* m = sfFindById((uint8_t)addr);
    if (m) { m->flapChar = c; m->flapIndex = -1; }
  }
}

// Mutex-wrapping convenience for callers that are not already holding sfMutex.
void sfTrackChar(int addr, char c) {
  if (xSemaphoreTake(sfMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
    sfTrackCharLocked(addr, c);
    xSemaphoreGive(sfMutex);
  }
}

// Send one flap character. `c` is a single Windows-1252 byte: ASCII 0x20-0x7E, or
// a high byte (euro/accents/smart punctuation) -- see charset.h. ASCII letters are
// normalised to uppercase (to match the default reel order); high bytes are sent
// verbatim so accented case is preserved. The seven colour flaps are the EXCEPTION:
// the protocol conveys them as the lowercase letters r/o/y/g/b/p/w, so those pass
// through verbatim -- uppercasing them would turn a colour request into a letter.
// Bytes that aren't a valid flap glyph (controls, undefined slots, the 0x00/0xFF
// firmware sentinels) are dropped.
// Resolve a requested byte to the one that actually goes on the wire, or 0 if it is not a
// displayable glyph. The rules live in flapsym.h (flapResolveFor), because the native tests
// compile them too; this is the REEL-INDEPENDENT entry point -- what a module whose flap set the
// gateway does not know gets. It folds lowercase to uppercase except the colour codes, and sends
// '"' as 'q', the byte the classic char map borrowed for the double-quote flap.
//
// Prefer sfResolveFor(id, b) wherever the module is known: a symbol flap and a reel that prints
// '"' itself can only be resolved against that module's own reel.
uint8_t sfResolveFlapByte(uint8_t b) {
  return flapResolveFor(b, NULL);                            // NULL reel = "not known"
}

// One module's reel, copied out under the lock. False (and an empty `out`) when the gateway has
// no reel for it: a v31+ module that has not answered yet, or an id with no module behind it.
bool sfReelOf(int id, char* out) {
  out[0] = 0;
  if (id < 0) return false;
  bool known = false;
  if (sfMutex && xSemaphoreTake(sfMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
    SFModule* m = sfFindById((uint8_t)id);
    if (m) known = (sfFlapSetOf(*m, out) != FLAPSET_UNKNOWN);
    xSemaphoreGive(sfMutex);
  }
  if (!known) out[0] = 0;
  return known;
}

uint8_t sfResolveFor(int id, uint8_t b) {
  char reel[SF_MAX_FLAPS + 1];
  sfReelOf(id, reel);                                        // empty when unknown: the fallback
  return flapResolveFor(b, reel);
}

void sfSendCharRaw(int addr, uint8_t b) {
  if (!b || !isFlapByte(b)) return;                          // never put a control byte on the bus
  char buf[24];
  if (addr < 0) snprintf(buf, sizeof(buf), "m*-%c\n", b);
  else          snprintf(buf, sizeof(buf), "m%d-%c\n", addr, b);
  rs485SendStr(buf);
  // Display tracking is handled centrally in rs485Send via sfTrackFromFrame,
  // so every path (including raw frame sends) is covered uniformly.
}

void sfSendChar(int addr, char c) {
  uint8_t in = (uint8_t)c;
  if (addr >= 0) { sfSendCharRaw(addr, sfResolveFor(addr, in)); return; }

  // A BROADCAST of something that resolves per module cannot simply go out as one frame: a
  // heart is a 'h' on the reels that carry one and a '*' or a blank on the rest, and one frame
  // can only say one of those. So resolve it for every provisioned module first; one frame only
  // when every reel is known and they all agree, and otherwise a frame each. Everything that
  // does NOT depend on the reel (which is almost everything) still broadcasts as before.
  static uint8_t ids[MAX_MODULES], outB[MAX_MODULES];        // static: not on the caller's stack
  int    n = 0;
  bool   allKnown = true, allSame = true;
  uint8_t firstB = 0;
  if (sfMutex && xSemaphoreTake(sfMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
    char reel[SF_MAX_FLAPS + 1];
    for (int i = 0; i < sfModuleCount && n < MAX_MODULES; i++) {
      SFModule& m = sfModules[i];
      if (!m.provisioned) continue;
      bool known = (sfFlapSetOf(m, reel) != FLAPSET_UNKNOWN);
      if (!known) { allKnown = false; reel[0] = 0; }
      ids[n]  = m.id;
      outB[n] = flapResolveFor(in, reel);
      if (n == 0) firstB = outB[0];
      else if (outB[n] != firstB) allSame = false;
      n++;
    }
    xSemaphoreGive(sfMutex);
  }
  // Nothing provisioned, or one answer for the whole wall: the single frame it has always been.
  if (n == 0)                 { sfSendCharRaw(-1, flapResolveFor(in, NULL)); return; }
  // (Not "only when every reel is known". A module whose reel is unknown resolves to the
  // reel-independent byte, so if everybody agrees a single frame says exactly what N frames
  // would -- and it also reaches a module the registry has not met. Requiring every reel to be
  // known meant ONE module that never reported its set turned every broadcast character into
  // a frame per module, for good.)
  (void)allKnown;
  if (allSame)                { sfSendCharRaw(-1, firstB);                   return; }
  for (int i = 0; i < n; i++) sfSendCharRaw(ids[i], outB[i]);
}

// Display by flap index.  addr=-1 = broadcast.
void sfSendIndex(int addr, int idx) {
  char buf[24];
  if (addr < 0)
    snprintf(buf, sizeof(buf), "m*+%d\n", idx);
  else
    snprintf(buf, sizeof(buf), "m%d+%d\n", addr, idx);
  rs485SendStr(buf);
  // Display tracking handled centrally in rs485Send via sfTrackFromFrame.
}

void sfHomeOffset(int addr, int steps) {
  char buf[32];
  if (addr < 0) snprintf(buf, sizeof(buf), "m*o%d\n", steps);
  else           snprintf(buf, sizeof(buf), "m%do%d\n", addr, steps);
  rs485SendStr(buf);
}
void sfSetTotalSteps(int addr, int steps) {
  char buf[32];
  if (addr < 0) snprintf(buf, sizeof(buf), "m*t%d\n", steps);
  else           snprintf(buf, sizeof(buf), "m%dt%d\n", addr, steps);
  rs485SendStr(buf);
}
void sfNudge(int addr, int steps) {
  char buf[32];
  if (addr < 0) snprintf(buf, sizeof(buf), "m*s%d\n", steps);
  else           snprintf(buf, sizeof(buf), "m%ds%d\n", addr, steps);
  rs485SendStr(buf);
}
void sfGoto(int addr, int step) {
  char buf[32];
  if (addr < 0) snprintf(buf, sizeof(buf), "m*g%d\n", step);
  else           snprintf(buf, sizeof(buf), "m%dg%d\n", addr, step);
  rs485SendStr(buf);
}
/* A write nobody reads back is the frame most worth checksumming: a corrupted display command
   is overwritten a second later, a corrupted calibration value stays wrong until someone
   notices a flap landing off. */
void sfWritePos(int addr, int idx, int pos) {
  char buf[32];
  if (addr < 0) { snprintf(buf, sizeof(buf), "m*w%d:%d\n", idx, pos); rs485SendStr(buf); return; }
  snprintf(buf, sizeof(buf), "m%dw%d:%d\n", addr, idx, pos);
  sfSendToModule(addr, buf);
}
void sfAutoHome(int addr, int enable) {
  char buf[24];
  if (addr < 0) snprintf(buf, sizeof(buf), "m*a%d\n", enable ? 1 : 0);
  else           snprintf(buf, sizeof(buf), "m%da%d\n", addr, enable ? 1 : 0);
  rs485SendStr(buf);
}
void sfErase(int addr) {
  char buf[16];
  if (addr < 0) snprintf(buf, sizeof(buf), "m*e\n");
  else           snprintf(buf, sizeof(buf), "m%de\n", addr);
  rs485SendStr(buf);
}
void sfFactoryReset(int addr) {
  char buf[16];
  if (addr < 0) snprintf(buf, sizeof(buf), "m*F\n");
  else           snprintf(buf, sizeof(buf), "m%dF\n", addr);
  rs485SendStr(buf);
}
// Configure the runtime flap set ('N' command, firmware v31+).
//   m<id>N<count>:<chars>   (direct)        m*N<count>:<chars>   (broadcast)
// Both parts are optional and independent: a count<1 omits the count digits, and
// an empty/NULL chars omits the ":<chars>" tail, so the firmware leaves that side
// unchanged. The char set is sent verbatim (it may contain ':') -- the caller is
// responsible for stripping CR/LF, which would otherwise terminate the frame.
// No reply: the module applies 'N' silently (read it back via 'A').
void sfSetFlapConfig(int addr, int count, const char* chars) {
  bool hasCount = (count >= 1 && count <= SF_MAX_FLAPS);
  bool hasChars = (chars && chars[0]);
  if (!hasCount && !hasChars) return;            // nothing to set
  char buf[16 + SF_MAX_FLAPS + 1];               // "m255N64:" + up to 64 chars + '\n'
  int n = (addr < 0) ? snprintf(buf, sizeof(buf), "m*N")
                     : snprintf(buf, sizeof(buf), "m%dN", addr);
  if (hasCount) n += snprintf(buf + n, sizeof(buf) - n, "%d", count);
  if (hasChars) n += snprintf(buf + n, sizeof(buf) - n, ":%s", chars);
  snprintf(buf + n, sizeof(buf) - n, "\n");
  rs485SendStr(buf);
  sfInvalidateFlapSet(addr);     // 'N' silently changes the reel: what we cached is now a lie
}

// The cached flap set of `addr` (-1 = the whole wall) is stale: drop it and let the background
// fill re-read it. Called whenever something changes a reel out from under the cache -- which
// is only ever an 'N'. The module does not acknowledge an 'N', so there is nothing to wait for;
// forgetting is the only honest thing to do, and the fill will have the truth back within a few
// seconds. NEVER call with sfMutex held (it takes it).
void sfInvalidateFlapSet(int addr) {
  if (!sfModules || !sfMutex) return;
  if (xSemaphoreTake(sfMutex, pdMS_TO_TICKS(50)) != pdTRUE) return;
  unsigned long due = millis() + FLAPSET_QUERY_MS;
  for (int i = 0; i < sfModuleCount; i++) {
    SFModule& m = sfModules[i];
    if (addr >= 0 && m.id != (uint8_t)addr) continue;
    m.flapCount    = -99;
    m.flapChars[0] = 0;
    m.flapTries    = 0;
    m.flapDueMs    = due;
    sfModulesDirty = true;
  }
  xSemaphoreGive(sfMutex);
}

// Configure the flap set by serial number (mXN<sn>:<count>:<chars>). The two
// colons are always emitted so the firmware's field parser (sn / count / chars)
// stays aligned; an omitted count leaves that field empty (unchanged), and an
// omitted char set leaves the trailing field empty (unchanged).
void sfSetFlapConfigBySN(const char* sn, int count, const char* chars) {
  // Bound the serial BEFORE it touches the buffer. snprintf() returns the length it WANTED to
  // write, so the "n += snprintf(buf + n, sizeof(buf) - n, ...)" idiom below is only safe while
  // n stays inside buf: once a caller-supplied sn pushes n past sizeof(buf), buf + n points off
  // the end and sizeof(buf) - n underflows to a huge size_t, and the next snprintf writes out of
  // bounds on the stack. sn arrives unvalidated from POST /api/flap/flapconfig and the MQTT
  // flapconfig topic, so this is a remotely reachable overflow. A real serial is <=20 alnum
  // chars (sfValidSN); anything longer or malformed matches no module anyway, so drop it.
  if (!sfValidSN(sn)) return;
  bool hasCount = (count >= 1 && count <= SF_MAX_FLAPS);
  bool hasChars = (chars && chars[0]);
  if (!hasCount && !hasChars) return;
  char buf[32 + SF_MAX_FLAPS + 1];
  int n = snprintf(buf, sizeof(buf), "mXN%s:", sn);
  if (hasCount) n += snprintf(buf + n, sizeof(buf) - n, "%d", count);
  n += snprintf(buf + n, sizeof(buf) - n, ":");
  if (hasChars) n += snprintf(buf + n, sizeof(buf) - n, "%s", chars);
  snprintf(buf + n, sizeof(buf) - n, "\n");
  rs485SendStr(buf);
  // Same invalidation as the by-id form, but the id is not in hand: resolve it through the
  // serial the registry already keys on.
  if (sfModules && sfMutex && xSemaphoreTake(sfMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
    SFModule* m = sfFindBySN(sn);
    int id = m ? (int)m->id : -1;
    xSemaphoreGive(sfMutex);
    if (id >= 0) sfInvalidateFlapSet(id);
  }
}

// Provisioning variants (address mX by serial number)
void sfDumpBySN(const char* sn) {
  char buf[64];
  snprintf(buf, sizeof(buf), "mXD%s\n", sn);
  rs485SendStr(buf);
}
void sfFactoryResetBySN(const char* sn) {
  char buf[64];
  snprintf(buf, sizeof(buf), "mXF%s\n", sn);
  rs485SendStr(buf);
}
static void sfRestoreBySN(const char* payload) {
  // payload is the full mXW... command string (caller builds it)
  rs485SendStr(payload);
}

bool sfIsValidSN(const char* sn) { return sfValidSN(sn); }

/* ---- Bus probe (v3.14) -------------------------------------------------------------
   Walks a module through four replies of increasing size and records which come back and
   how big they were. See the contract on ProbeState in modules.h.

   Its own task, like the restore: the steps add up to several seconds of waiting, and
   taskWeb must never block that long (the HTTP server serves one connection at a time).
   The browser polls GET /api/flap/probe/status. */
static TaskHandle_t hTaskProbe = NULL;

static void taskProbe(void* pv) {
  const int id = gProbe.id;
  char fw[8] = ""; char sn[21] = "";
  { if (sfMutex) xSemaphoreTake(sfMutex, portMAX_DELAY);
    SFModule* m = sfFindById((uint8_t)id);
    if (m) { strlcpy(fw, m->fwVersion, sizeof(fw)); strlcpy(sn, m->serialNum, sizeof(sn)); }
    if (sfMutex) xSemaphoreGive(sfMutex); }
  const char* v = (fw[0] == 'v' || fw[0] == 'V') ? fw + 1 : fw;
  const int fwNum = atoi(v);

  for (int r = 0; r < gProbe.rounds; r++) {
    for (int k = 0; k < PROBE_STEPS; k++) {
      char cmd = gProbe.s[k].cmd;
      // Skip what this firmware cannot answer, rather than recording a false failure.
      if (cmd == 'Q' && fwNum && fwNum < 26) { gProbe.step = r * PROBE_STEPS + k + 1; continue; }
      if (cmd == 'A' && fwNum && fwNum < 25) { gProbe.step = r * PROBE_STEPS + k + 1; continue; }
      rxLastLen = 0;
      bool ok = false;
      char frame[48];
      if (cmd == 'v') {
        ok = sfSendVersionAndWait(id, 700, NULL, 0, NULL, 0, NULL);
      } else if (cmd == 'Q') {
        ok = sfSendAndCaptureQ(id, 900);
      } else {
        static char out[TX_MAX_BYTES];
        if (cmd == 'A') snprintf(frame, sizeof(frame), "m%dA\n", id);
        else            snprintf(frame, sizeof(frame), "m%dd\n", id);
        ok = sfSendAndCaptureDump(id, frame, 1400, out, sizeof(out));
      }
      gProbe.s[k].tries = gProbe.s[k].tries + 1;
      if (ok) {
        gProbe.s[k].ok = gProbe.s[k].ok + 1;
        int len = (int)rxLastLen;
        if (len > gProbe.s[k].bytes) gProbe.s[k].bytes = len;
      }
      gProbe.step = r * PROBE_STEPS + k + 1;
      vTaskDelay(pdMS_TO_TICKS(120));                 // let the bus settle between asks
    }
  }
  gProbe.dropsDuring = rxDropped - gProbe.dropsBefore;
  gProbe.elapsedMs   = millis() - gProbe.startedMs;
  busRelease("probe");
  gProbe.active      = false;
  gProbe.done        = true;
  printf("[PROBE] module %d: v %d/%d, Q %d/%d, d %d/%d (%dB), A %d/%d (%dB), %lu dropped frames\n",
         id, gProbe.s[0].ok, gProbe.s[0].tries, gProbe.s[1].ok, gProbe.s[1].tries,
         gProbe.s[2].ok, gProbe.s[2].tries, gProbe.s[2].bytes,
         gProbe.s[3].ok, gProbe.s[3].tries, gProbe.s[3].bytes,
         (unsigned long)gProbe.dropsDuring);
  hTaskProbe = NULL;
  vTaskDelete(NULL);
}

/* ---- Bus soak test (v3.15) ----------------------------------------------------------
   See SoakState in modules.h. Its own task, like the probe; the browser polls
   GET /api/flap/soak/status. The per-module table lives in PSRAM: 255 rows x 26 B. */
static TaskHandle_t hTaskSoak = NULL;

/* Sleep, but notice a cancel. Every wait inside the soak goes through this: the longest one
   is a broadcast reply window, which on a wide wall is half a minute (one 700 ms slot per
   module for a combined dump). Sleeping it in one call is what made "cancel" mean "cancel,
   eventually" -- the bus stayed held until the window ran out. Returns false if the run was
   cancelled while waiting. */
static bool soakWait(unsigned long ms) {
  const unsigned long end = millis() + ms;
  while ((long)(millis() - end) < 0) {
    if (gSoak.cancel) return false;
    unsigned long left = end - millis();
    vTaskDelay(pdMS_TO_TICKS(left > 50 ? 50 : left));
  }
  return !gSoak.cancel;
}

/* Broadcast roll call: replies per id while a window is open (taskRS485 writes, taskSoak
   reads; a byte each way, no lock needed). */
static volatile bool gSoakBcArmed = false;
static volatile char gSoakBcCmd   = 0;
static uint8_t gSoakBcSeen[256];
static uint8_t gSoakBcBad[256];
void sfSoakNoteReply(uint8_t id, char cmd, bool whole) {
  if (!gSoakBcArmed || gSoakBcCmd != cmd) return;
  if (gSoakBcSeen[id] < 255) gSoakBcSeen[id]++;
  if (!whole && gSoakBcBad[id] < 255) gSoakBcBad[id]++;
}

// "ho:ts:idx=pos,..." as sfSendAndCaptureDump returns it. Also picks the FIRST calibrated
// map entry (idx = -1 when the map is empty): the only kind of entry a write test can put
// back, since a single entry cannot be un-calibrated.
static bool soakParseDump(const char* d, int* ho, int* ts, int* idx, int* pos) {
  char* end;
  long h = strtol(d, &end, 10); if (end == d || *end != ':') return false;
  const char* q = end + 1;
  long t = strtol(q, &end, 10); if (end == q || *end != ':') return false;
  *ho = (int)h; *ts = (int)t; *idx = -1; *pos = 0;
  const char* mp = end + 1;
  if (isdigit((unsigned char)*mp)) {
    long i = strtol(mp, &end, 10);
    if (*end == '=') {
      long p = strtol(end + 1, &end, 10);
      if (i >= 0 && i < SF_MAX_FLAPS && p > 0 && p < 65000) { *idx = (int)i; *pos = (int)p; }
    }
  }
  return true;
}
static bool soakMapLookup(const char* d, int idx, int* pos) {
  const char* p = strchr(d, ':'); if (!p) return false;
  p = strchr(p + 1, ':');         if (!p) return false;
  p++;
  while (*p) {
    char* end; long i = strtol(p, &end, 10);
    if (end == p || *end != '=') return false;
    long v = strtol(end + 1, &end, 10);
    if (i == idx) { *pos = (int)v; return true; }
    if (*end != ',') return false;
    p = end + 1;
  }
  return false;
}
static bool soakDump(int id, const char* sn, int fwNum, char* out, size_t outLen) {
  char frame[48], alt[48] = "";
  snprintf(frame, sizeof(frame), "m%dd\n", id);                       // 6 bytes, not 24
  if (sn[0] && fwNum >= 15) snprintf(alt, sizeof(alt), "mXD%s\n", sn);  // only if that is ignored
  return sfReadDump(id, frame, 1400, out, outLen, NULL, &gSoak.cancel, alt[0] ? alt : NULL);
}
// Send a write, read the dump back, compare. 1 = the value is there; 0 = read back, but
// different; -1 = the read-back got no reply.
static int soakWriteVerify(int id, const char* sn, int fwNum, const char* frame,
                           int which, int idx, int want, char* out, size_t outLen) {
  rs485SendStr(frame);
  vTaskDelay(pdMS_TO_TICKS(120));
  if (!soakDump(id, sn, fwNum, out, outLen)) return -1;
  int ho, ts, i0, p0;
  if (!soakParseDump(out, &ho, &ts, &i0, &p0)) return 0;
  if (which == 0) return ho == want ? 1 : 0;
  int p; if (!soakMapLookup(out, idx, &p)) return 0;
  return p == want ? 1 : 0;
}
// The write leg for one module. Never writes blind: a module that does not answer the
// baseline dump is scored as a miss and left alone. Each value is nudged by one half-step
// (downwards when it can be, so it stays inside the reel), read back, written back to the
// original, read back again -- up to four tries for the restore. A value that cannot be
// confirmed put back is flagged on the row; the flag is sticky, and the original values
// the leg first saw are kept so the module can be put right by hand.
static bool soakWriteRoundTrip(SoakRow& r, const char* sn, int fwNum, char* out, size_t outLen) {
  int ho, ts, idx, pos;
  if (!soakDump(r.id, sn, fwNum, out, outLen)) return false;
  if (!soakParseDump(out, &ho, &ts, &idx, &pos)) return false;
  if (!r.origHo && !r.altered) { r.origHo = (uint16_t)ho; r.origIdx = (int8_t)idx; r.origPos = (uint16_t)pos; }
  gSoak.writes = gSoak.writes + 1;
  bool ok = true;
  char frame[48];
  for (int L = 0; L < 2; L++) {
    if (L == 1 && idx < 0) break;
    // A cancel stops the NEXT value being touched. The one in hand always runs to its
    // put-back below -- leaving a module changed because somebody pressed cancel would be
    // the worst outcome of the two.
    if (L == 1 && gSoak.cancel) break;
    const int orig = L ? pos : ho;
    const int alt  = orig > 1 ? orig - 1 : orig + 1;
    const uint8_t bit = L ? 2 : 1;
    if (L) snprintf(frame, sizeof(frame), "m%dw%d:%d\n", r.id, idx, alt);
    else   snprintf(frame, sizeof(frame), "m%do%d\n", r.id, alt);
    if (soakWriteVerify(r.id, sn, fwNum, frame, L, idx, alt, out, outLen) != 1) { ok = false; r.wWhy |= 1; }
    if (L) snprintf(frame, sizeof(frame), "m%dw%d:%d\n", r.id, idx, orig);
    else   snprintf(frame, sizeof(frame), "m%do%d\n", r.id, orig);
    bool back = false;
    for (int t = 0; t < 4 && !back; t++)
      back = soakWriteVerify(r.id, sn, fwNum, frame, L, idx, orig, out, outLen) == 1;
    if (!back) {
      ok = false;
      r.wWhy |= 2;
      r.altered |= bit;
      gSoak.restoreFail = gSoak.restoreFail + 1;
      printf("[SOAK] module %d: %s %d could NOT be confirmed put back (last dump: %.40s)\n",
             r.id, L ? "map entry" : "home offset", orig, out);
    }
  }
  return ok;
}
// One broadcast window: send m*<cmd><lo>-<hi>, wait for every slot, then score each row.
/* One broadcast window, in CHUNKS of ids rather than the whole wall at once.
   A module answers a broadcast in its own timed slot, so a 64-module wall means a 45-second
   window for combined dumps, during which any slot that drifts lands on its neighbour: that
   is what shows up as "replies collide" and as frames discarded at the receive ceiling with
   no terminator. Asking sixteen at a time keeps each window short, confines a collision to
   the group it happened in, and lets a cancel out quickly. The ranged form is in the
   protocol already (m*A<lo>-<hi>); this just uses it the way a wide wall needs. */
#define SOAK_BCAST_CHUNK 16

static void soakBroadcastWindow(char cmd, int k, int lo, int hi) {
  memset(gSoakBcSeen, 0, sizeof(gSoakBcSeen));
  memset(gSoakBcBad, 0, sizeof(gSoakBcBad));
  gSoakBcCmd = cmd; gSoakBcArmed = true;
  char frame[24];
  snprintf(frame, sizeof(frame), "m*%c%d-%d\n", cmd, lo, hi);
  rs485SendStr(frame);
  /* How long to hold the window open.
     A module answers at lead-in + (id - lo) x slot by ITS OWN clock, and that clock runs slow
     while bytes are on the bus: the bit-banged serial masks interrupts for most of each byte
     time, so ticks are lost and later slots land later than nominal -- about 15% of the reply
     traffic ahead of them, per the module firmware's own analysis. A window sized to the
     nominal slots therefore closes while the last modules are still waiting their turn, and
     the NEXT broadcast cancels a reply that has not gone out yet. That is the likeliest
     explanation for a wide wall reporting modules that go missing only in broadcasts: at 64
     ids the nominal window is 46 s and the last reply lands past 50 s.
     So: allow for the drift, and finish early the moment every id has answered, which is the
     common case and keeps a healthy batch short. */
  // Both shrink with the bus rate (v37): the slots by the module's own formula, the frame by
  // arithmetic. At 9600 these are the 700/100 ms slots and the 700/40 ms frames they always were.
  const unsigned long slot = busSlotMs(cmd);                          // the module's reply slots
  const unsigned long replyMs = busWireMs(cmd == 'A' ? 670 : 38);     // the frame itself on the wire
  const int span = hi - lo + 1;
  const unsigned long waitMs = 30 + (unsigned long)(span * slot * 6 / 5)   // +20% for the drift
                               + replyMs + (cmd == 'A' ? 1500 : 600);
  const unsigned long deadline = millis() + waitMs;
  bool allIn = false;
  while ((long)(millis() - deadline) < 0) {
    if (gSoak.cancel) break;
    vTaskDelay(pdMS_TO_TICKS(50));
    allIn = true;                       // every id we expect to hear from, heard from
    for (int i = 0; i < gSoak.modules && allIn; i++) {
      const uint8_t id = gSoak.rows[i].id;
      if (id < lo || id > hi) continue;
      if (!gSoakBcSeen[id]) allIn = false;
    }
    if (allIn) { vTaskDelay(pdMS_TO_TICKS(60)); break; }   // a breath for a straggler/duplicate
  }
  if (gSoak.cancel) {
    // Cancelled mid-window: modules are still answering into their slots, so give the line a
    // moment to go quiet before anyone else may transmit, then drop this window's scores --
    // they are incomplete by definition.
    vTaskDelay(pdMS_TO_TICKS(400));
    gSoakBcArmed = false;
    return;
  }
  traceNote("# broadcast %c %d-%d: %s", cmd, lo, hi, allIn ? "all answered" : "window expired");
  gSoakBcArmed = false;
  static bool inTable[256];
  memset(inTable, 0, sizeof(inTable));
  for (int i = 0; i < gSoak.modules; i++) {
    SoakRow& r = gSoak.rows[i];
    inTable[r.id] = true;
    if (r.id < lo || r.id > hi) continue;         // not asked in this window
    if (cmd == 'A') {                       // pre-v25 firmware cannot answer: not a failure
      char fw[8] = "";
      if (sfMutex) xSemaphoreTake(sfMutex, portMAX_DELAY);
      SFModule* m = sfFindById(r.id);
      if (m) strlcpy(fw, m->fwVersion, sizeof(fw));
      if (sfMutex) xSemaphoreGive(sfMutex);
      const int fwNum = atoi((fw[0] == 'v' || fw[0] == 'V') ? fw + 1 : fw);
      if (fwNum && fwNum < 25) continue;
    }
    if (r.tries[k] < 255) r.tries[k]++;
    gSoak.queries = gSoak.queries + 1;
    const uint8_t seen = gSoakBcSeen[r.id], bad = gSoakBcBad[r.id];
    if (bad && r.mangled < 255 - bad) r.mangled += bad;
    if (seen > 1) { if (r.dup < 255) r.dup++; gSoak.dups = gSoak.dups + (seen - 1); }
    if (seen >= 1 && bad == 0 && seen == 1) {
      if (r.ok[k] < 255) r.ok[k]++;
      r.streak = 0;
    } else {
      gSoak.failures = gSoak.failures + 1;
      if (r.streak < 255) r.streak++;
      if (r.streak > r.worstStreak) r.worstStreak = r.streak;
    }
  }
  for (int id = 0; id < 255; id++)
    if (!inTable[id] && gSoakBcSeen[id]) gSoak.stray = gSoak.stray + gSoakBcSeen[id];
}

static void soakBroadcast(char cmd, int k) {
  for (int lo = gSoak.idLo; lo <= gSoak.idHi && !gSoak.cancel; lo += SOAK_BCAST_CHUNK) {
    int hi = lo + SOAK_BCAST_CHUNK - 1;
    if (hi > gSoak.idHi) hi = gSoak.idHi;
    soakBroadcastWindow(cmd, k, lo, hi);
    busHold("soak", BUS_BUSY, 180000UL);           // a wide wall takes several windows
    if (!soakWait(BUS_GAP_LONG_MS)) return;        // let every receiver resync between windows
  }
}

static void taskSoak(void* pv) {
  // 0. The safety net, before anything is written: every module's calibration to flash.
  //    A module that will not answer here is simply not covered -- it is still soaked, and
  //    the write leg keeps its own before-values in the row either way.
  busHold("soak", BUS_BUSY, 180000UL);
  traceBegin("soak test");
  gSoak.snapRunning = true;
  gSoak.snapErr[0]  = 0;
  gSoak.snapOkFlag  = restoreWriteSnapshot(SOAK_SNAPSHOT_FILE, &gSoak.snapDone, &gSoak.snapTotal,
                                           &gSoak.snapOk, gSoak.snapErr, sizeof(gSoak.snapErr),
                                           &gSoak.cancel);
  gSoak.snapRunning = false;
  if (!gSoak.snapOkFlag)
    printf("[SOAK] no safety snapshot (%s) -- writes will still record each module's "
           "before-values, but there is nothing to roll back to\n", gSoak.snapErr);

  // Per-pass order. The quick single-module sizes come first so even a short run covers
  // them; the write leg closes the cycle. Index k into SoakRow.tries/ok: v Q d A W V B.
  static const struct { char cmd; int k; } kPass[SOAK_STEPS] =
    { {'V', 5}, {'v', 0}, {'Q', 1}, {'d', 2}, {'A', 3}, {'B', 6}, {'W', 4} };
  static char out[TX_MAX_BYTES];
  for (int pass = 0; !gSoak.cancel && (long)(millis() - gSoak.deadlineMs) < 0; pass++) {
    const char cmd = kPass[pass % SOAK_STEPS].cmd;
    const int  k   = kPass[pass % SOAK_STEPS].k;
    traceNote("# pass %d: %c", pass + 1, cmd);
    busHold("soak", BUS_BUSY, 180000UL);
    if (cmd == 'V' || cmd == 'B') {
      soakBroadcast(cmd == 'V' ? 'v' : 'A', k);
      gSoak.passes = pass + 1;
      soakWait(cmd == 'B' ? BUS_GAP_LONG_MS : BUS_GAP_SHORT_MS);
      continue;
    }
    for (int i = 0; i < gSoak.modules && !gSoak.cancel; i++) {
      if ((long)(millis() - gSoak.deadlineMs) >= 0) break;
      busHold("soak", BUS_BUSY, 180000UL);              // renewed per module: a write pass over a big wall is long
      SoakRow& r = gSoak.rows[i];
      char fw[8] = ""; char sn[21] = "";
      if (sfMutex) xSemaphoreTake(sfMutex, portMAX_DELAY);
      SFModule* m = sfFindById(r.id);
      if (m) { strlcpy(fw, m->fwVersion, sizeof(fw)); strlcpy(sn, m->serialNum, sizeof(sn)); }
      if (sfMutex) xSemaphoreGive(sfMutex);
      const char* v = (fw[0] == 'v' || fw[0] == 'V') ? fw + 1 : fw;
      const int fwNum = atoi(v);
      if (cmd == 'Q' && fwNum && fwNum < 26) continue;   // cannot answer: not a failure
      if (cmd == 'A' && fwNum && fwNum < 25) continue;
      rxLastLen = 0;
      r.fw = (uint8_t)(fwNum > 255 ? 255 : fwNum);
      const unsigned long dropsAtStart = rxDropped;
      bool ok;
      char frame[48];
      if (cmd == 'W')      ok = soakWriteRoundTrip(r, sn, fwNum, out, sizeof(out));
      else if (cmd == 'v') ok = sfSendVersionAndWait(r.id, 700, NULL, 0, NULL, 0, NULL);
      else if (cmd == 'Q') ok = sfSendAndCaptureQ(r.id, 900);
      else {
        char alt[48] = "";
        if (cmd == 'A') {
          snprintf(frame, sizeof(frame), "m%dA\n", r.id);
          if (sn[0]) snprintf(alt, sizeof(alt), "mXA%s\n", sn);
        } else {
          snprintf(frame, sizeof(frame), "m%dd\n", r.id);
          if (sn[0] && fwNum >= 15) snprintf(alt, sizeof(alt), "mXD%s\n", sn);
        }
        bool late = false;
        ok = sfReadDump(r.id, frame, 1400, out, sizeof(out), &late, &gSoak.cancel,
                        alt[0] ? alt : NULL);
        if (late && r.late < 255) r.late++;
        (void)0;   // the miss is logged inside sfReadDump, for every caller
      }
      if (r.tries[k] < 255) r.tries[k]++;
      gSoak.queries = gSoak.queries + 1;
      {   // what the gateway threw away while this module had the bus: the difference between
          // "it said nothing" and "it answered and the frame did not survive the trip"
        unsigned long d = rxDropped - dropsAtStart;
        if (d && r.drops < 65000) r.drops += (uint16_t)d;
      }
      if (ok) {
        if (r.ok[k] < 255) r.ok[k]++;
        if (cmd != 'W' && (int)rxLastLen > r.maxLen) r.maxLen = (uint16_t)rxLastLen;
        r.streak = 0;
      } else {
        gSoak.failures = gSoak.failures + 1;
        if (r.streak < 255) r.streak++;
        if (r.streak > r.worstStreak) r.worstStreak = r.streak;
      }
      // A module that lost bytes while a neighbour answered drops everything until it sees a
      // terminator or its parser idles out at 200 ms, so a long reply gets the longer gap.
      soakWait((cmd == 'd' || cmd == 'A' || cmd == 'W') ? BUS_GAP_LONG_MS : BUS_GAP_SHORT_MS);
    }
    gSoak.passes = pass + 1;
  }
  gSoak.dropsDuring   = rxDropped - gSoak.dropsBefore;
  gSoak.rejectsDuring = sfParseRejects - gSoak.rejectsBefore;
  gSoak.elapsedMs     = millis() - gSoak.startedMs;
  busRelease("soak");
  {   // the bus is free again, so the flash write cannot perturb anything it measured
    char sum[160];
    snprintf(sum, sizeof(sum),
             "%s after %lus: %d passes, %d queries, %d failures, %d writes, %lu dropped, %lu rejected",
             gSoak.cancel ? "cancelled" : "finished", gSoak.elapsedMs / 1000UL,
             (int)gSoak.passes, (int)gSoak.queries, (int)gSoak.failures, (int)gSoak.writes,
             (unsigned long)gSoak.dropsDuring, (unsigned long)gSoak.rejectsDuring);
    traceEnd(sum);
  }
  gSoak.active = false;
  gSoak.done   = true;
  printf("[SOAK] %s after %lus: %d passes, %d queries, %d failures, %d writes (%d not put back), "
         "%d duplicate and %d stray broadcast replies, %lu dropped, %lu rejected\n",
         gSoak.cancel ? "cancelled" : "finished", gSoak.elapsedMs / 1000UL,
         (int)gSoak.passes, (int)gSoak.queries, (int)gSoak.failures, (int)gSoak.writes,
         (int)gSoak.restoreFail, (int)gSoak.dups, (int)gSoak.stray,
         (unsigned long)gSoak.dropsDuring, (unsigned long)gSoak.rejectsDuring);
  hTaskSoak = NULL;
  vTaskDelete(NULL);
}

bool sfSoakStart(int minutes) {
  if (gSoak.active || hTaskSoak || gProbe.active || gDiag.jobActive || gCalib.jobActive) return false;
  if (minutes < 1) minutes = 1;
  if (minutes > 60) minutes = 60;
  if (!gSoak.rows) gSoak.rows = (SoakRow*)psramAlloc("soak table", sizeof(SoakRow) * MAX_MODULES);
  if (!gSoak.rows) return false;
  memset(gSoak.rows, 0, sizeof(SoakRow) * MAX_MODULES);
  int n = 0, lo = 255, hi = 0;
  if (sfMutex) xSemaphoreTake(sfMutex, portMAX_DELAY);
  for (int i = 0; i < sfModuleCount && n < MAX_MODULES; i++)
    if (sfModules[i].provisioned && sfModules[i].id != 255) {
      const uint8_t id = sfModules[i].id;
      gSoak.rows[n].id = id; gSoak.rows[n].origIdx = -1; n++;
      if (id < lo) lo = id;
      if (id > hi) hi = id;
    }
  if (sfMutex) xSemaphoreGive(sfMutex);
  if (!n) return false;
  gSoak.idLo = lo; gSoak.idHi = hi;
  gSoak.writes = 0; gSoak.restoreFail = 0; gSoak.dups = 0; gSoak.stray = 0;
  gSoak.modules = n; gSoak.passes = 0; gSoak.queries = 0; gSoak.failures = 0;
  gSoak.startedMs = millis(); gSoak.deadlineMs = millis() + (unsigned long)minutes * 60000UL;
  gSoak.elapsedMs = 0; gSoak.dropsBefore = rxDropped; gSoak.rejectsBefore = sfParseRejects;
  gSoak.dropsDuring = 0; gSoak.rejectsDuring = 0;
  gSoak.cancel = false; gSoak.done = false; gSoak.active = true;
  gSoak.snapRunning = false; gSoak.snapOkFlag = false;
  gSoak.snapDone = 0; gSoak.snapTotal = 0; gSoak.snapOk = 0; gSoak.snapErr[0] = 0;
  busHold("soak", BUS_BUSY, 180000UL);
  if (xTaskCreatePinnedToCore(taskSoak, "Soak", 6144, NULL, 1, &hTaskSoak, 1) != pdPASS) {
    hTaskSoak = NULL; gSoak.active = false; busRelease("soak"); return false;
  }
  printf("[SOAK] %d module(s) for %d min\n", n, minutes);
  return true;
}
void sfSoakCancel() { if (gSoak.active) gSoak.cancel = true; }
unsigned sfSoakStackFree()  { return hTaskSoak  ? uxTaskGetStackHighWaterMark(hTaskSoak)  : 0; }
unsigned sfProbeStackFree() { return hTaskProbe ? uxTaskGetStackHighWaterMark(hTaskProbe) : 0; }

bool sfProbeStart(int id, int rounds) {
  if (gProbe.active || hTaskProbe || gSoak.active) return false;
  if (rounds < 1) rounds = 1;
  if (rounds > 10) rounds = 10;
  static const char kCmds[PROBE_STEPS] = {'v', 'Q', 'd', 'A'};
  for (int i = 0; i < PROBE_STEPS; i++) {
    gProbe.s[i].cmd = kCmds[i];
    gProbe.s[i].tries = 0; gProbe.s[i].ok = 0; gProbe.s[i].bytes = 0;
  }
  gProbe.id = id; gProbe.rounds = rounds; gProbe.step = 0;
  gProbe.startedMs = millis(); gProbe.elapsedMs = 0;
  gProbe.dropsBefore = rxDropped; gProbe.dropsDuring = 0;
  gProbe.done = false; gProbe.active = true;
  // 6144, like Soak. At 4096 the deepest chain (version query -> rs485Send with its 1.1 KB
  // monitor record -> the MQTT mirror's 1 KB buffer -> snprintf) measured 3.5 KB of frames
  // before interrupt overhead, with a broker connected: no margin at all.
  if (xTaskCreatePinnedToCore(taskProbe, "Probe", 6144, NULL, 1, &hTaskProbe, 1) != pdPASS) {
    hTaskProbe = NULL; gProbe.active = false;
    return false;
  }
  printf("[PROBE] module %d: %d round(s) of v/Q/d/A\n", id, rounds);
  return true;
}

bool sfLookupBySN(const char* sn, uint8_t* idOut, char* fwOut, size_t fwLen) {
  bool found = false;
  if (sfMutex) xSemaphoreTake(sfMutex, portMAX_DELAY);
  SFModule* m = sfFindBySN(sn);
  if (m) {
    found = true;
    if (idOut) *idOut = m->id;
    if (fwOut && fwLen) strlcpy(fwOut, m->fwVersion, fwLen);
  }
  if (sfMutex) xSemaphoreGive(sfMutex);
  return found;
}

// The one place the mXW frame is assembled, shared by POST /api/flap/restorebysn and
// restore-on-boot. The firmware's mXW tail parser matches this layout: a count-only
// tail is ":<count>", a chars-only tail "::<chars>", and both ":<count>:<chars>".
// Every piece checks that the running length stays inside the buffer (snprintf
// returns the length it WOULD have written), so an overflow is reported, not truncated.
size_t sfBuildRestoreFrame(const char* sn, int homeOffset, int totalSteps, const char* map,
                           int flapCount, const char* flapBytes, char* out, size_t outLen) {
  bool hasCount = (flapCount >= 1 && flapCount <= SF_MAX_FLAPS);
  bool hasChars = (flapBytes && flapBytes[0] && strlen(flapBytes) <= SF_MAX_FLAPS);
  char tail[8 + SF_MAX_FLAPS + 2] = "";   // ":<count>:<chars>" worst case
  if (hasCount || hasChars) {
    int t = snprintf(tail, sizeof(tail), ":");
    if (hasCount) t += snprintf(tail + t, sizeof(tail) - t, "%d", flapCount);
    if (hasChars) t += snprintf(tail + t, sizeof(tail) - t, ":%s", flapBytes);
    if (t < 0 || (size_t)t >= sizeof(tail)) return 0;
  }
  int n = snprintf(out, outLen, "mXW%s:%d:%d:%s%s\n", sn, homeOffset, totalSteps, map ? map : "", tail);
  if (n < 0 || (size_t)n >= outLen) return 0;
  return (size_t)n;
}

// `charSet` is UTF-8 (as received over JSON); it is converted to the single-byte flap
// encoding (Windows-1252) the bus protocol and module firmware use -- so euro signs and
// accented letters each become one flap byte (see charset.h).
//
// A reel may also be printed with the SYMBOL flaps, which have no Windows-1252 byte. Those
// decode to internal codes, and a reel STORES them as their wire letters: that is what the
// module keeps in EEPROM, reports in its 'A' dump and is addressed by. A typed 'h' is still a
// typed 'h' -- only ♥ (or one of its aliases) becomes the heart flap. Length counts FLAPS, and
// a symbol is one of them however many UTF-8 bytes it arrived as.
const char* sfValidateCharSet(const char* charSet, char* out, size_t outLen) {
  char tmp[SF_MAX_FLAPS * 4 + 4];          // hold the transcode before length-check
  bool allMapped = true;
  size_t n = utf8ToFlap(charSet, tmp, sizeof(tmp), &allMapped);
  flapSymToLetters(tmp);                   // symbols are stored as the letters the wire uses
  if (!allMapped)        return "charSet has characters not in Windows-1252";
  if (n == 0)            return "charSet has no displayable characters";
  if (n > SF_MAX_FLAPS)  return "charSet too long (max 64 characters)";
  if (n + 1 > outLen)    return "charSet too long";
  memcpy(out, tmp, n + 1);
  return nullptr;
}

// Home one module or all (addr=-1)
void sfHome(int addr) {
  char buf[16];
  if (addr < 0) snprintf(buf, sizeof(buf), "m*h\n");
  else          snprintf(buf, sizeof(buf), "m%dh\n", addr);
  rs485SendStr(buf);
  // Display tracking handled centrally in rs485Send via sfTrackFromFrame
  // (home -> displayed character becomes unknown).
}

// Calibrate one module or all
void sfCalibrate(int addr) {
  char buf[16];
  if (addr < 0) snprintf(buf, sizeof(buf), "m*c\n");
  else          snprintf(buf, sizeof(buf), "m%dc\n", addr);
  rs485SendStr(buf);
}

// Query firmware version of a DIRECT (single-id, never broadcast) module.
//
// NOTE: the omitted trailing '\n' is NOT a module protocol requirement. The
// module accepts BOTH "m<id>v" and "m<id>v\n" and answers either one -- it acts
// on the 'v' byte itself. We drop the newline to work around a GATEWAY-SIDE
// limitation in our half-duplex bus turnaround, as follows:
//
// A module answers a direct version query SYNCHRONOUSLY, the instant it parses
// the 'v' byte -- with zero assembly delay (unlike a dump, which builds its
// EEPROM string before raising DE, so its reply is naturally late enough to be
// safe). Our problem is on the gateway: the ESP32's hardware-managed DE keeps us
// driving the line until the WHOLE frame has clocked out, and our UART receiver
// is off while we transmit, so we can't release the bus and flip to RX fast
// enough to catch that immediate reply. A trailing '\n' keeps us transmitting
// for one extra byte-time (~1 ms at 9600 baud) AFTER the module has already
// started replying -- the reply's leading bytes land while we're still driving
// the line (and deaf), so they're lost and no [RX] frame is ever assembled. That
// was the long-standing "version query gets no reply, but a dump right after
// works" symptom -- a gateway turnaround race, not a module quirk.
//
// Dropping the newline shortens our transmit window so we've already released
// the bus and are listening by the time the module answers (verified on
// hardware: a newline-less send always replies; the byte-identical "m<id>v\n"
// never did). The BROADCAST "m*v\n" path is separate and keeps its newline: a
// wildcard query collects an optional ID range and the module fires a staggered,
// DEFERRED reply on the '\n' (or a 50 ms idle timeout), so there is no
// turnaround race there. sfQueryVersion is only ever called with a concrete id.
//
// (Belt and suspenders: rs485Send() now normalizes framing for EVERY sender, so
// even a hand-typed "m<id>v\n" from the bus monitor or a REST/MQTT raw send is
// shipped bare. This helper still emits the bare form directly to document intent.)
bool sfModuleChecksums(int id) {
  if (id < 0 || id > 254) return false;
  int fw = 0;
  if (sfMutex) xSemaphoreTake(sfMutex, portMAX_DELAY);
  SFModule* m = sfFindById((uint8_t)id);
  if (m) {
    const char* v = (m->fwVersion[0] == 'v' || m->fwVersion[0] == 'V') ? m->fwVersion + 1 : m->fwVersion;
    fw = atoi(v);
  }
  if (sfMutex) xSemaphoreGive(sfMutex);
  return fw >= MODULE_FW_CHECKSUM;
}

void sfSendToModule(int id, const char* frame) {
  if (sfModuleChecksums(id)) rs485SendChecked(frame);
  else                       rs485SendStr(frame);
}

void sfBusResync() {
  static const uint8_t nl[1] = { '\n' };
  rs485Send(nl, 1, true);          // raw: the normal path drops a frame that is only a terminator
}

bool sfReadDump(int id, const char* frame, unsigned long timeoutMs,
                char* out, size_t outLen, bool* late, volatile bool* abort, const char* alt) {
  if (late) *late = false;
  if (sfSendAndCaptureDump(id, frame, timeoutMs, out, outLen, abort)) return true;
  if (abort && *abort) return false;      // cancelled: do not spend another read winding down
  vTaskDelay(pdMS_TO_TICKS(BUS_RETRY_GAP_MS));
  if (alt) frame = alt;                   // second ask: the unambiguous form, whatever it cost
  if (!sfSendAndCaptureDump(id, frame, timeoutMs, out, outLen, abort)) {
    if (!(abort && *abort)) incidentLog((uint8_t)id, 'M', frame && frame[2] == 'A' ? 'A' : 'd', 0);
    return false;
  }
  if (late) *late = true;
  incidentLog((uint8_t)id, 'L', frame && frame[2] == 'A' ? 'A' : 'd', 0);
  DBG("[SF] module %d answered the dump only on the second ask\n", id);
  return true;
}

void sfQueryVersion(int addr) {
  char buf[16];
  if (sfModuleChecksums(addr)) {              // v33+: checksummed and terminated, no race
    snprintf(buf, sizeof(buf), "m%dv", addr);
    rs485SendChecked(buf);
    return;
  }
  snprintf(buf, sizeof(buf), "m%dv", addr);   // no '\n' -- gateway turnaround workaround, see note
  rs485SendStr(buf);
}

// Arm the shared dump-capture slot for `id`, send `frame`, then wait up to
// `timeoutMs` for the module's reply -- a 'd' or 'A' response that sfParseResponse
// stores in gDump.data. Returns true and copies the captured dump into `out`
// if a reply arrived. Runs on taskWeb; touches wdgWebMs so a long wait is
// watchdog-safe. The capture slot is single-use, which is safe because the
// synchronous web server serves one request at a time.
bool sfSendAndCaptureDump(int id, const char* frame, unsigned long timeoutMs,
                                 char* out, size_t outLen, volatile bool* abort) {
  sfBusResync();                 // clear any listener's overflow-discard state first
  gDump.data[0] = 0;
  gDump.ts  = 0;
  gDump.autoHome = gDump.curIndex = gDump.reportedId = -99;  // A-only; cleared per attempt
  gDump.flapCount = -99; gDump.flapChars[0] = 0;             // v31+ 'A' tail; cleared per attempt
  gDump.gotId      = -1;
  gDump.waitId     = id;
  sfSendToModule(id, frame);     // checksummed if this module verifies them
  unsigned long deadline = millis() + timeoutMs;
  while ((long)(millis() - deadline) < 0) {                  // rollover-safe
    wdgWebFeed();
    vTaskDelay(pdMS_TO_TICKS(10));
    // The slot is shared, so "a reply arrived" is not enough: it must be THIS module's. If
    // another task re-armed the slot for a different id meanwhile, its reply is not ours.
    if (gDump.ts != 0 && gDump.gotId == id) { strlcpy(out, gDump.data, outLen); return true; }
    if (abort && *abort) {
      // Give up waiting, but not the bus: the module may be half-way through a 700-byte
      // reply, and releasing the hold on top of that would put content into the middle of
      // its frame. Let the line go quiet first -- still far shorter than the full timeout.
      vTaskDelay(pdMS_TO_TICKS(400));
      return false;
    }
  }
  return false;
}

// Send a 'Q' diagnostics snapshot to `id` and wait up to `timeoutMs` for the
// instant reply (no motor movement). Result lands in the gDiag.q.* fields via
// sfParseResponse. Returns true on a reply. Runs on taskWeb; watchdog-safe.
bool sfSendAndCaptureQ(int id, unsigned long timeoutMs) {
  gDiag.q.ts     = 0;
  gDiag.q.waitId = id;
  char frame[16];
  snprintf(frame, sizeof(frame), "m%dQ\n", id);
  sfSendToModule(id, frame);
  unsigned long deadline = millis() + timeoutMs;
  while ((long)(millis() - deadline) < 0) {                  // rollover-safe
    wdgWebFeed();
    vTaskDelay(pdMS_TO_TICKS(10));
    if (gDiag.q.ts != 0) { gDiag.q.waitId = -1; return true; }
  }
  gDiag.q.waitId = -1;
  return false;
}

// Send a direct version query to `id` and wait up to `timeoutMs` for the reply
// to land in the registry (lastSeen advances AND fwVersion populated). On a
// reply, fills any non-NULL out params and returns true. Runs on taskWeb.
bool sfSendVersionAndWait(int id, unsigned long timeoutMs,
                                 char* fwOut, size_t fwLen,
                                 char* snOut, size_t snLen,
                                 unsigned long* lastSeenOut) {
  unsigned long seenBefore = 0;
  xSemaphoreTake(sfMutex, portMAX_DELAY);
  SFModule* mb = sfFindById((uint8_t)id);
  if (mb) seenBefore = mb->lastSeen;
  xSemaphoreGive(sfMutex);
  sfQueryVersion(id);   // bare 'v' -- collision-safe
  unsigned long deadline = millis() + timeoutMs;
  while ((long)(millis() - deadline) < 0) {                  // rollover-safe
    wdgWebFeed();
    vTaskDelay(pdMS_TO_TICKS(10));
    bool got = false;
    xSemaphoreTake(sfMutex, portMAX_DELAY);
    SFModule* mx = sfFindById((uint8_t)id);
    if (mx && mx->lastSeen != seenBefore && mx->fwVersion[0]) {
      if (fwOut) strlcpy(fwOut, mx->fwVersion, fwLen);
      if (snOut) strlcpy(snOut, mx->serialNum, snLen);
      if (lastSeenOut) *lastSeenOut = mx->lastSeen;
      got = true;
    }
    xSemaphoreGive(sfMutex);
    if (got) return true;
  }
  return false;
}

// Set module ID (address it by current ID, give it a new one)
static void sfSetId(int currentAddr, int newId) {
  char buf[24];
  snprintf(buf, sizeof(buf), "m%di%d\n", currentAddr, newId);
  rs485SendStr(buf);
  SFModule* m = sfFindById((uint8_t)currentAddr);
  if (m) m->id = (uint8_t)newId;
}

// Provisioning: assign ID to unprovisioned module by serial number
// Deprovision: send reset command to one module (by ID) or all
void sfDeprovision(int addr) {
  char buf[16];
  if (addr < 0) snprintf(buf, sizeof(buf), "m*R\n");
  else          snprintf(buf, sizeof(buf), "m%dR\n", addr);
  rs485SendStr(buf);
  // Remove from local registry. Shift the tail down (stable order) rather than
  // swapping the last entry into the gap, so the Modules grid keeps a consistent
  // order after a deprovision -- matching sfModulesPruneStale's removal.
  xSemaphoreTake(sfMutex, portMAX_DELAY);
  if (addr < 0) {
    sfModuleCount = 0;
    memset(sfModules, 0, sizeof(SFModule) * MAX_MODULES);
  } else {
    for (int i = 0; i < sfModuleCount; i++) {
      if (sfModules[i].id == (uint8_t)addr) {
        for (int j = i; j < sfModuleCount - 1; j++) sfModules[j] = sfModules[j + 1];
        sfModuleCount--;
        memset(&sfModules[sfModuleCount], 0, sizeof(SFModule));
        break;
      }
    }
  }
  xSemaphoreGive(sfMutex);
  sfModulesDirty = true;   // persist the removal
}

void sfProvision(const char* sn, int newId) {
  char buf[48];
  snprintf(buf, sizeof(buf), "mXI%s:%d\n", sn, newId);
  rs485SendStr(buf);
}

// Home a module by serial number
void sfHomeBySN(const char* sn) {
  char buf[48];
  snprintf(buf, sizeof(buf), "mXH%s\n", sn);
  rs485SendStr(buf);
}

// Set auto-home flag
static void sfSetAutoHome(int addr, bool enable) {
  char buf[20];
  snprintf(buf, sizeof(buf), "m%da%d\n", addr, enable ? 1 : 0);
  rs485SendStr(buf);
}

// Factory reset a module (preserves ID)
// Send a text string across a sequence of module IDs starting at startAddr.
// Each character is sent to startAddr, startAddr+1, ... up to strlen(text).
void sfSendText(int startAddr, const char* text, bool blankUnused) {
  // `text` arrives as UTF-8 (from the web UI / MQTT / JSON). Transcode it to the
  // single-byte flap encoding (Windows-1252) first, so one displayed glyph --
  // including a euro sign, an accented letter or a symbol flap, all of which are
  // multi-byte in UTF-8 -- maps to exactly one flap module. Unrepresentable code
  // points are dropped.
  char enc[SF_MAX_FLAPS * 4 + 1];
  size_t len = utf8ToFlap(text, enc, sizeof(enc));

  // Resolve the WHOLE line against the reels in ONE pass under the lock, then send with the
  // lock released. A symbol resolves differently per module (its letter, a stand-in, a blank),
  // so each character has to be measured against the module it is going to -- but taking the
  // mutex per character would hold it across the inter-frame gaps below, where rs485Send must
  // never be called with it held.
  static uint8_t wire[SF_MAX_FLAPS * 4 + 1];                 // static: keeps it off this stack
  if (sfMutex && xSemaphoreTake(sfMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
    char reel[SF_MAX_FLAPS + 1];
    for (size_t i = 0; i < len; i++) {
      int       id = startAddr + (int)i;
      SFModule* m  = (id >= 0 && id <= 254) ? sfFindById((uint8_t)id) : NULL;
      bool known = (m && sfFlapSetOf(*m, reel) != FLAPSET_UNKNOWN);
      if (!known) reel[0] = 0;
      wire[i] = flapResolveFor((uint8_t)enc[i], reel);
    }
    xSemaphoreGive(sfMutex);
  } else {
    for (size_t i = 0; i < len; i++) wire[i] = flapResolveFor((uint8_t)enc[i], NULL);
  }

  for (size_t i = 0; i < len; i++) {
    // One character, one module: a symbol that this module cannot show still occupies its
    // place (as a stand-in or a blank), so nothing shifts left around it.
    const int id = startAddr + (int)i;
    // Off the wall is off the wall. A negative id is sfSendCharRaw's way of saying BROADCAST,
    // so text sent with a negative start used to put its first characters on every module.
    if (id < 0 || id > 254) continue;
    sfSendCharRaw(id, wire[i]);
    delay(10); // inter-message gap to avoid bus collision
  }
  // Optionally blank any previously-set modules beyond the text length
  // (caller passes blankUnused=true when overwriting a display row)
  (void)blankUnused; // extensible for future use
}

// Set Quiet Time on/off.
//
// RISING edge (off -> on): the wall is BLANKED. Each module's current display is
// snapshotted into its pending slot, then one broadcast home drives every reel to
// its blank flap -- the same operation as the Home All button. The snapshot is what
// makes the blanking safe to undo: the falling edge below already replays pending
// requests, so the wall comes back exactly as it was unless the host asked for
// something newer while quiet.
//
// ORDER MATTERS. The home must go out BEFORE gQuietTime is raised: rs485Send
// suppresses display motion ('-', '+' and 'h') while quiet is on, so blanking after
// the flag would suppress the very frame that does the blanking.
//
// FALLING edge (on -> off): the reels are resynced to the last display each module
// was asked to show while quiet -- or, if nothing was asked, to what it was showing
// when quiet began, which is what restores the wall.
//
// Safe to call from any task. rs485Send is never called while sfMutex is held:
// sfTrackFromFrame re-takes that mutex and would self-deadlock (see globals.cpp).
void sfSetQuietTime(bool on) {
  bool was = gQuietTime;

  if (!was && on) {
    // Remember what the wall is showing, so turning quiet off can put it back.
    if (xSemaphoreTake(sfMutex, portMAX_DELAY) == pdTRUE) {
      for (int i = 0; i < sfModuleCount; i++) {
        SFModule& m = sfModules[i];
        if (!m.provisioned) continue;
        if (m.flapChar) {                     // showing a character
          m.pendChar = m.flapChar; m.pendIndex = -1; m.hasPend = true;
        } else if (m.flapIndex > 0) {         // showing a flap by index (0 IS blank)
          m.pendChar = 0; m.pendIndex = m.flapIndex; m.hasPend = true;
        }
        // Otherwise it is already blank, or was never written: nothing to restore.
      }
      xSemaphoreGive(sfMutex);
    }
    sfHome(-1);          // unlocked, and quiet is still off -- so this is not suppressed
    sfHomeCheckArm();    // a broadcast is never answered: ask, in a moment, who heard it
    printf("[QUIET] on -- wall blanked (home all)\n");
  }
  if (was && !on) sfHomeCheckCancel();   // BEFORE the flag drops: no late home onto a restored wall

  gQuietTime = on;       // only now: the blanking frame above had to get out first

  if (was && !on) {
    // Snapshot pending requests under the lock, clear them, then send unlocked
    // (rs485Send must not be called while holding sfMutex).
    struct Pend { int id; char ch; int idx; };
    static Pend list[MAX_MODULES];
    int n = 0;
    if (xSemaphoreTake(sfMutex, portMAX_DELAY) == pdTRUE) {
      for (int i = 0; i < sfModuleCount && n < MAX_MODULES; i++) {
        if (sfModules[i].hasPend) {
          list[n].id  = sfModules[i].id;
          list[n].ch  = sfModules[i].pendChar;
          list[n].idx = sfModules[i].pendIndex;
          n++;
          sfModules[i].hasPend = false;
        }
      }
      xSemaphoreGive(sfMutex);
    }
    for (int i = 0; i < n; i++) {
      // The captured bytes are what went to the WIRE -- already resolved against each module's
      // reel when they were first sent. Replay them verbatim: pushing them through sfSendChar
      // again would fold them a second time, and a double-quote flap ('q') or a heart ('h')
      // would come back from Quiet Time as a letter Q or H.
      if (list[i].ch) sfSendCharRaw(list[i].id, (uint8_t)list[i].ch);
      else if (list[i].idx >= 0) sfSendIndex(list[i].id, list[i].idx);
    }
    if (n) printf("[QUIET] off -- resynced %d module(s) to last requested display\n", n);
  }
  printf("[QUIET] Quiet Time %s\n", on ? "ENABLED" : "disabled");
}

// ---- The home check (see modules.h) ------------------------------------------------------
// One slot per module id. Everything in it belongs to taskRS485 -- the tick that sends and
// the parser that hears the reply are the same task -- so it needs no lock. Other tasks only
// post a request (arm / cancel) and read the totals.
enum : uint8_t { HCS_NONE = 0, HCS_ASK, HCS_WAIT, HCS_DONE };
struct HcSlot {
  uint32_t ms;       // HCS_ASK: not before this; HCS_WAIT: when it was last asked
  int8_t   cur;      // the answer: flap index, -1 unknown, -2 released; -99 = none yet
  uint8_t  st, asks, homes;
};
static HcSlot hcSlot[255];
static bool          hcPending = false, hcActive = false;   // taskRS485 only
static unsigned long hcStartMs = 0, hcLastTxMs = 0;         // taskRS485 only
static portMUX_TYPE  hcMux = portMUX_INITIALIZER_UNLOCKED;
static uint8_t       hcReq = 0;                             // 0 none, 1 arm, 2 cancel (under hcMux)
static unsigned long hcReqMs = 0;
HomeCheckInfo gHomeCheck;

// The LAST request wins, which is the right answer: on, off, on in quick succession must end
// armed, and a check must never outlive the Quiet Time that asked for it.
static void hcPost(uint8_t req) {
  const unsigned long now = millis();
  portENTER_CRITICAL(&hcMux);
  hcReq = req; hcReqMs = now;
  portEXIT_CRITICAL(&hcMux);
}
// The state is shown as "waiting" from this instant, not from the bus task's next pass: the
// caller that turned Quiet Time on reads it back in the same breath.
void sfHomeCheckArm()    { hcPost(1); gHomeCheck.state = HOMECHK_WAITING; }
void sfHomeCheckCancel() { hcPost(2); }

static void hcEnd(uint8_t state, const char* why) {
  hcPending = hcActive = false;
  gHomeCheck.endMs    = millis();
  gHomeCheck.endEpoch = (uint32_t)rtcEpochNow();
  gHomeCheck.state    = state;
  if (state == HOMECHK_DONE) {
    printf("[QUIET] home check: %u module(s), %u blank, %u homed again, %u still not blank, "
           "%u silent, %u too old to ask\n",
           (unsigned)gHomeCheck.total, (unsigned)gHomeCheck.blank, (unsigned)gHomeCheck.rehomed,
           (unsigned)gHomeCheck.failed, (unsigned)gHomeCheck.silent, (unsigned)gHomeCheck.skipped);
  } else {
    printf("[QUIET] home check stopped: %s\n", why);
  }
}

bool sfHomeCheckReply(int id, int cur) {
  if (!hcActive || id < 0 || id > 254) return false;
  HcSlot& s = hcSlot[id];
  if (s.st == HCS_NONE || !s.asks) return false;      // not one of ours
  // Only while WAITING. After a second home the slot sits in HCS_ASK until the reel has had
  // time to finish, and an answer to an EARLIER ask can still be on its way (a module that
  // was busy answers every queued 'Q' in a row when it is done). Acting on that one would
  // home the reel a third time for a position it has already left.
  if (s.st == HCS_WAIT) s.cur = (cur < -2 || cur > 63) ? (int8_t)-1 : (int8_t)cur;
  return true;
}

void sfHomeCheckTick(unsigned long now) {
  uint8_t req; unsigned long reqMs;
  portENTER_CRITICAL(&hcMux);
  req = hcReq; reqMs = hcReqMs; hcReq = 0;
  portEXIT_CRITICAL(&hcMux);
  if (req == 2) {
    if (hcPending || hcActive) hcEnd(HOMECHK_STOPPED, "Quiet Time was turned off");
  } else if (req == 1) {
    hcPending = true; hcActive = false; hcStartMs = reqMs;
    gHomeCheck.total = 0; gHomeCheck.skipped = 0; gHomeCheck.blank  = 0;
    gHomeCheck.rehomed = 0; gHomeCheck.failed = 0; gHomeCheck.silent = 0;
    gHomeCheck.state = HOMECHK_WAITING;
  }
  if (!hcPending && !hcActive) return;

  // Anything that owns the bus, or an image streaming in, outranks this. It is not resumed
  // afterwards: by then an operator may have moved reels on purpose (calibration moves are
  // allowed while quiet), and "not on flap 0" would no longer mean "missed the home".
  if (gOtaInProgress) { hcEnd(HOMECHK_STOPPED, "a firmware update started"); return; }
  if (busBusy())      { hcEnd(HOMECHK_STOPPED, "the bus was taken for maintenance"); return; }
  if (!gQuietTime && now - hcStartMs > 2000UL) { hcEnd(HOMECHK_STOPPED, "Quiet Time is off"); return; }

  if (hcPending) {
    if (now - hcStartMs < HOMECHK_SETTLE_MS) return;
    if (!sfMutex || xSemaphoreTake(sfMutex, pdMS_TO_TICKS(20)) != pdTRUE) return;   // next pass
    memset(hcSlot, 0, sizeof(hcSlot));
    uint16_t total = 0, skipped = 0;
    for (int i = 0; i < sfModuleCount; i++) {
      const SFModule& m = sfModules[i];
      if (!m.provisioned || m.id > 254) continue;
      total++;
      const char* v = (m.fwVersion[0] == 'v' || m.fwVersion[0] == 'V') ? m.fwVersion + 1 : m.fwVersion;
      const int fw = atoi(v);
      // A version that was never read is not an old one: ask, and let silence be the answer.
      if (fw > 0 && fw < HOMECHK_FW_MIN) { skipped++; continue; }
      HcSlot& s = hcSlot[m.id];
      s.st = HCS_ASK; s.ms = (uint32_t)now; s.cur = -99;
    }
    xSemaphoreGive(sfMutex);
    gHomeCheck.total = total; gHomeCheck.skipped = skipped;
    hcPending = false; hcActive = true; hcLastTxMs = 0;
    gHomeCheck.state = HOMECHK_RUNNING;
  }

  // One frame per gap, whatever it is: an ask, a second ask, or a home.
  if (hcLastTxMs && now - hcLastTxMs < HOMECHK_GAP_MS) return;

  int  open = 0;
  char f[16];
  for (int id = 0; id < 255; id++) {
    HcSlot& s = hcSlot[id];
    if (s.st == HCS_WAIT) {
      if (s.cur != -99) {                                   // it answered
        if (s.cur == 0) {
          s.st = HCS_DONE;
          if (s.homes) gHomeCheck.rehomed = gHomeCheck.rehomed + 1;
          else         gHomeCheck.blank   = gHomeCheck.blank + 1;
          continue;
        }
        if (s.homes >= HOMECHK_MAX_HOMES) {
          s.st = HCS_DONE;
          gHomeCheck.failed = gHomeCheck.failed + 1;
          incidentLog((uint8_t)id, 'N', 'h', 0);
          printf("[QUIET] home check: module %d is still not on its blank flap after %d more home(s) "
                 "(position %d) -- check its Hall sensor\n", id, (int)s.homes, (int)s.cur);
          continue;
        }
        printf("[QUIET] home check: module %d missed the home (position %d) -- homing it again\n",
               id, (int)s.cur);
        incidentLog((uint8_t)id, 'H', 'h', 0);
        snprintf(f, sizeof(f), "m%dh\n", id);
        rs485SendThroughQuiet(f);
        s.homes++; s.asks = 0; s.cur = -99;
        s.st = HCS_ASK; s.ms = (uint32_t)(now + HOMECHK_REHOME_MS);
        hcLastTxMs = millis();
        return;
      }
      if ((uint32_t)now - s.ms < HOMECHK_REPLY_MS) { open++; continue; }   // still waiting
      if (s.asks >= HOMECHK_MAX_ASKS) {                                     // it is not going to
        s.st = HCS_DONE;
        gHomeCheck.silent = gHomeCheck.silent + 1;
        continue;
      }
      // Ask again, and STAY waiting: a module that was busy answers late, and that answer counts.
    } else if (s.st == HCS_ASK) {
      if ((int32_t)((uint32_t)now - s.ms) < 0) { open++; continue; }       // not yet
    } else {
      continue;
    }
    snprintf(f, sizeof(f), "m%dQ\n", id);
    sfSendToModule(id, f);                  // checksummed where the module verifies them
    s.st = HCS_WAIT; s.asks++; s.ms = (uint32_t)millis(); s.cur = -99;
    hcLastTxMs = millis();
    return;
  }
  if (!open) hcEnd(HOMECHK_DONE, "");
}

void sfHomeCheckJson(char* out, size_t outLen) {
  static const char* const kState[] = { "never", "waiting", "running", "done", "stopped" };
  const uint8_t st = gHomeCheck.state;
  const bool ended = (st == HOMECHK_DONE || st == HOMECHK_STOPPED);
  snprintf(out, outLen,
    "{\"state\":\"%s\",\"total\":%u,\"blank\":%u,\"rehomed\":%u,\"failed\":%u,\"silent\":%u,"
    "\"skipped\":%u,\"ago\":%lu,\"t\":%lu}",
    kState[st <= HOMECHK_STOPPED ? st : 0], (unsigned)gHomeCheck.total, (unsigned)gHomeCheck.blank,
    (unsigned)gHomeCheck.rehomed, (unsigned)gHomeCheck.failed, (unsigned)gHomeCheck.silent,
    (unsigned)gHomeCheck.skipped,
    ended ? (unsigned long)((millis() - gHomeCheck.endMs) / 1000UL) : 0UL,
    ended ? (unsigned long)gHomeCheck.endEpoch : 0UL);
}
/* ----------------------------------------------------------
   Parse responses from modules (called from the RS485 receive task)
   Format examples:
     m38v:12\n           version response
     m38:4096\n          calibration result (steps per rev)
     m38d:2832:4096:\n   EEPROM dump
     mXadv:AABBCCDD...\n advertisement from unprovisioned module
     mXack:AABBCC...:5\n provisioning acknowledgement
---------------------------------------------------------- */

// Update a module's activity timestamps (millis + RTC epoch for persistence).
static inline void sfTouch(SFModule* m) {
  if (!m) return;
  m->lastSeen = millis();
  m->probeMs  = 0;   // any activity means it's alive -> cancel any pending probe
  m->probeTries = 0; // ...and reset the stale-probe retry count
  unsigned long ep = rtcEpochNow();
  if (ep) m->lastSeenEpoch = ep;
}

// A serial number is 4..20 alphanumeric characters (in practice 20 hex chars
// from the module's chip ID). Bus collisions destroy frame terminators and can
// glue responses together, producing SN tokens containing ':' or raw garbage
// bytes; storing one of those poisons the registry (and FATFS), after which
// every SN-addressed command (mXD<sn>, mXW<sn>, ...) silently fails. Validate
// before EVERY store and on load so corruption can never enter or persist.
static bool sfValidSN(const char* sn) {
  if (!sn || !sn[0]) return false;
  size_t n = strlen(sn);
  if (n < 4 || n > 20) return false;
  for (size_t i = 0; i < n; i++) {
    unsigned char c = (unsigned char)sn[i];
    if (!isalnum(c)) return false;
  }
  return true;
}

// Apply the version-bearing fields from a 'v' or 'A' response to the registry.
// Validates the serial (a glued/garbled frame yields a corrupt SN whose storage
// would poison the registry and FATFS); returns false if so, so the caller can
// reject the whole frame. `fwCopy` is the already-normalized firmware string
// ("?" when empty); `sn` may be empty (legacy version-only reply), in which case
// only the firmware is updated. The entry is re-found by id under sfMutex (the
// upsert pointer can be invalidated by concurrent compaction), and any other
// entry holding the same serial is collapsed so a serial maps to one record.
// `board` is the driver board from a 'v' reply's tail, or 0 when the reply did not carry one
// -- which is every reply from firmware older than v36, and every 'A' dump whatever the
// firmware. 0 therefore means "this reply says nothing about the board", NOT "no board": a
// known board is kept rather than cleared, so an 'A' dump never erases what a 'v' reply found.
static bool sfApplyVersionFields(uint8_t id, const char* fwCopy, const char* sn, uint8_t board) {
  if (sn && sn[0] && !sfValidSN(sn)) return false;
  xSemaphoreTake(sfMutex, portMAX_DELAY);
  SFModule* mm = sfFindById(id);
  if (mm) {
    if (strcmp(mm->fwVersion, fwCopy) != 0) sfModulesDirty = true;  // persist new fw
    strlcpy(mm->fwVersion, fwCopy, sizeof(mm->fwVersion));
    if (board && mm->board != board) { mm->board = board; sfModulesDirty = true; }
    // A clean version/all reply parsed for this ID -> the duplicate-ID suspicion
    // (if any) is resolved; reset the heuristic.
    mm->dupRejectCount = 0;
    mm->dupRejectTs    = 0;
    mm->dupSuspect     = false;
    if (sn && sn[0]) {
      strlcpy(mm->serialNum, sn, sizeof(mm->serialNum));
      for (int k = 0; k < sfModuleCount; k++) {
        if (&sfModules[k] != mm && strcmp(sfModules[k].serialNum, sn) == 0) {
          for (int j = k; j < sfModuleCount - 1; j++) sfModules[j] = sfModules[j + 1];
          sfModuleCount--;
          memset(&sfModules[sfModuleCount], 0, sizeof(SFModule));
          sfModulesDirty = true;
          break;
        }
      }
    }
  }
  xSemaphoreGive(sfMutex);
  return true;
}

// Record a corrupt-SN version/all reject for `id` and advance the duplicate-ID
// heuristic. Returns true EXACTLY ONCE -- the moment the suspicion first latches
// -- so the caller emits a single warning rather than spamming. Counts within a
// rolling window so isolated transient collisions decay instead of accumulating;
// only persistent same-ID corruption (the duplicate-ID signature) crosses the
// threshold. Runs under sfMutex internally.
static bool sfNoteCorruptVersionReply(uint8_t id) {
  bool newlyLatched = false;
  xSemaphoreTake(sfMutex, portMAX_DELAY);
  SFModule* m = sfFindById(id);
  if (m) {
    unsigned long now = millis();
    if (m->dupRejectTs && (now - m->dupRejectTs) <= DUP_ID_REJECT_WINDOW_MS) {
      if (m->dupRejectCount < 255) m->dupRejectCount++;
    } else {
      m->dupRejectCount = 1;   // first reject, or the window lapsed -> restart
    }
    m->dupRejectTs = now;
    if (!m->dupSuspect && m->dupRejectCount >= DUP_ID_REJECT_THRESHOLD) {
      m->dupSuspect = true;
      newlyLatched = true;
    }
  }
  xSemaphoreGive(sfMutex);
  return newlyLatched;
}

void sfParseResponse(const uint8_t* data, size_t len) {
  if (len < 2 || data[0] != 'm') return;

  // Convert to null-terminated string for easier parsing.
  // Sized for long inbound frames (a full dump response is ~590 bytes).
  // NOTE: static (not stack) -- sfParseResponse is called only from taskRS485
  // (single caller, no reentrancy), and a 768-byte stack buffer here would
  // overflow that task's 6KB stack. Keeping it in .bss avoids the overflow.
  static char buf[TX_MAX_BYTES + 1];
  size_t copyLen = (len < TX_MAX_BYTES) ? len : TX_MAX_BYTES;
  memcpy(buf, data, copyLen);
  buf[copyLen] = 0;
  // Strip trailing \r\n
  for (int i = (int)copyLen - 1; i >= 0 && (buf[i] == '\n' || buf[i] == '\r'); i--)
    buf[i] = 0;

  // -- Provisioning advertisement: mXadv:<serialNumber>
  if (strncmp(buf, "mXadv:", 6) == 0) {
    const char* sn = buf + 6;
    if (!sfValidSN(sn)) {
      DBG("[SF] rejecting adv with corrupt SN: %s\n", sn);
      sfParseRejects++;
      return;
    }
    gBusRate.advHeardMs = millis() | 1;    // a module that is not on the wall yet (busrate.h)
    xSemaphoreTake(sfMutex, portMAX_DELAY);
    SFModule* m = sfFindBySN(sn);
    if (!m) {
      m = sfUpsert(255, sn);
      if (m) m->provisioned = false;
      DBG("[SF] Unprovisioned adv: %s\n", sn);
    } else if (m->provisioned || m->id != 255) {
      // The module is advertising (so it has NO assigned id) but we still hold a
      // provisioned/old-id entry for this serial -- e.g. it was just
      // deprovisioned, or a stale in-flight frame re-created an id entry. The
      // serial is the true identity, so reclaim this same entry in place rather
      // than leaving a duplicate: mark it unprovisioned and clear the stale id.
      m->provisioned = false;
      m->id = 255;
      sfModulesDirty = true;
      DBG("[SF] Re-advertised known SN %s -- reset to unprovisioned\n", sn);
    }
    if (m) sfTouch(m);
    if (sfDedupeBySNLocked(sn)) sfModulesDirty = true;
    // Purge any "ghost" entries: a provisioned record with an EMPTY serial is
    // invalid (every provisioned module has a serial) -- it's the residue of a
    // stale in-flight frame that re-created an id entry for a module that has
    // since been deprovisioned and is now advertising. Drop them so they don't
    // show as blank/duplicate cards in the grid.
    for (int k = 0; k < sfModuleCount; ) {
      if (sfModules[k].provisioned && sfModules[k].serialNum[0] == '\0') {
        for (int j = k; j < sfModuleCount - 1; j++) sfModules[j] = sfModules[j + 1];
        sfModuleCount--;
        memset(&sfModules[sfModuleCount], 0, sizeof(SFModule));
        sfModulesDirty = true;
      } else k++;
    }
    xSemaphoreGive(sfMutex);
    mqttPublishSFEvent("adv", sn);
    return;
  }

  // -- Provisioning ack. The module replies mXack<sn>:<id>. Some firmware
  // revisions insert a colon after the token (mXack:<sn>:<id>); accept BOTH.
  // Match the 5-char "mXack" token, then skip an optional ':' before the serial.
  // (A strict "mXack:" match missed the colon-less form the modules actually
  // send -- so the ack handler, and the post-provision version query inside it,
  // never ran, leaving a blank entry with no serial number or firmware version.)
  if (strncmp(buf, "mXack", 5) == 0) {
    const char* rest = buf + 5;
    if (*rest == ':') rest++;            // tolerate optional colon after "mXack"
    char tmp[48];
    strlcpy(tmp, rest, sizeof(tmp));
    char* colon = strrchr(tmp, ':');     // separates <sn> from <id>
    if (colon) {
      *colon = 0;
      const char* sn = tmp;
      int newId = atoi(colon + 1);
      if (!sfValidSN(sn) || newId < 0 || newId > 254) {
        DBG("[SF] rejecting ack with corrupt SN or id: %s:%d\n", sn, newId);
        sfParseRejects++;
        return;
      }
      xSemaphoreTake(sfMutex, portMAX_DELAY);
      SFModule* m = sfFindBySN(sn);
      if (!m) m = sfUpsert((uint8_t)newId, sn);
      if (m) {
        m->id = (uint8_t)newId;
        m->provisioned = true;
        m->acked = true;                         // acked provisioning -> never legacy
        m->verDueMs = millis() + MODULE_POSTPROV_VER_MS;  // schedule deferred version query
        m->verTries = 0;
        sfTouch(m);
        sfModulesDirty = true;
      }
      xSemaphoreGive(sfMutex);
      char payload[64];
      snprintf(payload, sizeof(payload), "{\"sn\":\"%s\",\"id\":%d}", sn, newId);
      mqttPublishSFEvent("ack", payload);
      // The post-provision version query is issued by taskRS485 once verDueMs
      // passes (see the deferred-query sweep) -- NOT inline here. Sending it
      // immediately fires before the module is ready to answer on its new ID, so
      // no reply comes back. The short delay lets it settle first.
    }
    return;
  }

  // -- Normal module response: m<id><cmd>:<data>
  // Parse the address first
  const char* p = buf + 1; // skip leading 'm'
  char idStr[8] = {0};
  int  idLen = 0;
  while (*p && isdigit((unsigned char)*p) && idLen < 7) idStr[idLen++] = *p++;
  if (idLen == 0) return;
  // 0..254, or it is not a module. The id used to be cut to a byte unchecked: "m300..." was
  // filed under module 44, and "m255..." -- 255 being the registry's own marker for "no id,
  // look it up by serial" -- went on to strcmp() a NULL serial and took the bus task, and the
  // board, down with it. One garbled frame on a wall without checksums was enough.
  const int idNum = atoi(idStr);
  if (idNum > 254) { sfParseRejects++; return; }
  uint8_t id = (uint8_t)idNum;

  xSemaphoreTake(sfMutex, portMAX_DELAY);
  SFModule* m = sfUpsert(id, NULL);
  if (m) { m->provisioned = true; sfTouch(m); }
  xSemaphoreGive(sfMutex);

  if (!m) return;
  char cmd = *p++;

  // Version response: m<id>v:<version>:<moduleId>:<serialNumber>:<board>
  // <board> is the driver board (4 or 5), APPENDED in module firmware v36 -- an older module
  // ends at the serial number, and the field is simply absent. Legacy m<id>v:<version> also
  // accepted.
  if (cmd == 'v' && *p == ':') {
    char verBuf[64];
    strlcpy(verBuf, p + 1, sizeof(verBuf));
    // Strip trailing whitespace/newlines
    for (int k = (int)strlen(verBuf)-1; k >= 0 && (verBuf[k] == '\n' || verBuf[k] == '\r' || verBuf[k] == ' '); k--)
      verBuf[k] = '\0';
    // Split into up to 4 fields on ':'
    char* field[4] = {nullptr, nullptr, nullptr, nullptr};
    field[0] = verBuf;
    int fi = 1;
    for (char* cp = verBuf; *cp && fi < 4; cp++) {
      if (*cp == ':') { *cp = '\0'; field[fi++] = cp + 1; }
    }
    int reportedId = (field[1] && field[1][0]) ? atoi(field[1]) : -1;
    char fwCopy[8] = "?";
    if (field[0] && field[0][0]) strlcpy(fwCopy, field[0], sizeof(fwCopy));
    // One digit, and nothing else: a garbled tail leaves the board unknown rather than
    // inventing a board number. Not range-checked against {4,5} on purpose -- a later board
    // should show up in the dashboard without the gateway needing to learn about it first.
    uint8_t board = 0;
    if (field[3] && field[3][0] >= '1' && field[3][0] <= '9' && field[3][1] == '\0')
      board = (uint8_t)(field[3][0] - '0');
    // Validate + write fwVersion/serial under the lock (re-finds the entry by id,
    // collapses any duplicate-serial record). A corrupt SN rejects the frame.
    if (!sfApplyVersionFields((uint8_t)id, fwCopy, field[2], board)) {
      DBG("[SF] rejecting corrupt version response for module %d (sn:%s)\n",
          id, field[2] ? field[2] : "");
      sfParseRejects++;
      incidentLog((uint8_t)id, 'R', 'v', (uint16_t)strlen(verBuf));
      sfSoakNoteReply((uint8_t)id, 'v', false);
      if (sfNoteCorruptVersionReply((uint8_t)id)) {
        DBG("[SF] *** possible DUPLICATE ID %d on the bus: %d corrupt version replies "
            "(framing intact, serial garbled) -- two modules may share this ID ***\n",
            id, DUP_ID_REJECT_THRESHOLD);
        char wpl[72];
        snprintf(wpl, sizeof(wpl), "{\"id\":%d,\"reason\":\"duplicate_id_suspected\"}", id);
        mqttPublishSFEvent("warning", wpl);
        incidentLog((uint8_t)id, 'X', 'v', 0);
      }
      return;
    }
    sfSoakNoteReply((uint8_t)id, 'v', true);
    DBG("[SF] Module %d fw:%s reportedId:%d sn:%s\n",
                  id, fwCopy, reportedId, field[2] ? field[2] : "");
    char payload[96];
    snprintf(payload, sizeof(payload),
      "{\"id\":%d,\"ver\":\"%s\",\"reportedId\":%d,\"sn\":\"%s\"}",
      id, fwCopy, reportedId, field[2] ? field[2] : "");
    mqttPublishSFEvent("version", payload);
  }
  // Calibration result: m<id>:<steps>
  else if (cmd == ':') {
    int steps = atoi(p);
    DBG("[SF] Module %d calibrated: %d steps/rev\n", id, steps);
    if (gCalib.waitId == (int)id) {
      gCalib.steps     = steps;
      gCalib.ts = millis();
    }
    char payload[48];
    snprintf(payload, sizeof(payload), "{\"id\":%d,\"stepsPerRev\":%d}", id, steps);
    mqttPublishSFEvent("calibrated", payload);
  }
  // EEPROM dump: m<id>d:<homeOffset>:<totalSteps>:<map>
  else if (cmd == 'd' && *p == ':') {
    DBG("[SF] Module %d dump: %s\n", id, p + 1);
    // Capture into the shared single-slot buffer IF a dump request is
    // waiting for this module id (set by handleApiDump). No per-module cache.
    // Buffers sized for a full dump response (~590 bytes for a 64-flap map).
    // static (not stack): only taskRS485 reaches here, and 768-byte stack
    // buffers would overflow its 6KB stack.
    static char clean[TX_MAX_BYTES];
    strlcpy(clean, p + 1, sizeof(clean));
    size_t dl = strlen(clean);
    while (dl > 0 && (clean[dl-1] == '\n' || clean[dl-1] == '\r')) clean[--dl] = 0;
    if (gDump.waitId == (int)id || gDump.waitId == SF_WAIT_ANY) {
      strlcpy(gDump.data, clean, sizeof(gDump.data));
      gDump.gotId    = id;
      gDump.gotSN[0] = 0;          // a 'd' reply does not name its serial
      gDump.ts = millis();
    }
    // Size the MQTT-event payload to the queue slot. The REST dump path
    // (handleApiDump) carries the full untruncated dump; this MQTT event is an
    // optional notification, so matching the queue size avoids a truncation gap.
    static char payload[MQTT_BUF_SIZE];
    snprintf(payload, sizeof(payload), "{\"id\":%d,\"dump\":\"%s\"}", id, clean);
    mqttPublishSFEvent("dump", payload);
  }
  // Combined all-fields dump (firmware v25+): a single reply carrying everything
  // the 'v' and 'd' responses do, plus autoHome and the live current index:
  //   m<id>A:<version>:<moduleId>:<serialNumber>:<homeOffset>:<totalSteps>:<autoHome>:<curIndex>:<map>
  // We update fwVersion + serialNum exactly like the version response, and
  // reconstruct the "<homeOffset>:<totalSteps>:<map>" dump portion into the same
  // capture slot the 'd' path uses -- so a single 'A' satisfies both a version
  // refresh and a dump read in one bus transaction (see handleApiAll).
  else if (cmd == 'A' && *p == ':') {
    static char aBuf[TX_MAX_BYTES];     // static: taskRS485's 6KB stack can't hold this
    strlcpy(aBuf, p + 1, sizeof(aBuf));
    for (int k = (int)strlen(aBuf)-1; k >= 0 && (aBuf[k]=='\n'||aBuf[k]=='\r'||aBuf[k]==' '); k--) aBuf[k] = 0;
    // Extract the optional v31+ flap-config tail BEFORE the destructive ':' split
    // below clobbers its separators. The map field is colon-free, so the 8th colon
    // (if present) begins <flapCount> and the 9th begins <flapChars> (which may
    // itself contain ':', so take it verbatim to end-of-string). A pre-v31 'A'
    // reply has only 7 colons and no tail, leaving these at -99/"".
    int  aFlapCount = -99;
    char aFlapChars[SF_MAX_FLAPS + 1] = "";
    bool aTailBroken = false;
    {
      int colons = 0; const char* c8 = nullptr; const char* c9 = nullptr;
      for (const char* cp = aBuf; *cp; cp++) {
        if (*cp == ':') { if (++colons == 8) c8 = cp; else if (colons == 9) { c9 = cp; break; } }
      }
      if (c8) {
        aFlapCount = atoi(c8 + 1);
        if (c9) strlcpy(aFlapChars, c9 + 1, sizeof(aFlapChars));
      }
      // A v31 tail is always <count>:<chars> with exactly <count> characters. Anything
      // else means the reply lost its tail on the way in (a long 'A' reply truncated
      // mid-transmission has been seen to yield "64:" + 3 characters). Recording THAT
      // would poison the registry, capabilities, and any backup taken from it -- and a
      // restore of such a backup writes the truncated set into the module. So an
      // inconsistent tail is treated as "not reported", like a pre-v31 reply.
      if (aFlapCount > 0 && (int)strlen(aFlapChars) != aFlapCount) {
        DBG("[SF] Module %d: inconsistent flap tail (%d flaps, %u chars) -- ignored\n",
            id, aFlapCount, (unsigned)strlen(aFlapChars));
        aTailBroken = true;
        aFlapCount = -99;
        aFlapChars[0] = 0;
      }
    }
    // Split into the 7 scalar fields plus the trailing map (which has no ':').
    // f: 0 ver, 1 modId, 2 sn, 3 homeOffset, 4 totalSteps, 5 autoHome, 6 curIndex, 7 map
    // The cap is well above the 8 fields we use: because the map is colon-free it
    // still lands cleanly in f[7], and any field a future firmware appends after
    // it falls into f[8+] and is harmlessly ignored -- rather than being glued
    // onto the map (which would corrupt the dump/backup string).
    char* f[16] = {0}; f[0] = aBuf; int fi = 1;
    for (char* cp = aBuf; *cp && fi < 16; cp++) { if (*cp == ':') { *cp = 0; f[fi++] = cp + 1; } }
    char fwCopy[8] = "?";
    if (f[0] && f[0][0]) strlcpy(fwCopy, f[0], sizeof(fwCopy));
    int reportedId = (f[1] && f[1][0]) ? atoi(f[1]) : -1;
    // Validate + write fwVersion/serial under the lock (shared with the 'v' path).
    if (!sfApplyVersionFields((uint8_t)id, fwCopy, f[2])) {
      DBG("[SF] rejecting corrupt all-fields response for module %d (sn:%s)\n", id, f[2] ? f[2] : "");
      sfParseRejects++;
      incidentLog((uint8_t)id, 'R', 'A', (uint16_t)strlen(aBuf));
      sfSoakNoteReply((uint8_t)id, 'A', false);
      if (sfNoteCorruptVersionReply((uint8_t)id)) {
        DBG("[SF] *** possible DUPLICATE ID %d on the bus: %d corrupt version replies "
            "(framing intact, serial garbled) -- two modules may share this ID ***\n",
            id, DUP_ID_REJECT_THRESHOLD);
        char wpl[72];
        snprintf(wpl, sizeof(wpl), "{\"id\":%d,\"reason\":\"duplicate_id_suspected\"}", id);
        mqttPublishSFEvent("warning", wpl);
      }
      return;
    }
    sfSoakNoteReply((uint8_t)id, 'A', !aTailBroken && f[4] && f[4][0] && f[7] != NULL);
    // Reconstruct the dump portion into the shared capture slot if a request is
    // waiting (handleApiAll arms it), so the existing wait machinery works. The
    // 'A'-only extras (autoHome, curIndex, self-reported id) ride along in
    // dedicated globals -- they can't go in the dump string without breaking
    // parseDump, which expects exactly ho:ts:map. All set BEFORE the ready flag.
    if (gDump.waitId == (int)id || gDump.waitId == SF_WAIT_ANY) {
      snprintf(gDump.data, sizeof(gDump.data), "%s:%s:%s",
               f[3] ? f[3] : "", f[4] ? f[4] : "", f[7] ? f[7] : "");
      gDump.gotId = id;
      strlcpy(gDump.gotSN, f[2] ? f[2] : "", sizeof(gDump.gotSN));
      gDump.autoHome   = (f[5] && f[5][0]) ? atoi(f[5]) : -99;
      gDump.curIndex   = (f[6] && f[6][0]) ? atoi(f[6]) : -99;
      gDump.reportedId = reportedId;   // module's self-reported id (f[1])
      gDump.flapCount  = aFlapCount;   // v31+ flap-config tail (-99 if not present)
      strlcpy((char*)gDump.flapChars, aFlapChars, sizeof(gDump.flapChars));
      gDump.ts = millis();
    }

    // The flap set goes to the REGISTRY too, and it does so whoever asked. gDump above is a
    // capture for the one client waiting on this dump; the registry is the gateway's own
    // memory of what this module can show, and /api/capabilities is built from it. Storing it
    // here means any 'A' reply -- a dump the UI asked for, the background fill, an Identify --
    // teaches the gateway the set, and it is then persisted and never asked for again.
    if (aFlapCount > 0 && aFlapChars[0]) {
      if (sfMutex) xSemaphoreTake(sfMutex, portMAX_DELAY);
      SFModule* fm = sfFindById(id);
      if (fm) {
        if (fm->flapCount != aFlapCount || strcmp(fm->flapChars, aFlapChars) != 0) {
          fm->flapCount = (int16_t)aFlapCount;
          strlcpy(fm->flapChars, aFlapChars, sizeof(fm->flapChars));
          sfModulesDirty = true;                   // worth a flash write: it never changes
          DBG("[MOD] module %d flap set: %d flaps '%s'\n", id, aFlapCount, aFlapChars);
        }
        fm->flapDueMs = 0;                         // answered: stop asking
        fm->flapTries = 0;
      }
      if (sfMutex) xSemaphoreGive(sfMutex);
    }
    DBG("[SF] Module %d ALL fw:%s reportedId:%d sn:%s ho:%s ts:%s\n",
        id, fwCopy, reportedId, f[2] ? f[2] : "", f[3] ? f[3] : "", f[4] ? f[4] : "");
    // Publish both a version and a dump event, since 'A' carries both.
    char vpl[96];
    snprintf(vpl, sizeof(vpl), "{\"id\":%d,\"ver\":\"%s\",\"reportedId\":%d,\"sn\":\"%s\"}",
             id, fwCopy, reportedId, f[2] ? f[2] : "");
    mqttPublishSFEvent("version", vpl);
    static char dpl[MQTT_BUF_SIZE];
    snprintf(dpl, sizeof(dpl), "{\"id\":%d,\"dump\":\"%s:%s:%s\"}",
             id, f[3] ? f[3] : "", f[4] ? f[4] : "", f[7] ? f[7] : "");
    mqttPublishSFEvent("dump", dpl);
  }
  // Bus rate (firmware v37+): m<id>B:<rate> -- the rate the module listens at from now on.
  else if (cmd == 'B' && *p == ':') {
    busRateNoteReply((int)id, (uint32_t)strtoul(p + 1, NULL, 10));
  }
  // Diagnostics snapshot (firmware v26+): m<id>Q:<resetCause>:<bootCount>:<vcc_mV>:<eepromOk>:<curIndex>
  else if (cmd == 'Q' && *p == ':') {
    char qb[64];
    strlcpy(qb, p + 1, sizeof(qb));
    for (int k = (int)strlen(qb)-1; k >= 0 && (qb[k]=='\n'||qb[k]=='\r'||qb[k]==' '); k--) qb[k] = 0;
    // 0 rc, 1 boot, 2 vcc, 3 eeprom, 4 curIndex, then v33: 5 rxOverflows, 6 bcastSent,
    // 7 bcastLate, 8 crcErrors, v35: 9 bootloader version, v37: 10 busRate.
    char* qf[11] = {0}; qf[0] = qb; int qi = 1;
    for (char* cp = qb; *cp && qi < 11; cp++) { if (*cp == ':') { *cp = 0; qf[qi++] = cp + 1; } }
    if (qf[10] && qf[10][0]) busRateNoteReply((int)id, (uint32_t)strtoul(qf[10], NULL, 10));
    int rc   = (qf[0] && qf[0][0]) ? atoi(qf[0]) : 0;
    int boot = (qf[1] && qf[1][0]) ? atoi(qf[1]) : 0;
    int vcc  = (qf[2] && qf[2][0]) ? atoi(qf[2]) : 0;
    int ee   = (qf[3] && qf[3][0]) ? atoi(qf[3]) : 0;
    int cur  = (qf[4] && qf[4][0]) ? atoi(qf[4]) : -1;
    // v33 appends three bus counters; older firmware stops at curIndex and leaves these -1.
    int rxOv = (qf[5] && qf[5][0]) ? atoi(qf[5]) : -1;
    int bcS  = (qf[6] && qf[6][0]) ? atoi(qf[6]) : -1;
    int bcL  = (qf[7] && qf[7][0]) ? atoi(qf[7]) : -1;
    int crcE = (qf[8] && qf[8][0]) ? atoi(qf[8]) : -1;   // v33: checksummed frames it dropped
    DBG("[SF] Module %d diag Q: rc=%d boot=%d vcc=%d ee=%d cur=%d rxOv=%d bcast=%d/%d\n",
        id, rc, boot, vcc, ee, cur, rxOv, bcS, bcL);
    const bool asked = (gDiag.q.waitId == (int)id);
    if (asked) {
      gDiag.q.reset = rc; gDiag.q.boot = boot; gDiag.q.vcc = vcc; gDiag.q.ee = ee; gDiag.q.cur = cur;
      gDiag.q.rxOv = rxOv; gDiag.q.bcSent = bcS; gDiag.q.bcLate = bcL; gDiag.q.crcErr = crcE;
      gDiag.q.ts = millis();
    }
    // The home check asks the whole wall in a few seconds. Those answers are its own business:
    // publishing each as a "diag" event would hand every subscriber 45 of them at bedtime.
    const bool check = sfHomeCheckReply((int)id, (qf[4] && qf[4][0]) ? cur : -1);
    if (asked || !check) {
      char payload[96];
      snprintf(payload, sizeof(payload),
        "{\"id\":%d,\"resetCause\":%d,\"bootCount\":%d,\"vcc\":%d,\"eepromOk\":%d,\"curIndex\":%d}",
        id, rc, boot, vcc, ee, cur);
      mqttPublishSFEvent("diag", payload);
    }
  }
  // Mechanical self-test (v26+; v28 appends gate/magnet/per-rev fields):
  // m<id>M:<code>:<min>:<max>:<spread>:<gateActive>:<gateSpan>:<avgMagnetWidth>:<r1>,...,<rN>
  else if (cmd == 'M' && *p == ':') {
    char mb[256];
    strlcpy(mb, p + 1, sizeof(mb));
    for (int k = (int)strlen(mb)-1; k >= 0 && (mb[k]=='\n'||mb[k]=='\r'||mb[k]==' '); k--) mb[k] = 0;
    char* mf[8] = {0}; mf[0] = mb; int mi = 1;
    for (char* cp = mb; *cp && mi < 8; cp++) { if (*cp == ':') { *cp = 0; mf[mi++] = cp + 1; } }
    int code = (mf[0] && mf[0][0]) ? atoi(mf[0]) : -1;
    int mn   = (mf[1] && mf[1][0]) ? atoi(mf[1]) : 0;
    int mx   = (mf[2] && mf[2][0]) ? atoi(mf[2]) : 0;
    int spr  = (mf[3] && mf[3][0]) ? atoi(mf[3]) : 0;
    int ga   = (mf[4] && mf[4][0]) ? atoi(mf[4]) : 0;
    int gs   = (mf[5] && mf[5][0]) ? atoi(mf[5]) : 0;
    int mw   = (mf[6] && mf[6][0]) ? atoi(mf[6]) : 0;
    const char* revs = (mf[7] && mf[7][0]) ? mf[7] : "";
    DBG("[SF] Module %d diag M: code=%d min=%d max=%d spread=%d gateA=%d gateS=%d magW=%d revs=%s\n",
        id, code, mn, mx, spr, ga, gs, mw, revs);
    if (gDiag.m.waitId == (int)id) {
      gDiag.m.code = code; gDiag.m.minVal = mn; gDiag.m.maxVal = mx; gDiag.m.spread = spr;
      gDiag.m.gateActive = ga; gDiag.m.gateSpan = gs; gDiag.m.magWidth = mw;
      strlcpy(gDiag.m.revs, revs, sizeof(gDiag.m.revs));
      gDiag.m.ts = millis();
    }
    char payload[96];
    snprintf(payload, sizeof(payload),
      "{\"id\":%d,\"code\":%d,\"min\":%d,\"max\":%d,\"spreadTenths\":%d}",
      id, code, mn, mx, spr);
    mqttPublishSFEvent("diag", payload);
  }
  // Hall sensor self-test (v26+; v28 appends fallingEdges):
  // m<id>T:<code>:<risingEdges>:<activeSamples>:<fallingEdges>
  else if (cmd == 'T' && *p == ':') {
    char tb[48];
    strlcpy(tb, p + 1, sizeof(tb));
    for (int k = (int)strlen(tb)-1; k >= 0 && (tb[k]=='\n'||tb[k]=='\r'||tb[k]==' '); k--) tb[k] = 0;
    char* tf[4] = {0}; tf[0] = tb; int ti = 1;
    for (char* cp = tb; *cp && ti < 4; cp++) { if (*cp == ':') { *cp = 0; tf[ti++] = cp + 1; } }
    int code = (tf[0] && tf[0][0]) ? atoi(tf[0]) : -1;
    int rise = (tf[1] && tf[1][0]) ? atoi(tf[1]) : 0;
    int act  = (tf[2] && tf[2][0]) ? atoi(tf[2]) : 0;
    int fall = (tf[3] && tf[3][0]) ? atoi(tf[3]) : 0;
    DBG("[SF] Module %d diag T: code=%d rising=%d active=%d falling=%d\n", id, code, rise, act, fall);
    if (gDiag.t.waitId == (int)id) {
      gDiag.t.code = code; gDiag.t.rising = rise; gDiag.t.active = act; gDiag.t.falling = fall;
      gDiag.t.ts = millis();
    }
    char payload[96];
    snprintf(payload, sizeof(payload),
      "{\"id\":%d,\"hallCode\":%d,\"rising\":%d,\"active\":%d,\"falling\":%d}",
      id, code, rise, act, fall);
    mqttPublishSFEvent("diag", payload);
  }
}
