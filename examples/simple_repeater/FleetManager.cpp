// FleetManager.cpp — see FleetManager.h for the design overview.

#include "FleetManager.h"
#include "CliUtil.h"
#include "ForkConfig.h"
#include "KeyedChannel.h"
#include <helpers/TxtDataHelpers.h>   // TXT_TYPE_PLAIN

#define FLEET_CFG_FILE "/fleet_cfg"

// The one definition of the out-of-the-box state, shared by the constructor
// and load(): fleet off, no channel, no tags, default reply window. The
// runner, scheduled store, reply store and telemetry are RAM-only and reset
// with everything else — a reboot forgets armed jobs and pending acks.
void FleetManager::resetToDefaults() {
  enabled = false;
  memset(psk, 0, sizeof(psk));
  psk_len = 0;
  chan_hash = 0;
  memset(tags, 0, sizeof(tags));
  tag_count = 0;
  reply_window_ms = FLEET_REPLY_WINDOW_MS;
  runner.reset();
  memset(sched, 0, sizeof(sched));
  sched_count = 0;
  cancel_pending = false;
  auth_valid = false;
  memset(replies, 0, sizeof(replies));
  reply_count = 0;
  offered = 0;
  matched = 0;
  crowded_out = 0;
  reply_retries = 0;
  // device services are deliberately NOT reset here: they are wiring (set by
  // MyMesh::begin() before load()), not config state — they have in-class
  // initializers and survive every resetToDefaults()/load() call
}

FleetManager::FleetManager() {
  resetToDefaults();
}

void FleetManager::begin(FILESYSTEM* fs) {
  load(fs);
}

void FleetManager::loop(FILESYSTEM* fs) {
  if (!fork_managed && save_flag.due()) save(fs);
}

void FleetManager::setEnabled(bool on) {
  if (enabled == on) return;
  enabled = on;
  if (!on) cancel_pending = true;   // kill switch: applied by runScripts()
  markDirty();
}

// ---------------------------------------------------------------- channel

bool FleetManager::setChannel(const char* psk_hex) {
  // build the whole candidate off to the side: a rejected key must leave the
  // live channel byte-for-byte unchanged
  uint8_t candidate[32];
  memset(candidate, 0, sizeof(candidate));
  int len = 0;
  if (!cliDecodePskHex(psk_hex, candidate, sizeof(candidate), &len)) return false;

  memcpy(psk, candidate, sizeof(psk));   // zero-padded, like the filter's store
  psk_len = (uint8_t)len;
  mesh::Utils::sha256(&chan_hash, sizeof(chan_hash), psk, psk_len);
  markDirty();
  return true;
}

void FleetManager::clearChannel() {
  if (psk_len == 0) return;   // already unset: no dirty write for a no-op
  cancel_pending = true;      // kill switch: applied by runScripts()
  memset(psk, 0, sizeof(psk));
  psk_len = 0;
  chan_hash = 0;
  markDirty();
}

// ---------------------------------------------------------------- tags

bool FleetManager::hasTag(const char* tag) const {
  for (int i = 0; i < tag_count; i++) {
    if (strcmp(tags[i], tag) == 0) return true;
  }
  return false;
}

bool FleetManager::addTag(const char* tag) {
  // same charset and length grammar as a job key (CliUtil.h); an unknown tag
  // string must never be storable, or `!tags` targeting could silently miss it
  if (!cliValidToken(tag, FLEET_TAG_LEN)) return false;
  if (hasTag(tag)) return true;          // duplicate: no-op success
  if (tag_count >= FLEET_MAX_TAGS) return false;

  strcpy(tags[tag_count], tag);          // validated by cliValidToken()
  tag_count++;
  markDirty();
  return true;
}

bool FleetManager::delTag(const char* tag) {
  for (int i = 0; i < tag_count; i++) {
    if (strcmp(tags[i], tag) == 0) {
      memmove(&tags[i], &tags[i + 1], (tag_count - i - 1) * sizeof(tags[0]));
      memset(&tags[tag_count - 1], 0, sizeof(tags[0]));
      tag_count--;
      markDirty();
      return true;
    }
  }
  return false;
}

void FleetManager::clearTags() {
  if (tag_count == 0) return;
  memset(tags, 0, sizeof(tags));
  tag_count = 0;
  markDirty();
}

void FleetManager::setReplyWindowMs(uint32_t ms) {
  if (ms == 0 || ms > FLEET_REPLY_WINDOW_MAX_MS) return;
  if (reply_window_ms == ms) return;
  reply_window_ms = ms;
  markDirty();
}

// ---------------------------------------------------------------- scripts

