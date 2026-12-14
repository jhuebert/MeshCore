// BatteryGate.cpp — see BatteryGate.h for the design overview.

#include "BatteryGate.h"
#include "CliUtil.h"
#include "ForkConfig.h"

#define BATT_CFG_FILE            "/batt_cfg"
#define BATT_CFG_VERSION         1
#define BATT_CFG_RECORD_BYTES    6      // ver, enabled, suspend_mV(2), resume_mV(2)

#define BATT_SAMPLE_INTERVAL_MS  30000  // sample every 30 s
#define BATT_DEBOUNCE_READINGS   3      // consecutive readings to suspend or resume
#define BATT_RESUME_MARGIN_MV    200    // default resume = suspend + this
#define BATT_USAGE "Err - usage: battery | battery off | battery <suspend-mV> [resume-mV]"

// One definition of a usable pair of thresholds, shared by setThresholds(),
// the CLI and load(), so a value the CLI refuses can never be applied by
// another route. Both ends live in 1..10000 mV and resume must exceed suspend.
static bool validThresholds(uint16_t suspend, uint16_t resume) {
  if (suspend < BATT_MV_MIN || suspend > BATT_MV_MAX) return false;
  if (resume < BATT_MV_MIN || resume > BATT_MV_MAX) return false;
  return resume > suspend;
}

// The state a node starts in, and the baseline load() resets to before it
// reads the file: gate off, no thresholds, nothing suspended. One definition,
// so construction and reload cannot drift apart.
void BatteryGate::resetToDefaults() {
  enabled = false;
  suspended = false;
  suspend_mV = 0;
  resume_mV = 0;
  transition_count = 0;
  drops = 0;
  change_pending = false;
  change_suspended = false;
  change_mv = 0;
  last_sample_ms = millis();
  sample_pending = true;   // sample immediately on the first loop()
}

BatteryGate::BatteryGate() {
  resetToDefaults();
}

void BatteryGate::begin(FILESYSTEM* fs) {
  load(fs);
}

void BatteryGate::setEnabled(bool on) {
  if (enabled != on) {
    enabled = on;
    markDirty();
  }
  if (!on) {
    suspended = false;
    transition_count = 0;
    change_pending = false;   // an operator action is never a battery transition
    sample_pending = false;   // disarmed; re-armed for the next enable
  } else {
    sample_pending = true;    // evaluate the restored thresholds promptly
  }
}

bool BatteryGate::setThresholds(uint16_t suspend, uint16_t resume) {
  if (!validThresholds(suspend, resume)) return false;

  suspend_mV = suspend;
  resume_mV = resume;
  transition_count = 0;
  change_pending = false;  // an operator action is never a battery transition
  sample_pending = true;   // re-evaluate immediately on the next loop()
  enabled = true;
  markDirty();
  return true;
}

void BatteryGate::sample(mesh::MainBoard& board) {
  uint16_t mV = board.getBattMilliVolts();
  const bool qualifies = suspended ? mV >= resume_mV : mV < suspend_mV;
  if (!qualifies) {
    transition_count = 0;
    return;
  }
  if (++transition_count == BATT_DEBOUNCE_READINGS) {
    suspended = !suspended;
    transition_count = 0;
    change_pending = true;
    change_suspended = suspended;
    change_mv = mV;
  }
}

bool BatteryGate::takeStateChange(bool* suspended_now, uint16_t* mv) {
  if (!change_pending) return false;
  change_pending = false;
  if (suspended_now) *suspended_now = change_suspended;
  if (mv) *mv = change_mv;
  return true;
}

void BatteryGate::loop(FILESYSTEM* fs, mesh::MainBoard& board) {
  if (enabled) {
    const uint32_t now = millis();
    // one sample per loop, never two to catch up missed intervals
    if (sample_pending || (uint32_t)(now - last_sample_ms) >= BATT_SAMPLE_INTERVAL_MS) {
      last_sample_ms = now;
      sample_pending = false;
      sample(board);
    }
  }
  if (!fork_managed && save_flag.due()) save(fs);
}

// --- staged save callbacks -------------------------------------------------