void FleetManager::onGroupData(const mesh::Packet* packet, uint8_t type,
                               const mesh::GroupChannel& channel,
                               const uint8_t* data, size_t len,
                               const CliReplyScope& reply_scope) {
  if (!enabled || psk_len == 0) return;   // hooks idle: config preserved
  // keyed-channel identity: compare the delivered (MAC-proven) secret against
  // the stored PSK, both zero-padded — the same mechanism the filter's channel
  // store uses. The core only delivers after its MAC check, so a match here
  // means this exact packet verified under the fleet key: checkForward() reads
  // that back for the relay exemption.
  if (memcmp(psk, channel.secret, sizeof(psk)) != 0) return;
  packet->calculatePacketHash(auth_hash);
  auth_valid = true;

  if (type != PAYLOAD_TYPE_GRP_TXT) return;
  // scripts are plain group text, like the replies this channel carries; the
  // core drops every other txt_type on its own path, so none may run here
  if (len < 5 || (data[4] >> 2) != TXT_TYPE_PLAIN) return;

  // split the message body (sender prefix skipped; the fleet intake never
  // uses it — targeting is tags). The sender field is not read here, so it
  // gets a one-byte buffer: the receive path runs on a 4 KB task and 185
  // unused bytes of stack are 185 bytes the core does not get.
  char sender[1];
  char text[MAX_PACKET_PAYLOAD + 1];
  bool has_text = false, has_sender = false;
  parseGroupText(data, len, sender, sizeof(sender), text, sizeof(text), &has_text, &has_sender);
  if (!has_text) return;

  // ordinary chat on the fleet channel is not a script: parse is pure, so
  // non-scripts move nothing but the counters below
  CliScriptMeta meta;
  CliEnqueue rc = CliScriptRunner::parse(text, &meta);
  if (rc == CLI_ENQUEUE_NO_ID) { runner.noteNoId(); return; }   // ordinary chat
  if (rc != CLI_ENQUEUE_OK) { runner.noteRefused(); return; }   // malformed: fail-safe
  offered++;

  // tag targeting: absent !tags = broadcast; otherwise exact set membership —
  // the script runs iff its tag list names one of this repeater's tags
  if (meta.tag_count > 0) {
    bool hit = false;
    for (int i = 0; i < meta.tag_count && !hit; i++) hit = hasTag(meta.tags[i]);
    if (!hit) return;
  }
  matched++;

  // a key forgotten while its job is still armed or queued must not run twice
  if (inFlight(meta.key)) { runner.noteDup(); return; }

  if (meta.scheduled) {
    admitScheduled(text, meta, channel, packet->getRxProfile(), reply_scope);
  } else {
    // mark-at-enqueue happens inside; refusals are counted there too. Nothing
    // executes in the receive path — runScripts() drains later. The origin
    // profile and reply scope ride along so the acknowledgement goes back the
    // same way.
    runner.enqueue(text, channel.secret, channel.hash[0], packet->getRxProfile(), reply_scope);
  }
}

bool FleetManager::inFlight(const char* key) const {
  for (int i = 0; i < sched_count; i++) {
    if (strcmp(sched[i].key, key) == 0) return true;
  }
  return runner.hasPending(key);
}

void FleetManager::admitScheduled(const char* text, const CliScriptMeta& meta,
                                  const mesh::GroupChannel& chan, uint8_t radio_profile,
                                  const CliReplyScope& reply_scope) {
  // the runner stays clock-free: staleness and clock-floor refusals are
  // manager decisions, made with the node RTC
  // A key already seen is a duplicate whatever the clock says: the job ran (or
  // was armed) once, and a re-sent copy is a dup, not a stale refusal.
  if (runner.keySeen(meta.key)) { runner.noteDup(); return; }
  uint32_t now = time_fn ? time_fn(time_ctx) : 0;
  if (now < FLEET_AT_CLOCK_FLOOR) { runner.noteRefused(); return; }   // RTC unset
  if ((int32_t)(now - meta.due_epoch) > FLEET_AT_STALE_SECS) {
    runner.noteRefused();   // a typo'd stale date must never run immediately
    return;
  }
  if (sched_count >= FLEET_SCHED_STORE) { runner.noteRefused(); return; }

  // commit only once everything validated: store + mark-at-admission
  FleetSched* s = &sched[sched_count++];
  memset(s, 0, sizeof(*s));
  strcpy(s->text, text);
  strcpy(s->key, meta.key);
  s->ack = meta.ack;
  s->body_off = meta.body_off;
  s->due_epoch = meta.due_epoch;
  memcpy(s->chan_secret, chan.secret, sizeof(s->chan_secret));
  s->chan_hash = chan.hash[0];
  s->radio_profile = radio_profile;
  s->reply_scope = reply_scope;
  runner.markKeySeen(meta.key);
}

void FleetManager::scheduleAckIfNeeded(const CliRunResult& res) {
  if (res.ack == CLI_ACK_NONE) return;
  if (res.ack == CLI_ACK_ERR && !res.error) return;   // silence means success
  if (reply_count >= FLEET_REPLY_STORE) { runner.noteRefused(); return; }

  FleetReply* r = &replies[reply_count++];
  memset(r, 0, sizeof(*r));
  strcpy(r->key, res.key);
  memcpy(r->summary, res.summary, FLEET_REPLY_SUMMARY_LEN);
  memcpy(r->chan_secret, res.chan_secret, sizeof(r->chan_secret));
  r->chan_hash = res.chan_hash;
  r->radio_profile = res.radio_profile;
  r->reply_scope = res.reply_scope;
  // uniform-random jitter against reply storms, measured from when the script
  // finished; without an injected RNG the reply goes out immediately
  uint32_t jitter = jitter_fn ? jitter_fn(jitter_ctx, reply_window_ms) : 0;
  r->deadline_ms = millis() + jitter;
}