static bool batteryWriteFile(File& f, void* ctx) {
  const BatteryGate& gate = *(const BatteryGate*)ctx;
  uint8_t rec[BATT_CFG_RECORD_BYTES];
  rec[0] = BATT_CFG_VERSION;
  rec[1] = gate.isEnabled() ? 1 : 0;
  uint16_t s = gate.getSuspendMilliVolts(), r = gate.getResumeMilliVolts();
  memcpy(&rec[2], &s, 2);
  memcpy(&rec[4], &r, 2);
  return f.write(rec, BATT_CFG_RECORD_BYTES) == BATT_CFG_RECORD_BYTES;
}

// Validate a battery record without touching the live gate: suspension, debounce
// and the drop counter are RAM-only and must survive a readback check.
static bool batteryValidateFile(File& f, void* ctx) {
  (void)ctx;
  uint8_t rec[BATT_CFG_RECORD_BYTES];
  if (f.read(rec, BATT_CFG_RECORD_BYTES) != BATT_CFG_RECORD_BYTES) return false;
  if (rec[0] != BATT_CFG_VERSION) return false;
  uint16_t s, r;
  memcpy(&s, &rec[2], 2);
  memcpy(&r, &rec[4], 2);
  // a disabled gate may keep the shipped 0/0 default or retain real thresholds
  return (rec[1] == 0 && s == 0 && r == 0) ||
         ((rec[1] == 0 || rec[1] == 1) && validThresholds(s, r));
}

void BatteryGate::load(FILESYSTEM* fs) {
  resetToDefaults();   // the file decides everything below; nothing survives from before
  save_flag.reset();   // a reload supersedes any edit still waiting to be written

  char path[64];
  PersistLoadSource src = chooseConfigToLoad(fs, BATT_CFG_FILE, batteryValidateFile, NULL,
                                             path, sizeof(path));
  if (src == PERSIST_LOAD_NONE) return;   // nothing usable: keep the defaults
  File file = fsOpenRead(fs, path);
  if (!file) return;

  uint8_t rec[BATT_CFG_RECORD_BYTES];
  if (file.read(rec, BATT_CFG_RECORD_BYTES) == BATT_CFG_RECORD_BYTES) {
    file.close();
    uint16_t s, r;
    memcpy(&s, &rec[2], 2);
    memcpy(&r, &rec[4], 2);
    enabled = (rec[1] == 1);
    suspend_mV = s;
    resume_mV = r;
  } else {
    file.close();
  }

  // Loaded from the backup, so put a good canonical file back at the next
  // opportunity; the backup stays valid meanwhile.
  if (src == PERSIST_LOAD_RECOVERED) markDirty();
}

void BatteryGate::save(FILESYSTEM* fs) {
  // Staged save: scratch file, read back, keep the current good file as a
  // backup, then promote. Either the complete old record or the complete new one
  // survives a failure — a battery feature is where brownouts actually happen.
  bool ok = saveStaged(fs, BATT_CFG_FILE, batteryWriteFile, this,
                       batteryValidateFile, NULL, batteryValidateFile, NULL);
  if (ok) save_flag.clear();
  else save_flag.retryLater();
}

// --- unified fork-store codec (see ForkConfig.h) ---
// Fields: 1 enabled (u8), 2 suspend mV (u16), 3 resume mV (u16). Defaults
// are the resetToDefaults() state (off, 0/0).

bool BatteryGate::forkWrite(ForkWriter& out) {
  return out.u8f(1, enabled ? 1 : 0) &&
         out.u16f(2, suspend_mV) &&
         out.u16f(3, resume_mV);
}

bool BatteryGate::forkRead(ForkReader& in, uint32_t endPos, bool apply) {
  uint8_t enabledByte = 0;
  uint16_t suspend = 0, resume = 0;
  bool valid = true;
  while (in.position() < endPos) {
    uint16_t id;
    uint16_t len;
    if (!in.header(id, len, endPos)) return false;
    switch (id) {
      case 1: if (!in.take(&enabledByte, sizeof(enabledByte), len)) return false; break;
      case 2: if (!in.take(&suspend, sizeof(suspend), len)) return false; break;
      case 3: if (!in.take(&resume, sizeof(resume), len)) return false; break;
      default: if (!in.skip(len)) return false; break;
    }
  }
  if (in.failed()) return false;
  // Same usable-pair rule as the legacy record: a disabled gate may keep
  // the shipped 0/0 default or retain real thresholds.
  valid = (enabledByte <= 1) &&
          ((enabledByte == 0 && suspend == 0 && resume == 0) || validThresholds(suspend, resume));
  if (!valid) {
    if (apply) resetToDefaults();
    return false;
  }
  if (apply) {
    resetToDefaults();
    enabled = (enabledByte == 1);
    suspend_mV = suspend;
    resume_mV = resume;
  }
  return true;
}