void FleetManager::runScripts(CliExecFn fn, void* exec_ctx) {
  // a kill switch raised since the last pass: nothing queued, sleeping or armed
  // survives it. Applied here, never inside run(), so a script that switches
  // the fleet off cannot pull the slot out from under its own execution.
  if (cancel_pending) {
    cancel_pending = false;
    runner.abortPending();
    memset(sched, 0, sizeof(sched));
    sched_count = 0;
    // queued + awaiting acknowledgements die with the fleet too (today a due
    // ack survived `fleet off`; that inconsistency is closed here)
    memset(replies, 0, sizeof(replies));
    reply_count = 0;
  }

  // scheduled scripts that have come due move to the run queue; one that
  // cannot fit waits in the store for the next pass (no drops)
  if (sched_count > 0 && time_fn != NULL) {
    uint32_t now = time_fn(time_ctx);
    for (int i = 0; i < sched_count;) {
      if ((int32_t)(now - sched[i].due_epoch) < 0) { i++; continue; }
      if (!runner.enqueueValidated(sched[i].text, sched[i].key, sched[i].ack,
                                   sched[i].body_off, sched[i].chan_secret,
                                   sched[i].chan_hash, sched[i].radio_profile,
                                   sched[i].reply_scope)) {
        break;   // run queue full: keep the script armed, retry next pass
      }
      memmove(&sched[i], &sched[i + 1], (sched_count - i - 1) * sizeof(sched[0]));
      memset(&sched[sched_count - 1], 0, sizeof(sched[0]));
      sched_count--;
    }
  }

  // one script per pass, the same cadence the filter's drain had; the ack, if
  // any, is scheduled from the finished script's own result
  CliRunResult res;
  memset(&res, 0, sizeof(res));
  if (runner.run(fn, exec_ctx, &res)) {
    scheduleAckIfNeeded(res);
  }

  serviceReplies();
}

int FleetManager::getAwaitingCount() const {
  int n = 0;
  for (int i = 0; i < reply_count; i++) {
    if (replies[i].awaiting) n++;
  }
  return n;
}

void FleetManager::removeReply(int idx) {
  memmove(&replies[idx], &replies[idx + 1], (reply_count - idx - 1) * sizeof(replies[0]));
  memset(&replies[reply_count - 1], 0, sizeof(replies[0]));
  reply_count--;
}

// The room the reply body may use: the datagram's data limit less the
// group-text header and the "<name>: " prefix the sender puts in front of it.
size_t FleetManager::replyRoom(const char* name) const {
  size_t overhead = FLEET_REPLY_HEADER_LEN + FLEET_REPLY_NAME_PREFIX_LEN + strlen(name);
  return overhead < FLEET_REPLY_DATA_MAX ? FLEET_REPLY_DATA_MAX - overhead : 0;
}

void FleetManager::serviceReplies() {
  for (int i = 0; i < reply_count;) {
    FleetReply& r = replies[i];
    // signed difference: the deadline is at most one jitter window (or retry
    // window/backoff) away, so it only wraps when millis() itself does
    if ((int32_t)(millis() - r.deadline_ms) < 0) { i++; continue; }

    if (!r.awaiting) {
      // First attempt: freeze the node name, and with it the room the body is
      // cut to. The byte-identical resend must compose the same packet, and
      // the live name would otherwise cut the body differently — a different
      // packet, and the retry would show up twice.
      const char* name = name_fn ? name_fn(name_ctx) : "";
      strncpy(r.sender_name, name, sizeof(r.sender_name) - 1);
      r.sender_name[sizeof(r.sender_name) - 1] = 0;
    }

    // The reply is cut to the room the frozen name leaves of the packet, so
    // the acknowledgement always fits one datagram and the cut is marked,
    // never silent. The job key line comes first and is never the part that
    // is cut: it identifies the reply.
    char body_buf[FLEET_CLI_KEY_LEN + 1 + FLEET_REPLY_SUMMARY_LEN];   // "<key>\n<summary>"
    CliBuf body(body_buf, sizeof(body_buf));
    body.add("%s\n", r.key);
    size_t room = replyRoom(r.sender_name);
    body.addCut(r.summary, room > body.len() ? room - body.len() : 0);

    if (r.awaiting) {
      // window elapsed with no repeater heard repeating the reply: one
      // byte-identical resend. Same ts, same name, same body => same packet
      // hash, so every node that already relayed attempt 1 suppresses this
      // copy — no duplicate on air.
      if (send_fn == NULL) {
        removeReply(i);
        continue;
      }
      bool sent = send_fn(send_ctx, r.chan_secret, r.chan_hash, r.tx_ts, r.sender_name,
                           body.c_str(), r.radio_profile, r.reply_scope, NULL);
      if (!sent) {
        // packet pool refused the retry: it was not sent, so retain the slot and
        // try again after the same bounded backoff as an initial-send refusal
        if (++r.send_attempts >= FLEET_ACK_SEND_MAX_ATTEMPTS) {
          removeReply(i);   // the first copy already went out: drop the pending entry
          continue;
        }
        r.deadline_ms = millis() + FLEET_ACK_RETRY_BACKOFF_MS;
        i++;
        continue;
      }
      reply_retries++;   // the miss count: the first attempt drew no repeat
      removeReply(i);
      continue;
    }

    // first attempt: stamp it now, remember the ts and hash for a possible retry
    if (send_fn == NULL) {
      removeReply(i);
      continue;
    }
    uint32_t ts = time_fn ? time_fn(time_ctx) : 0;
    uint8_t hash[MAX_HASH_SIZE];
    bool sent = send_fn(send_ctx, r.chan_secret, r.chan_hash, ts, r.sender_name,
                         body.c_str(), r.radio_profile, r.reply_scope, hash);
    if (!sent) {
      // packet pool refused the send: no attempt used, try again shortly. The
      // attempts are capped: a reply that can never be sent must not hold its
      // store slot forever (two of them would block every later ack).
      if (++r.send_attempts >= FLEET_ACK_SEND_MAX_ATTEMPTS) {
        removeReply(i);
        runner.noteRefused();   // the acknowledgement was dropped
        continue;
      }
      r.deadline_ms = millis() + FLEET_ACK_RETRY_BACKOFF_MS;
      i++;
      continue;
    }
    if (!FLEET_ACK_RETRY) {   // off switch: today's fire-and-forget
      removeReply(i);
      continue;
    }
    r.tx_ts = ts;
    memcpy(r.pkt_hash, hash, MAX_HASH_SIZE);
    r.awaiting = 1;
    r.deadline_ms = millis() + FLEET_ACK_REPEAT_WINDOW_MS;
    i++;
  }
}

void FleetManager::onHeardPacket(const mesh::Packet* packet) {
  if (!enabled || reply_count == 0) return;   // cheap gate: no SHA in the common case
  // a repeat can only arrive via a repeater's relay, which appends a path hash;
  // a zero-hop mirror/bridge echo of the raw bytes is not a repeat
  if (packet->getPathHashCount() == 0) return;

  // calculatePacketHash() covers payload type + payload (path excluded), so the
  // origin's outbound copy and any hop's rebroadcast hash identically; a
  // foreign reply differs in payload. The 8-byte SHA-256 prefix makes a false
  // positive negligible.
  uint8_t hash[MAX_HASH_SIZE];
  packet->calculatePacketHash(hash);
  for (int i = 0; i < reply_count; i++) {
    if (replies[i].awaiting && memcmp(replies[i].pkt_hash, hash, MAX_HASH_SIZE) == 0) {
      removeReply(i);   // confirmed: a repeater relayed our reply
      return;
    }
  }
}

bool FleetManager::sendAlert(const char* body) {
  if (!enabled || psk_len == 0 || send_fn == NULL) return false;
  uint32_t ts = time_fn ? time_fn(time_ctx) : 0;
  const char* name = name_fn ? name_fn(name_ctx) : "";
  // unsolicited alerts are locally originated: primary profile, and no request
  // to mirror, so the default scope
  return send_fn(send_ctx, psk, chan_hash, ts, name, body,
                 RADIO_PROFILE_PRIMARY, defaultReplyScope(), NULL);   // one-shot: no retry
}

// ---------------------------------------------------------------- relay side

bool FleetManager::checkForward(const mesh::Packet* packet) {
  // true = "let the battery gate decide" (not an allow). False = fleet-channel
  // group traffic: the gate is never consulted, so it never counts the packet
  // as a battery drop and the packet relays even while suspended.
  if (!enabled || psk_len == 0) return true;
  uint8_t type = packet->getPayloadType();
  if (type != PAYLOAD_TYPE_GRP_TXT && type != PAYLOAD_TYPE_GRP_DATA) return true;
  // payload[0] of a group packet IS the on-air channel hash (Mesh.cpp reads it
  // at offset 0): a cheap pre-filter only. Colliding channels share it, so the
  // exemption is the recorded MAC-verified packet, identified by content hash
  // (path-independent, the same identity the core dedupes on).
  if (!auth_valid || packet->payload_len < 1 || packet->payload[0] != chan_hash) return true;
  uint8_t hash[MAX_HASH_SIZE];
  packet->calculatePacketHash(hash);
  return memcmp(hash, auth_hash, sizeof(hash)) != 0;
}

// ---------------------------------------------------------------- channels

int FleetManager::appendChannelByHash(const uint8_t* hash, mesh::GroupChannel dest[],
                                      int max_matches, int filled) {
  if (!enabled || psk_len == 0) return 0;
  if (chan_hash == hash[0] && filled >= max_matches) {
    // core offers at most max_matches candidate keys per on-air hash, and the
    // filter's channel store is offered first. When it filled them all, the
    // fleet channel is never tried: its traffic is not decrypted, so no script
    // can arrive. Counted, so the operator sees it instead of a fleet that
    // silently stopped working.
    crowded_out++;
    return 0;
  }
  return appendKeyedChannel(hash, psk, chan_hash, dest, max_matches, filled);
}