// ---------------------------------------------------------------- CLI

static bool parseMilliVolts(const char* tok, uint16_t* out) {
  long v;
  if (!parseIntRange(tok, BATT_MV_MIN, BATT_MV_MAX, &v)) return false;
  *out = (uint16_t)v;
  return true;
}

// why a millivolt token was refused: all digits but out of range, or not a
// number at all (which is a usage mistake, not a value mistake)
static void badMilliVolts(const char* tok, char* reply) {
  if (allDigits(tok)) {
    snprintf(reply, CLI_REPLY_MAX, "Err - millivolts must be %d..%d", BATT_MV_MIN, BATT_MV_MAX);
  } else {
    snprintf(reply, CLI_REPLY_MAX, "%s", BATT_USAGE);
  }
}

static void cliStatus(BatteryGate& gate, mesh::MainBoard& board, char* reply) {
  CliBuf buf(reply, CLI_REPLY_MAX);
  buf.add("batt %umV; gate %s", board.getBattMilliVolts(),
          gate.isEnabled() ? "on" : "off");
  if (gate.isEnabled()) {
    buf.add("; %s", gate.isSuspended() ? "SUSPENDED" : "forwarding");
  }
  if (gate.getSuspendMilliVolts() != 0) {
    buf.add("; suspend <%umV; resume >=%umV",
            gate.getSuspendMilliVolts(), gate.getResumeMilliVolts());
  }
  buf.add("; drops %lu", (unsigned long)gate.getDropCount());
}

void batteryCLI(BatteryGate& gate, mesh::MainBoard& board, const char* command, char* reply) {
  // Refused whole rather than acted on as a prefix, and unbalanced quotes are an
  // error rather than a silent misparse — both checked before anything changes.
  char scratch[MAX_PACKET_PAYLOAD + 1];
  if (!cliPrepare(command, scratch, sizeof(scratch), reply)) return;
  char* p = scratch;
  char* cmd = nextToken(&p);

  if (cmd == NULL) {
    if (!cliNoExtra(p, reply, BATT_USAGE)) return;
    cliStatus(gate, board, reply);
  } else if (strcmp(cmd, "off") == 0) {
    if (!cliNoExtra(p, reply, BATT_USAGE)) return;
    gate.setEnabled(false);
    snprintf(reply, CLI_REPLY_MAX, "OK - battery gate off");
  } else {
    uint16_t susp, res;
    if (!parseMilliVolts(cmd, &susp)) {
      badMilliVolts(cmd, reply);
      return;
    }
    char* tok = nextToken(&p);
    if (tok != NULL) {
      if (!parseMilliVolts(tok, &res)) {
        badMilliVolts(tok, reply);
        return;
      }
      if (res <= susp) {
        snprintf(reply, CLI_REPLY_MAX, "Err - resume must be greater than suspend");
        return;
      }
      if (nextToken(&p) != NULL) {
        snprintf(reply, CLI_REPLY_MAX, "%s", BATT_USAGE);
        return;
      }
    } else {
      // default hysteresis margin, computed wide enough not to wrap, and
      // rejected if it would fall outside the accepted range — never clamped
      long implicit_resume = (long)susp + BATT_RESUME_MARGIN_MV;
      if (implicit_resume > BATT_MV_MAX) {
        snprintf(reply, CLI_REPLY_MAX, "Err - default resume exceeds %umV; specify resume", BATT_MV_MAX);
        return;
      }
      res = (uint16_t)implicit_resume;
    }
    if (!gate.setThresholds(susp, res)) {   // no path may report a rejected config as applied
      badMilliVolts(cmd, reply);
      return;
    }
    snprintf(reply, CLI_REPLY_MAX, "OK - gate on; suspend <%umV; resume >=%umV", susp, res);
  }
}