// ---------------------------------------------------------------- persistence

// Validate a record without touching the live manager: format-level checks
// only (magic, version, CRC, the field ranges this firmware writes). Value
// clamping happens in load() — an out-of-range tag_count is clamped and its
// valid prefix kept, per the fail-soft rule for string arrays.
static bool fleetValidateRecord(const FleetCfgRecord& rec) {
  if (memcmp(rec.magic, FLEET_CFG_MAGIC, 4) != 0) return false;
  if (rec.version != FLEET_CFG_VERSION) return false;
  if (rec.enabled > 1) return false;
  if (rec.psk_len != 0 && rec.psk_len != 16 && rec.psk_len != 32) return false;
  return true;
}

// --- staged save callbacks -------------------------------------------------

static bool fleetWriteFile(File& f, void* ctx) {
  const FleetManager& fleet = *(const FleetManager*)ctx;
  FleetCfgRecord rec;
  memset(&rec, 0, sizeof(rec));
  memcpy(rec.magic, FLEET_CFG_MAGIC, 4);
  rec.version = FLEET_CFG_VERSION;
  rec.enabled = fleet.isEnabled() ? 1 : 0;
  rec.psk_len = fleet.getChanSecretLen();
  memcpy(rec.psk, fleet.getChanSecret(), sizeof(rec.psk));
  rec.tag_count = (uint8_t)fleet.getTagCount();
  for (int i = 0; i < fleet.getTagCount(); i++) {
    strcpy(rec.tags[i], fleet.getTag(i));   // live tags are validated, NUL-terminated
  }
  rec.reply_window_ms = fleet.getReplyWindowMs();

  // record + trailing CRC-16 (LE) over the payload
  uint8_t buf[FLEET_CFG_RECORD_BYTES];
  memcpy(buf, &rec, FLEET_CFG_PAYLOAD_BYTES);
  uint16_t crc = crc16_ccitt(buf, FLEET_CFG_PAYLOAD_BYTES);
  memcpy(&buf[FLEET_CFG_PAYLOAD_BYTES], &crc, 2);
  return f.write(buf, FLEET_CFG_RECORD_BYTES) == FLEET_CFG_RECORD_BYTES;
}

static bool fleetValidateFile(File& f, void* ctx) {
  (void)ctx;
  uint8_t buf[FLEET_CFG_RECORD_BYTES];
  if (f.read(buf, FLEET_CFG_RECORD_BYTES) != FLEET_CFG_RECORD_BYTES) return false;
  uint16_t stored, computed;
  memcpy(&stored, &buf[FLEET_CFG_PAYLOAD_BYTES], 2);
  computed = crc16_ccitt(buf, FLEET_CFG_PAYLOAD_BYTES);
  if (stored != computed) return false;
  // copy into a record before reading its fields: the file buffer has no
  // alignment guarantee, and a misaligned struct reference is undefined
  FleetCfgRecord rec;
  memcpy(&rec, buf, sizeof(rec));
  return fleetValidateRecord(rec);
}

void FleetManager::save(FILESYSTEM* fs) {
  // Staged save: scratch file, read back, keep the previous good file as a
  // backup, then promote — the same transaction every persisted config here uses.
  bool ok = saveStaged(fs, FLEET_CFG_FILE, fleetWriteFile, this,
                       fleetValidateFile, NULL, fleetValidateFile, NULL);
  if (ok) save_flag.clear();
  else save_flag.retryLater();
}

// --- unified fork-store codec (see ForkConfig.h) ---
// Fields: 1 enabled (u8), 2 channel PSK (bytes, length is psk_len),
// 3 tag (string, repeated in slot order), 4 reply window ms (u32).

bool FleetManager::forkWrite(ForkWriter& out) {
  if (!out.u8f(1, enabled ? 1 : 0)) return false;
  if (!out.bytesf(2, psk, psk_len)) return false;
  for (int i = 0; i < tag_count; i++) {
    if (!out.strf(3, tags[i], sizeof(tags[i]))) return false;
  }
  return out.u32f(4, reply_window_ms);
}

bool FleetManager::forkRead(ForkReader& in, uint32_t endPos, bool apply) {
  uint8_t enabledByte = 0;
  uint8_t pskTmp[32] = {};
  uint16_t pskLen = 0;
  char tagTmp[FLEET_MAX_TAGS][FLEET_TAG_LEN + 1] = {};
  int tagCount = 0;
  bool badTags = false;
  uint32_t replyWindow = FLEET_REPLY_WINDOW_MS;
  bool valid = true;
  while (in.position() < endPos) {
    uint16_t id;
    uint16_t len;
    if (!in.header(id, len, endPos)) return false;
    switch (id) {
      case 1:
        if (!in.take(&enabledByte, sizeof(enabledByte), len)) return false;
        break;
      case 2:
        pskLen = len;
        if (!in.takeBytes(len, pskTmp, sizeof(pskTmp))) {
          if (in.failed()) return false;
          valid = false;
        }
        break;
      case 3:
        if (badTags || tagCount >= FLEET_MAX_TAGS) {
          badTags = true;
          if (!in.skip(len)) return false;
        } else if (!in.takeString(len, tagTmp[tagCount], sizeof(tagTmp[0]))) {
          if (in.failed()) return false;
          badTags = true;   // unterminated or empty slot ends the prefix (load() rule)
        } else if (len == 0) {
          badTags = true;
        } else {
          tagCount++;
        }
        break;
      case 4:
        if (!in.take(&replyWindow, sizeof(replyWindow), len)) return false;
        break;
      default:
        if (!in.skip(len)) return false;
        break;
    }
  }
  if (in.failed()) return false;
  if (enabledByte > 1 || (pskLen != 0 && pskLen != 16 && pskLen != 32)) valid = false;
  if (!valid) {
    if (apply) resetToDefaults();
    return false;
  }
  if (apply) {
    resetToDefaults();
    enabled = (enabledByte == 1);
    psk_len = (uint8_t)pskLen;
    memcpy(psk, pskTmp, sizeof(psk));
    chan_hash = 0;
    if (psk_len > 0) mesh::Utils::sha256(&chan_hash, sizeof(chan_hash), psk, psk_len);
    for (int i = 0; i < tagCount; i++) memcpy(tags[i], tagTmp[i], sizeof(tags[i]));
    tag_count = tagCount;
    // Same fail-soft as load(): an out-of-range window keeps the default.
    if (replyWindow > 0 && replyWindow <= FLEET_REPLY_WINDOW_MAX_MS) {
      reply_window_ms = replyWindow;
    }
  }
  return true;
}

void FleetManager::load(FILESYSTEM* fs) {
  resetToDefaults();   // the file decides everything below; nothing survives from before
  save_flag.reset();   // a reload supersedes any edit still waiting to be written

  char path[64];
  PersistLoadSource src = chooseConfigToLoad(fs, FLEET_CFG_FILE, fleetValidateFile, NULL,
                                             path, sizeof(path));
  if (src == PERSIST_LOAD_NONE) return;   // nothing usable: keep the defaults
  File file = fsOpenRead(fs, path);
  if (!file) return;

  uint8_t buf[FLEET_CFG_RECORD_BYTES];
  if (file.read(buf, FLEET_CFG_RECORD_BYTES) != FLEET_CFG_RECORD_BYTES) {
    file.close();
    return;
  }
  file.close();

  uint16_t stored, computed;
  memcpy(&stored, &buf[FLEET_CFG_PAYLOAD_BYTES], 2);
  computed = crc16_ccitt(buf, FLEET_CFG_PAYLOAD_BYTES);
  if (stored != computed) return;   // chooseConfigToLoad validated it; re-verify anyway

  // copy into a record before reading its fields: the file buffer has no
  // alignment guarantee, and a misaligned struct reference is undefined
  FleetCfgRecord rec;
  memcpy(&rec, buf, sizeof(rec));
  if (!fleetValidateRecord(rec)) return;

  enabled = (rec.enabled == 1);
  psk_len = rec.psk_len;
  memcpy(psk, rec.psk, sizeof(psk));
  chan_hash = 0;
  if (psk_len > 0) {
    mesh::Utils::sha256(&chan_hash, sizeof(chan_hash), psk, psk_len);
  }

  // out-of-range tag_count clamps to the valid prefix; a slot that does not
  // terminate inside its own storage, or holds an empty string, ends the
  // prefix (fail-soft for string arrays)
  int n = rec.tag_count > FLEET_MAX_TAGS ? FLEET_MAX_TAGS : rec.tag_count;
  for (int i = 0; i < n; i++) {
    if (memchr(rec.tags[i], 0, sizeof(rec.tags[i])) == NULL) break;
    if (rec.tags[i][0] == 0) break;
    memcpy(tags[i], rec.tags[i], sizeof(rec.tags[i]));
    tag_count++;
  }

  // an out-of-range reply window means a build wrote it with different bounds:
  // fall back to the default rather than schedule replies outside it
  if (rec.reply_window_ms > 0 && rec.reply_window_ms <= FLEET_REPLY_WINDOW_MAX_MS) {
    reply_window_ms = rec.reply_window_ms;
  }

  // Loaded from the backup, so put a good canonical file back at the next
  // opportunity; the backup stays valid meanwhile.
  if (src == PERSIST_LOAD_RECOVERED) markDirty();
}
// ---------------------------------------------------------------- CLI

#define FLEET_USAGE "Err - usage: on|off|chan|tag|reply|seen|forget"
#define FLEET_TAG_USAGE "Err - usage: tag add <tag>|del <tag>|list|clear"
#define FLEET_CHAN_USAGE "Err - usage: chan set <psk-hex>|clear"

static void fleetStatus(FleetManager& fleet, char* reply) {
  // The line is built in full and then cut with the marked cut: the counters
  // are 32-bit, so a long-lived node can push the line past the CLI reply
  // bound. A silent cut would drop a counter without saying so; the marked cut
  // ends the line with "...", so the operator knows the status is incomplete.
  char line[256];
  CliBuf buf(line, sizeof(line));
  buf.add("%s, chan ", fleet.isEnabled() ? "on" : "off");
  if (fleet.hasChannel()) buf.add("h=%02X", fleet.getChanHash());
  else buf.add("-");
  buf.add(", tags %d/%d", fleet.getTagCount(), FLEET_MAX_TAGS);
  auto& s = fleet.getScripts();
  buf.add("; scripts ran:%lu dup:%lu noid:%lu refused:%lu",
          (unsigned long)s.getRan(), (unsigned long)s.getDup(),
          (unsigned long)s.getNoId(), (unsigned long)s.getRefused());
  buf.add("; pending %d/%d", s.getPendingCount(), FLEET_CLI_QUEUE_DEPTH);
  buf.add("; sched %d/%d", fleet.getSchedCount(), FLEET_SCHED_STORE);
  buf.add("; seen %d/%d", s.getSeenCount(), FLEET_CLI_SEEN_SIZE);
  buf.add("; ackq %d/%d await %d rtx %lu",
          fleet.getReplyCount(), FLEET_REPLY_STORE, fleet.getAwaitingCount(),
          (unsigned long)fleet.getReplyRetries());
  buf.add("; badline %lu", (unsigned long)s.getBadLines());
  // packets core never offered the fleet key for: a non-zero count means the
  // fleet channel is not being decrypted and no script can arrive
  buf.add("; crowded %lu", (unsigned long)fleet.getCrowdedOut());

  cliCutReply(reply, CLI_REPLY_MAX, line);
}

static void fleetTagCLI(FleetManager& fleet, char* params, char* reply) {
  char* p = params;
  char* sub = nextToken(&p);
  if (sub == NULL || strcmp(sub, "list") == 0) {
    if (sub != NULL && !cliNoExtra(p, reply, FLEET_TAG_USAGE)) return;
    if (fleet.getTagCount() == 0) {
      strcpy(reply, "tags: (none) - broadcast scripts only");
      return;
    }
    CliBuf buf(reply, CLI_REPLY_MAX);
    buf.addStr("tags:");
    for (int i = 0; i < fleet.getTagCount(); i++) {
      buf.add(" %s", fleet.getTag(i));
    }
  } else if (strcmp(sub, "add") == 0) {
    char* tag = nextToken(&p);
    if (tag == NULL || !cliNoExtra(p, reply, FLEET_TAG_USAGE)) {
      strcpy(reply, FLEET_TAG_USAGE);
      return;
    }
    if (!cliValidToken(tag, FLEET_TAG_LEN)) {
      snprintf(reply, CLI_REPLY_MAX, "Err - tag must be 1..%d chars of [A-Za-z0-9._-]",
               FLEET_TAG_LEN);
      return;
    }
    if (fleet.hasTag(tag)) {   // duplicate: no-op success
      snprintf(reply, CLI_REPLY_MAX, "OK - tag %s already set (%d/%d)",
               tag, fleet.getTagCount(), FLEET_MAX_TAGS);
      return;
    }
    if (!fleet.addTag(tag)) {   // cap reached (charset was validated above)
      snprintf(reply, CLI_REPLY_MAX, "Err - tag store full (%d/%d)",
               fleet.getTagCount(), FLEET_MAX_TAGS);
      return;
    }
    snprintf(reply, CLI_REPLY_MAX, "OK - tag %s added (%d/%d)",
             tag, fleet.getTagCount(), FLEET_MAX_TAGS);
  } else if (strcmp(sub, "del") == 0) {
    char* tag = nextToken(&p);
    if (tag == NULL || !cliNoExtra(p, reply, FLEET_TAG_USAGE)) {
      strcpy(reply, FLEET_TAG_USAGE);
      return;
    }
    if (fleet.delTag(tag)) snprintf(reply, CLI_REPLY_MAX, "OK - tag %s deleted", tag);
    else snprintf(reply, CLI_REPLY_MAX, "Err - tag %s not set", tag);
  } else if (strcmp(sub, "clear") == 0) {
    if (!cliNoExtra(p, reply, FLEET_TAG_USAGE)) return;
    fleet.clearTags();
    strcpy(reply, "OK - tags cleared");
  } else {
    strcpy(reply, FLEET_TAG_USAGE);
  }
}

static void fleetChanCLI(FleetManager& fleet, char* params, char* reply) {
  char* p = params;
  char* sub = nextToken(&p);
  if (sub == NULL) {
    strcpy(reply, FLEET_CHAN_USAGE);
  } else if (strcmp(sub, "set") == 0) {
    char* psk = nextToken(&p);
    if (psk == NULL || !cliNoExtra(p, reply, FLEET_CHAN_USAGE)) {
      strcpy(reply, FLEET_CHAN_USAGE);
      return;
    }
    if (!fleet.setChannel(psk)) {
      strcpy(reply, "Err - psk must be 32 or 64 hex chars");
      return;
    }
    // never echo the psk itself; the hash is what the operator compares
    // against a companion's channel info
    snprintf(reply, CLI_REPLY_MAX, "OK - fleet channel set h=%02X (PSK holder = admin)",
             fleet.getChanHash());
  } else if (strcmp(sub, "clear") == 0) {
    if (!cliNoExtra(p, reply, FLEET_CHAN_USAGE)) return;
    fleet.clearChannel();
    strcpy(reply, "OK - fleet channel cleared");
  } else {
    strcpy(reply, FLEET_CHAN_USAGE);
  }
}

// `fleet reply ...` — the !ack jitter window, node-side tuning for dense fleets
static void fleetReplyCLI(FleetManager& fleet, char* params, char* reply) {
  char* p = params;
  char* tok = nextToken(&p);
  if (tok == NULL) {
    if (!cliNoExtra(p, reply, "Err - usage: reply [<secs>]")) return;
    snprintf(reply, CLI_REPLY_MAX, "reply window %lus",
             (unsigned long)(fleet.getReplyWindowMs() / 1000));
    return;
  }
  long v;
  if (!parseIntRange(tok, 1, FLEET_REPLY_WINDOW_MAX_MS / 1000, &v)) {
    snprintf(reply, CLI_REPLY_MAX, "Err - reply window must be 1..%d seconds",
             (int)(FLEET_REPLY_WINDOW_MAX_MS / 1000));
    return;
  }
  if (!cliNoExtra(p, reply, "Err - usage: reply [<secs>]")) return;
  fleet.setReplyWindowMs((uint32_t)v * 1000);
  snprintf(reply, CLI_REPLY_MAX, "OK - reply window %lds", v);
}

// `fleet seen/forget` — the seen-table levers, same replies as the filter's
// `filter cli` namespace they came from. Hashes stay internal: every lookup
// and reply names the key string the operator chose.
static void fleetSeenCLI(FleetManager& fleet, const char* sub, char* params, char* reply) {
  char* p = params;
  auto& s = fleet.getScripts();
  if (strcmp(sub, "seen") == 0) {
    char* key = nextToken(&p);
    if (key == NULL) {
      if (!cliNoExtra(p, reply, "Err - usage: seen [<key>]")) return;
      snprintf(reply, CLI_REPLY_MAX, "seen %d/%d", s.getSeenCount(), FLEET_CLI_SEEN_SIZE);
    } else {
      if (!cliNoExtra(p, reply, "Err - usage: seen [<key>]")) return;
      if (s.keySeen(key)) snprintf(reply, CLI_REPLY_MAX, "OK - key %s seen", key);
      else snprintf(reply, CLI_REPLY_MAX, "Err - key %s not seen", key);
    }
  } else if (strcmp(sub, "forget") == 0) {
    char* key = nextToken(&p);
    if (key == NULL) { strcpy(reply, "Err - usage: forget <key>|all"); return; }
    if (!cliNoExtra(p, reply, "Err - usage: forget <key>|all")) return;
    if (strcmp(key, "all") == 0) {
      s.forgetAll();
      strcpy(reply, "OK - seen table cleared");
    } else if (s.forgetKey(key)) {
      strcpy(reply, "OK - key forgotten");
    } else {
      strcpy(reply, "Err - key not seen");
    }
  } else {
    strcpy(reply, "Err - usage: seen [<key>]|forget <key>|all");
  }
}

void fleetCLI(FleetManager& fleet, const char* command, char* reply) {
  // An oversized command is refused whole rather than acted on as a prefix, and
  // unbalanced quotes are an error rather than a silent misparse. Both are
  // checked before anything is touched.
  char scratch[MAX_PACKET_PAYLOAD + 1];
  if (!cliPrepare(command, scratch, sizeof(scratch), reply)) return;
  char* p = scratch;
  char* cmd = nextToken(&p);

  if (cmd == NULL) {
    if (!cliNoExtra(p, reply, FLEET_USAGE)) return;
    fleetStatus(fleet, reply);
  } else if (strcmp(cmd, "on") == 0) {
    if (!cliNoExtra(p, reply, FLEET_USAGE)) return;
    fleet.setEnabled(true);
    strcpy(reply, "OK - fleet on");
  } else if (strcmp(cmd, "off") == 0) {
    if (!cliNoExtra(p, reply, FLEET_USAGE)) return;
    fleet.setEnabled(false);
    strcpy(reply, "OK - fleet off");
  } else if (strcmp(cmd, "chan") == 0) {
    fleetChanCLI(fleet, p, reply);
  } else if (strcmp(cmd, "tag") == 0) {
    fleetTagCLI(fleet, p, reply);
  } else if (strcmp(cmd, "reply") == 0) {
    fleetReplyCLI(fleet, p, reply);
  } else if (strcmp(cmd, "seen") == 0 || strcmp(cmd, "forget") == 0) {
    fleetSeenCLI(fleet, cmd, p, reply);
  } else {
    strcpy(reply, FLEET_USAGE);
  }
}
