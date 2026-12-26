#include "MyMesh.h"
#include <helpers/PowerProfile.h>
#include <algorithm>
#include <helpers/sensors/LPPDataHelpers.h>
#include <helpers/UTF8Helpers.h>

/* ------------------------------ Config -------------------------------- */

#ifndef LORA_FREQ
  #define LORA_FREQ 915.0
#endif
#ifndef LORA_BW
  #define LORA_BW 250
#endif
#ifndef LORA_SF
  #define LORA_SF 10
#endif
#ifndef LORA_CR
  #define LORA_CR 5
#endif
#ifndef LORA_TX_POWER
  #define LORA_TX_POWER 20
#endif

#ifndef ADVERT_NAME
  #define ADVERT_NAME "repeater"
#endif
#ifndef ADVERT_LAT
  #define ADVERT_LAT 0.0
#endif
#ifndef ADVERT_LON
  #define ADVERT_LON 0.0
#endif

#ifndef ADMIN_PASSWORD
  #define ADMIN_PASSWORD "password"
#endif

#ifndef SERVER_RESPONSE_DELAY
  #define SERVER_RESPONSE_DELAY 300
#endif

#ifndef TXT_ACK_DELAY
  #define TXT_ACK_DELAY 200
#endif

#ifndef SENSOR_READ_INTERVAL_SECS
  #define SENSOR_READ_INTERVAL_SECS  60
#endif

#ifndef TELEM_SUBSCRIBE_MAX_SECS
  #define TELEM_SUBSCRIBE_MAX_SECS  3600
#endif

#define FIRMWARE_VER_LEVEL       2

#define REQ_TYPE_GET_STATUS         0x01 // same as _GET_STATS
#define REQ_TYPE_KEEP_ALIVE         0x02
#define REQ_TYPE_GET_TELEMETRY_DATA 0x03
#define REQ_TYPE_GET_ACCESS_LIST    0x05
#define REQ_TYPE_GET_NEIGHBOURS     0x06
#define REQ_TYPE_GET_OWNER_INFO     0x07     // FIRMWARE_VER_LEVEL >= 2
// Fork-private: upstream's REQ types live in 0x01..0x09 (0x08 is 'subscribe').
#define REQ_TYPE_OTA                0xA0     // OTA ops (admin only)

#define REQ_TYPE_SUBSCRIBE           0x08
#define REQ_TYPE_UNSUBSCRIBE         0x09

#define RESP_SERVER_LOGIN_OK        0 // response to ANON_REQ

#define ANON_REQ_TYPE_REGIONS      0x01
#define ANON_REQ_TYPE_OWNER        0x02
#define ANON_REQ_TYPE_BASIC        0x03   // just remote clock

#define CLI_REPLY_DELAY_MILLIS      600

#define LAZY_CONTACTS_WRITE_DELAY    5000

void MyMesh::putNeighbour(const mesh::Identity &id, uint32_t timestamp, float snr) {
#if MAX_NEIGHBOURS // check if neighbours enabled
  // find existing neighbour, else use least recently updated
  uint32_t oldest_timestamp = 0xFFFFFFFF;
  NeighbourInfo *neighbour = &neighbours[0];
  for (int i = 0; i < MAX_NEIGHBOURS; i++) {
    // if neighbour already known, we should update it
    if (id.matches(neighbours[i].id)) {
      neighbour = &neighbours[i];
      break;
    }

    // otherwise we should update the least recently updated neighbour
    if (neighbours[i].heard_timestamp < oldest_timestamp) {
      neighbour = &neighbours[i];
      oldest_timestamp = neighbour->heard_timestamp;
    }
  }

  // update neighbour info
  neighbour->id = id;
  neighbour->advert_timestamp = timestamp;
  neighbour->heard_timestamp = getRTCClock()->getCurrentTime();
  neighbour->snr = (int8_t)(snr * 4);
#endif
}

uint8_t MyMesh::handleLoginReq(const mesh::Identity& sender, const uint8_t* secret, uint32_t sender_timestamp, const uint8_t* data, bool is_flood) {
  ClientInfo* client = NULL;
  if (data[0] == 0) {   // blank password, just check if sender is in ACL
    client = acl.getClient(sender.pub_key, PUB_KEY_SIZE);
    if (client == NULL) {
    #if MESH_DEBUG
      MESH_DEBUG_PRINTLN("Login, sender not in ACL");
    #endif
    }
  }
  if (client == NULL) {
    uint8_t perms;
    if (strcmp((char *)data, _prefs.password) == 0) { // check for valid admin password
      perms = PERM_ACL_ADMIN;
    } else if (_prefs.ro_password[0] && strcmp((char *)data, _prefs.ro_password) == 0) { // check read-only password
      perms = PERM_ACL_READ_ONLY;
    } else if (strcmp((char *)data, _prefs.guest_password) == 0) { // check guest password
      perms = PERM_ACL_GUEST;
    } else {
#if MESH_DEBUG
      MESH_DEBUG_PRINTLN("Invalid password: %s", data);
#endif
      return 0;
    }

    bool shared_pw = perms != PERM_ACL_ADMIN;
    client = acl.putClient(sender, 0, shared_pw);  // add to contacts (if not already known)
    if (client == NULL) return 0;
    if (sender_timestamp <= client->last_timestamp) {
      MESH_DEBUG_PRINTLN("Possible login replay attack!");
      return 0;  // FATAL: client table is full -OR- replay attack
    }

    MESH_DEBUG_PRINTLN("Login success!");
    client->last_timestamp = sender_timestamp;
    if (!shared_pw || client->permissions == 0 || client->shared_login) {  // shared passwords don't change saved entries
      client->permissions &= ~PERM_ACL_ROLE_MASK;
      client->permissions |= perms;
      client->shared_login = shared_pw;
    }
    memcpy(client->shared_secret, secret, PUB_KEY_SIZE);

    if (!shared_pw) {   // keep number of FS writes to a minimum
      dirty_contacts_expiry = futureMillis(LAZY_CONTACTS_WRITE_DELAY);
    }
  }
  client->last_activity = getRTCClock()->getCurrentTime();

  if (is_flood) {
    client->out_path_len = OUT_PATH_UNKNOWN;  // need to rediscover out_path
  }

  uint32_t now = getRTCClock()->getCurrentTimeUnique();
  memcpy(reply_data, &now, 4);   // response packets always prefixed with timestamp
  reply_data[4] = RESP_SERVER_LOGIN_OK;
  reply_data[5] = 0;  // Legacy: was recommended keep-alive interval (secs / 16)
  reply_data[6] = client->isAdmin() ? 1 : 0;
  reply_data[7] = client->permissions;
  getRNG()->random(&reply_data[8], 4);   // random blob to help packet-hash uniqueness
  reply_data[12] = FIRMWARE_VER_LEVEL;  // New field

  return 13;  // reply length
}

uint8_t MyMesh::handleAnonRegionsReq(const mesh::Identity& sender, uint32_t sender_timestamp, const uint8_t* data) {
  if (anon_limiter.allow(rtc_clock.getCurrentTime())) {
    // request data has: {reply-path-len}{reply-path}
    reply_path_len = *data++;
    if (!mesh::Packet::isValidPathLen(reply_path_len)) return 0;  // reject - bad encoding

    mesh::Packet::writePath(reply_path, data, reply_path_len);
    // data += (uint8_t)reply_path_len * reply_path_hash_size;

    memcpy(reply_data, &sender_timestamp, 4);   // prefix with sender_timestamp, like a tag
    uint32_t now = getRTCClock()->getCurrentTime();
    memcpy(&reply_data[4], &now, 4);     // include our clock (for easy clock sync, and packet hash uniqueness)

    return 8 + region_map.exportNamesTo((char *) &reply_data[8], sizeof(reply_data) - 12, REGION_DENY_FLOOD);   // reply length
  }
  return 0;
}

uint8_t MyMesh::handleAnonOwnerReq(const mesh::Identity& sender, uint32_t sender_timestamp, const uint8_t* data) {
  if (anon_limiter.allow(rtc_clock.getCurrentTime())) {
    // request data has: {reply-path-len}{reply-path}
    reply_path_len = *data++;
    if (!mesh::Packet::isValidPathLen(reply_path_len)) return 0;  // reject - bad encoding

    mesh::Packet::writePath(reply_path, data, reply_path_len);
    // data += (uint8_t)reply_path_len * reply_path_hash_size;

    memcpy(reply_data, &sender_timestamp, 4);   // prefix with sender_timestamp, like a tag
    uint32_t now = getRTCClock()->getCurrentTime();
    memcpy(&reply_data[4], &now, 4);     // include our clock (for easy clock sync, and packet hash uniqueness)
    sprintf((char *) &reply_data[8], "%s\n%s", _prefs.node_name, _prefs.owner_info);

    return 8 + strlen((char *) &reply_data[8]);   // reply length
  }
  return 0;
}

uint8_t MyMesh::handleAnonClockReq(const mesh::Identity& sender, uint32_t sender_timestamp, const uint8_t* data) {
  if (anon_limiter.allow(rtc_clock.getCurrentTime())) {
    // request data has: {reply-path-len}{reply-path}
    reply_path_len = *data++;
    if (!mesh::Packet::isValidPathLen(reply_path_len)) return 0;  // reject - bad encoding

    mesh::Packet::writePath(reply_path, data, reply_path_len);
    // data += (uint8_t)reply_path_len * reply_path_hash_size;

    memcpy(reply_data, &sender_timestamp, 4);   // prefix with sender_timestamp, like a tag
    uint32_t now = getRTCClock()->getCurrentTime();
    memcpy(&reply_data[4], &now, 4);     // include our clock (for easy clock sync, and packet hash uniqueness)
    reply_data[8] = 0;  // features
#ifdef WITH_RS232_BRIDGE
    reply_data[8] |= 0x01;  // is bridge, type UART
#elif WITH_ESPNOW_BRIDGE
    reply_data[8] |= 0x03;  // is bridge, type ESP-NOW
#endif
    if (_prefs.disable_fwd) {   // is this repeater currently disabled
      reply_data[8] |= 0x80;  // is disabled
    }
    // TODO:  add some kind of moving-window utilisation metric, so can query 'how busy' is this repeater
    return 9;   // reply length
  }
  return 0;
}

/* --------------------- Cayenne LPP helpers ----------------------------*/

static float findTelemValue(const uint8_t* buf, uint8_t size, uint8_t channel, uint8_t type, float def_value) {
  uint8_t i = 0;

  while (i + 2 < size) {
    // Get channel #
    uint8_t ch = buf[i++];
    // Get data type
    uint8_t t = buf[i++];
    uint8_t sz = LPPData::getDataSize(t);

    if (ch == channel && t == type) {
      return LPPData::getFloat(&buf[i], sz, LPPData::getMultiplier(t), LPPData::isSigned(t));
    }
    i += sz;  // skip
  }
  return def_value;   // not found
}

/* ------------------ end Cayenne LPP helpers ----------------------*/

bool MyMesh::telemHasChanged(ClientInfo* c) {
  auto buf = telemetry.getBuffer();
  uint8_t size = telemetry.getSize();
  uint8_t i = 0;
  bool changed = false;

  while (i + 2 < c->extra.sensor.min_deltas_len) {
    uint8_t ch = c->extra.sensor.min_deltas[i];    // Get channel #
    uint8_t t = c->extra.sensor.min_deltas[i + 1];     // Get data type
    uint8_t sz = LPPData::getDataSize(t);

    float min_delta = LPPData::getFloat(&c->extra.sensor.min_deltas[i + 2], sz, LPPData::getMultiplier(t), LPPData::isSigned(t));
    float pv = LPPData::getFloat(&c->extra.sensor.prev_telem[i + 2], sz, LPPData::getMultiplier(t), LPPData::isSigned(t));

    float v = findTelemValue(buf, size, ch, t, 0.0f);
    if (abs(v - pv) > min_delta) changed = true;   // Yes, has changed

    i += 2 + sz;  // skip
  }
  if (changed) {
    // take snapshot of all _monitored_ telem values, for next cycle
    i = 0;
    while (i + 2 < c->extra.sensor.min_deltas_len) {
      uint8_t ch = c->extra.sensor.min_deltas[i];    // Get channel #
      uint8_t t = c->extra.sensor.min_deltas[i + 1];     // Get data type
      uint8_t sz = LPPData::getDataSize(t);

      c->extra.sensor.prev_telem[i] = ch;
      c->extra.sensor.prev_telem[i + 1] = t;

      float v = findTelemValue(buf, size, ch, t, 0.0f);
      LPPData::putFloat(&c->extra.sensor.prev_telem[i + 2], v, sz, LPPData::getMultiplier(t), LPPData::isSigned(t));

      i += 2 + sz;  // skip
    }
  }
  return changed;
}

int MyMesh::handleRequest(ClientInfo *sender, uint32_t sender_timestamp, uint8_t *payload, size_t payload_len) {
  // uint32_t now = getRTCClock()->getCurrentTimeUnique();
  // memcpy(reply_data, &now, 4);   // response packets always prefixed with timestamp
  memcpy(reply_data, &sender_timestamp, 4); // reflect sender_timestamp back in response packet (kind of like a 'tag')

  if (payload_len >= 2 && payload[0] == REQ_TYPE_OTA && sender->isAdmin()) {  // OTA ops
    // The companion zero-pads the reply plaintext to a 16-byte block, so the
    // frame carries its own length: [REQ_TYPE_OTA][frame_len][frame…]. Anything
    // after frame_len bytes of frame is padding.
    const uint8_t flen = payload[1];
    if (payload_len < (size_t)2 + flen) return 0;   // truncated: no reply
    uint8_t report[OTA_REPORT_MAX];
    size_t rlen = ota.onFrame(payload + 2, flen, report, sizeof(report));
    if (rlen == 0) return 0;   // non-ask op (or nothing accepted): no response, like any unknown REQ
    memcpy(&reply_data[4], report, rlen);
    return 4 + (int)rlen;
  }

  if (payload[0] == REQ_TYPE_GET_STATUS) {  // guests can also access this now
    RepeaterStats stats;
    stats.batt_milli_volts = board.getBattMilliVolts();
    stats.curr_tx_queue_len = _mgr->getOutboundTotal();
    stats.noise_floor = (int16_t)_radio->getNoiseFloor();
    stats.last_rssi = (int16_t)radio_driver.getLastRSSI();
    stats.n_packets_recv = radio_driver.getPacketsRecv();
    stats.n_packets_sent = radio_driver.getPacketsSent();
    stats.total_air_time_secs = getTotalAirTime() / 1000;
    stats.total_up_time_secs = uptime_millis / 1000;
    stats.n_sent_flood = getNumSentFlood();
    stats.n_sent_direct = getNumSentDirect();
    stats.n_recv_flood = getNumRecvFlood();
    stats.n_recv_direct = getNumRecvDirect();
    stats.err_events = _err_flags;
    stats.last_snr = (int16_t)(radio_driver.getLastSNR() * 4);
    stats.n_direct_dups = std::min<uint32_t>(((SimpleMeshTables *)getTables())->getNumDirectDups(), 0xFFFF);
    stats.n_flood_dups = std::min<uint32_t>(((SimpleMeshTables *)getTables())->getNumFloodDups(), 0xFFFF);
    stats.total_rx_air_time_secs = getReceiveAirTime() / 1000;
    stats.n_recv_errors = radio_driver.getPacketsRecvErrors();
    memcpy(&reply_data[4], &stats, sizeof(stats));

    return 4 + sizeof(stats); //  reply_len
  }
  if (payload[0] == REQ_TYPE_GET_TELEMETRY_DATA) {
    uint8_t perm_mask = ~(payload[1]); // NEW: first reserved byte (of 4), is now inverse mask to apply to permissions

    telemetry.reset();
    telemetry.addVoltage(TELEM_CHANNEL_SELF, (float)board.getBattMilliVolts() / 1000.0f);

    // query other sensors -- target specific
    if ((sender->permissions & PERM_ACL_ROLE_MASK) == PERM_ACL_GUEST) {
      perm_mask = 0x00;  // just base telemetry allowed
    }
    sensors.querySensors(perm_mask, telemetry);

	// This default temperature will be overridden by external sensors (if any)
    float temperature = board.getMCUTemperature();
    if(!isnan(temperature)) { // Supported boards with built-in temperature sensor. ESP32-C3 may return NAN
      telemetry.addTemperature(TELEM_CHANNEL_SELF, temperature); // Built-in MCU Temperature
    }

    uint8_t tlen = telemetry.getSize();
    memcpy(&reply_data[4], telemetry.getBuffer(), tlen);
    return 4 + tlen; // reply_len
  }
  if (payload[0] == REQ_TYPE_GET_ACCESS_LIST && sender->isAdmin()) {
    uint8_t res1 = payload[1];   // reserved for future  (extra query params)
    uint8_t res2 = payload[2];
    if (res1 == 0 && res2 == 0) {
      uint8_t ofs = 4;
      for (int i = 0; i < acl.getNumClients() && ofs + 7 <= sizeof(reply_data) - 4; i++) {
        auto c = acl.getClientByIdx(i);
        if (c->permissions == 0) continue;  // skip deleted entries
        memcpy(&reply_data[ofs], c->id.pub_key, 6); ofs += 6;  // just 6-byte pub_key prefix
        reply_data[ofs++] = c->permissions;
      }
      return ofs;
    }
  }
  if (payload[0] == REQ_TYPE_GET_NEIGHBOURS) {
    uint8_t request_version = payload[1];
    if (request_version == 0) {

      // reply data offset (after response sender_timestamp/tag)
      int reply_offset = 4;

      // get request params
      uint8_t count = payload[2]; // how many neighbours to fetch (0-255)
      uint16_t offset;
      memcpy(&offset, &payload[3], 2); // offset from start of neighbours list (0-65535)
      uint8_t order_by = payload[5]; // how to order neighbours. 0=newest_to_oldest, 1=oldest_to_newest, 2=strongest_to_weakest, 3=weakest_to_strongest
      uint8_t pubkey_prefix_length = payload[6]; // how many bytes of neighbour pub key we want
      // we also send a 4 byte random blob in payload[7...10] to help packet uniqueness

      MESH_DEBUG_PRINTLN("REQ_TYPE_GET_NEIGHBOURS count=%d, offset=%d, order_by=%d, pubkey_prefix_length=%d", count, offset, order_by, pubkey_prefix_length);

      // clamp pub key prefix length to max pub key length
      if(pubkey_prefix_length > PUB_KEY_SIZE){
        pubkey_prefix_length = PUB_KEY_SIZE;
        MESH_DEBUG_PRINTLN("REQ_TYPE_GET_NEIGHBOURS invalid pubkey_prefix_length=%d clamping to %d", pubkey_prefix_length, PUB_KEY_SIZE);
      }

      // create copy of neighbours list, skipping empty entries so we can sort it separately from main list
      int16_t neighbours_count = 0;
#if MAX_NEIGHBOURS
      NeighbourInfo* sorted_neighbours[MAX_NEIGHBOURS];
      for (int i = 0; i < MAX_NEIGHBOURS; i++) {
        auto neighbour = &neighbours[i];
        if (neighbour->heard_timestamp > 0) {
          sorted_neighbours[neighbours_count] = neighbour;
          neighbours_count++;
        }
      }

      // sort neighbours based on order
      if (order_by == 0) {
        // sort by newest to oldest
        MESH_DEBUG_PRINTLN("REQ_TYPE_GET_NEIGHBOURS sorting newest to oldest");
        std::sort(sorted_neighbours, sorted_neighbours + neighbours_count, [](const NeighbourInfo* a, const NeighbourInfo* b) {
          return a->heard_timestamp > b->heard_timestamp; // desc
        });
      } else if (order_by == 1) {
        // sort by oldest to newest
        MESH_DEBUG_PRINTLN("REQ_TYPE_GET_NEIGHBOURS sorting oldest to newest");
        std::sort(sorted_neighbours, sorted_neighbours + neighbours_count, [](const NeighbourInfo* a, const NeighbourInfo* b) {
          return a->heard_timestamp < b->heard_timestamp; // asc
        });
      } else if (order_by == 2) {
        // sort by strongest to weakest
        MESH_DEBUG_PRINTLN("REQ_TYPE_GET_NEIGHBOURS sorting strongest to weakest");
        std::sort(sorted_neighbours, sorted_neighbours + neighbours_count, [](const NeighbourInfo* a, const NeighbourInfo* b) {
          return a->snr > b->snr; // desc
        });
      } else if (order_by == 3) {
        // sort by weakest to strongest
        MESH_DEBUG_PRINTLN("REQ_TYPE_GET_NEIGHBOURS sorting weakest to strongest");
        std::sort(sorted_neighbours, sorted_neighbours + neighbours_count, [](const NeighbourInfo* a, const NeighbourInfo* b) {
          return a->snr < b->snr; // asc
        });
      }
#endif

      // build results buffer
      int results_count = 0;
      int results_offset = 0;
      uint8_t results_buffer[130];
      for(int index = 0; index < count && index + offset < neighbours_count; index++){

        // stop if we can't fit another entry in results
        int entry_size = pubkey_prefix_length + 4 + 1;
        if(results_offset + entry_size > sizeof(results_buffer)){
          MESH_DEBUG_PRINTLN("REQ_TYPE_GET_NEIGHBOURS no more entries can fit in results buffer");
          break;
        }

#if MAX_NEIGHBOURS
        // add next neighbour to results
        auto neighbour = sorted_neighbours[index + offset];
        uint32_t heard_seconds_ago = getRTCClock()->getCurrentTime() - neighbour->heard_timestamp;
        memcpy(&results_buffer[results_offset], neighbour->id.pub_key, pubkey_prefix_length); results_offset += pubkey_prefix_length;
        memcpy(&results_buffer[results_offset], &heard_seconds_ago, 4); results_offset += 4;
        memcpy(&results_buffer[results_offset], &neighbour->snr, 1); results_offset += 1;
        results_count++;
#endif

      }

      // build reply
      MESH_DEBUG_PRINTLN("REQ_TYPE_GET_NEIGHBOURS neighbours_count=%d results_count=%d", neighbours_count, results_count);
      memcpy(&reply_data[reply_offset], &neighbours_count, 2); reply_offset += 2;
      memcpy(&reply_data[reply_offset], &results_count, 2); reply_offset += 2;
      memcpy(&reply_data[reply_offset], &results_buffer, results_offset); reply_offset += results_offset;

      return reply_offset;
    }
  } else if (payload[0] == REQ_TYPE_GET_OWNER_INFO) {
    sprintf((char *) &reply_data[4], "%s\n%s\n%s", FIRMWARE_VERSION, _prefs.node_name, _prefs.owner_info);
    return 4 + strlen((char *) &reply_data[4]);
  }

  return payload_len > 0 ? handleRequest(sender, sender_timestamp, payload[0], &payload[1], payload_len - 1) : 0;
}

int MyMesh::handleRequest(ClientInfo *from, uint32_t sender_timestamp, uint8_t req_type, uint8_t *payload, size_t payload_len) {
  uint8_t perms = from->isAdmin() ? 0xFF : from->permissions;

  if (req_type == REQ_TYPE_SUBSCRIBE && payload_len >= 8 && (perms & PERM_ACL_ROLE_MASK) >= PERM_ACL_READ_ONLY) {
    memcpy(&from->extra.sensor.push_tag, &payload[0], 4);
    uint16_t timeout_secs;
    memcpy(&timeout_secs, &payload[4], 2);
    uint8_t  reserved = payload[6];
    uint8_t  min_deltas_len = payload[7];
    RegionEntry* r;
    if (recv_pkt_region && !recv_pkt_region->isWildcard()) {   // use request scope
      r = recv_pkt_region;
    } else {   // use default scope
      r = region_map.getDefaultRegion();
    }
    uint8_t reply_len;
    if (r && min_deltas_len >= 3 && min_deltas_len <= sizeof(from->extra.sensor.min_deltas)) {
      if (timeout_secs > TELEM_SUBSCRIBE_MAX_SECS) timeout_secs = TELEM_SUBSCRIBE_MAX_SECS;  // impose max
      from->extra.sensor.scope_region_id = r->id;
      from->extra.sensor.expiry_timestamp = getRTCClock()->getCurrentTime() + timeout_secs;
      from->extra.sensor.min_deltas_len = min_deltas_len;
      memcpy(from->extra.sensor.min_deltas, &payload[8], min_deltas_len);
      // reply with actual expiry seconds (we could modify/impose restriction)
      memcpy(&reply_data[4], &timeout_secs, 2);
      memset(&reply_data[6], 0, 2);  // reserved
      strcpy((char *)&reply_data[8], r ? r->name : "");  // reply with name of scope that will be used
      reply_len = 8 + strlen((char *)&reply_data[8]);
    } else {
      memset(&reply_data[4], 0, 4);  // expiry secs (0 for error)
      reply_len = 8;
    }
    return reply_len;
  }
  if (req_type == REQ_TYPE_UNSUBSCRIBE && (perms & PERM_ACL_ROLE_MASK) >= PERM_ACL_READ_ONLY) {
    from->extra.sensor.scope_region_id = 0;
    from->extra.sensor.push_tag = 0;
    from->extra.sensor.expiry_timestamp = 0;
    from->extra.sensor.min_deltas_len = 0;
    // REVISIT: maybe return some stats, eg total number of telemetry pushes since SUBSCRIBE?
    memset(&reply_data[4], 0, 8);  // success
    getRNG()->random(&reply_data[12], 2);   // just some entropy for better packet-hash uniqueness
    return 12 + 2;
  }
  return 0; // unknown command
}

mesh::Packet *MyMesh::createSelfAdvert() {
  uint8_t app_data[MAX_ADVERT_DATA_SIZE];
  uint8_t app_data_len = _cli.buildAdvertData(ADV_TYPE_REPEATER, app_data);

  return createAdvert(self_id, app_data, app_data_len);
}

File MyMesh::openAppend(const char *fname) {
#if defined(NRF52_PLATFORM) || defined(STM32_PLATFORM)
  return _fs->open(fname, FILE_O_WRITE);
#elif defined(RP2040_PLATFORM)
  return _fs->open(fname, "a");
#else
  return _fs->open(fname, "a", true);
#endif
}

static uint8_t max_loop_minimal[] =  { 0, /* 1-byte */  4, /* 2-byte */  2, /* 3-byte */  1 };
static uint8_t max_loop_moderate[] = { 0, /* 1-byte */  2, /* 2-byte */  1, /* 3-byte */  1 };
static uint8_t max_loop_strict[] =   { 0, /* 1-byte */  1, /* 2-byte */  1, /* 3-byte */  1 };

bool MyMesh::isLooped(const mesh::Packet* packet, const uint8_t max_counters[]) {
  uint8_t hash_size = packet->getPathHashSize();
  uint8_t hash_count = packet->getPathHashCount();
  uint8_t n = 0;
  const uint8_t* path = packet->path;
  while (hash_count > 0) {      // count how many times this node is already in the path
    if (self_id.isHashMatch(path, hash_size)) n++;
    hash_count--;
    path += hash_size;
  }
  return n >= max_counters[hash_size];
}

CliReplyScope MyMesh::replyScopeForRecv() {
  bool is_wildcard = recv_pkt_region != NULL && recv_pkt_region->isWildcard();
  TransportKey req_scope;
  bool req_scope_known = recv_pkt_region != NULL && !is_wildcard
                      && region_map.getTransportKeysFor(*recv_pkt_region, &req_scope, 1) > 0;
  return makeReplyScope(req_scope_known, is_wildcard, req_scope.key, !default_scope.isNull());
}

void MyMesh::sendFloodReplyOn(const CliReplyScope& reply_scope, mesh::Packet* packet,
                              uint32_t delay_millis, uint8_t path_hash_size) {
  switch (reply_scope.scope) {
    case mesh::REPLY_SCOPE_REQUEST: {
      TransportKey req_scope;
      memcpy(req_scope.key, reply_scope.key, sizeof(req_scope.key));
      sendFloodScoped(req_scope, packet, delay_millis, path_hash_size);   // reply with same scope as request
      break;
    }
    case mesh::REPLY_SCOPE_DEFAULT:
      // requester's scope is unknown: DIRECT request (no transport codes), or code matched no Region.
      // un-scoped would be dropped at hop 0 by repeaters running flood.max.unscoped=0
      sendFloodScoped(default_scope, packet, delay_millis, path_hash_size);
      break;
    case mesh::REPLY_SCOPE_NONE:
      sendFlood(packet, delay_millis, path_hash_size);  // send un-scoped
      break;
  }
}

void MyMesh::sendFloodReply(mesh::Packet* packet, unsigned long delay_millis, uint8_t path_hash_size) {
  sendFloodReplyOn(replyScopeForRecv(), packet, delay_millis, path_hash_size);
}

bool MyMesh::allowPacketForward(const mesh::Packet *packet) {
  // A policy drop is a deliberate routing decision, evaluated before the
  // battery/filter gates.
  if (!rx_forward_allowed) {
    return false;
  }
  // Fleet-channel packets bypass the battery gate (fleet.checkForward returns
  // false for them, which short-circuits before the gate is consulted, so a
  // fleet packet is never counted as a battery drop and relays even while
  // suspended); every other packet is the gate's to count and gate exactly
  // as before.
  if (fleet.checkForward(packet) && !battGate.checkForward()) return false;   // battery gate: repeating suspended (low battery)
  // est_air_ms only feeds the filter's airtime telemetry, so it is computed
  // only when a filter subfeature is active; with everything off nothing
  // about the receive path is spent on it (the value would never be read).
  const uint32_t filter_air_ms = filter.needsAirtime() ? _radio->getEstAirtimeFor(packet->getRawLength()) : 0;
  if (filter.checkPacket(packet, millis(), recv_pkt_region, filter_air_ms) == FILTER_ACT_DROP) return false;   // packet filter rules + advert rate limiter
  if (_prefs.disable_fwd) return false;
  if (packet->isRouteFlood()
      && mesh::isFloodHopLimitExceeded(packet, _prefs.flood_max, _prefs.flood_max_unscoped, _prefs.flood_max_advert)) {
    return false;
  }
  if (packet->isRouteFlood() && recv_pkt_region == NULL) {
    MESH_DEBUG_PRINTLN("allowPacketForward: unknown transport code, or wildcard not allowed for FLOOD packet");
    return false;
  }
  if (packet->isRouteFlood() && _prefs.loop_detect != LOOP_DETECT_OFF) {
    const uint8_t* maximums;
    if (_prefs.loop_detect == LOOP_DETECT_MINIMAL) {
      maximums = max_loop_minimal;
    } else if (_prefs.loop_detect == LOOP_DETECT_MODERATE) {
      maximums = max_loop_moderate;
    } else {
      maximums = max_loop_strict;
    }
    if (isLooped(packet, maximums)) {
      MESH_DEBUG_PRINTLN("allowPacketForward: FLOOD packet loop detected!");
      return false;
    }
  }
  // Dead-pair backoff runs after every stock check so only requests that would
  // otherwise be relayed are counted. Its refusals bill the filter's saved airtime.
  if (filter.deadPairActive() &&
      filter.checkDeadPairRequest(packet, millis(), self_id.pub_key[0], filter_air_ms)) return false;
  // Every stock check passed, so this packet will be relayed: start the origin's
  // advert window now. Doing it here rather than in checkPacket() is what keeps a
  // refused advert from consuming a node's 48 h budget.
  filter.onForwardAllowed(packet, millis());
  return true;
}

int MyMesh::searchChannelsByHash(const uint8_t* hash, mesh::GroupChannel channels[], int max_matches) {
  // merge: the filter's store, the fleet channel and the bot channel. A key
  // already offered by an earlier source is skipped, so a shared PSK costs no
  // extra candidate slot; any matching key decrypts.
  int n = filter.searchChannelsByHash(hash, channels, max_matches);
  if (n < max_matches) n += fleet.appendChannelByHash(hash, channels, max_matches, n);
  if (n < max_matches) n += bot.appendChannelByHash(hash, channels, max_matches, n);
  return n;
}

void MyMesh::onGroupDataRecv(mesh::Packet* packet, uint8_t type, const mesh::GroupChannel& channel, uint8_t* data, size_t len) {
  // The fleet hook sits ABOVE the battery gate's early return, deliberately:
  // fleet management must work when the battery is low — a node in trouble is
  // exactly the node you need to reach. Scripts enqueue and run while
  // suspension would otherwise skip the whole receive handler.
  // The reply scope is resolved here too, while recv_pkt_region still describes
  // this request; a disabled or channelless fleet computes nothing.
  if (fleet.isEnabled() && fleet.hasChannel()) {
    fleet.onGroupData(packet, type, channel, data, len, replyScopeForRecv());
  }

  // The battery gate outranks the filter. Without this, decryptable group traffic
  // runs the content rules and banks hits/airtime while a suspended repeater is
  // refusing to relay it, whereas an undecryptable packet of the same shape is
  // counted as a battery drop — two different stories for the same suspension.
  // Forwarding admission stays in allowPacketForward(), which counts once.
  if (battGate.isSuspended()) return;

  const uint32_t filter_air_ms = filter.needsAirtime() ? _radio->getEstAirtimeFor(packet->getRawLength()) : 0;
  const bool filter_dropped =
      filter.checkContent(packet, type, channel, data, len, recv_pkt_region, filter_air_ms)
      == FILTER_ACT_DROP;
  if (filter_dropped) {
    MESH_DEBUG_PRINTLN("filter: dropping group packet by content rule");
    packet->markDoNotRetransmit();
  }

  // Below the battery gate and after the filter verdict: a suspended node
  // spends no airtime, and a channel the operator drops is not one to answer on.
  if (!filter_dropped) {
    bot.onGroupData(packet, type, channel, data, len, recv_pkt_region, getNodeName());
  }
}

const char *MyMesh::getLogDateTime() {
  static char tmp[32];
  uint32_t now = getRTCClock()->getCurrentTime();
  DateTime dt = DateTime(now);
  sprintf(tmp, "%02d:%02d:%02d - %d/%d/%d U", dt.hour(), dt.minute(), dt.second(), dt.day(), dt.month(),
          dt.year());
  return tmp;
}

void MyMesh::logRxRaw(float snr, float rssi, const uint8_t raw[], int len) {
#ifdef WITH_MQTT_OBSERVER
  mqttObserver.stageRaw(snr, rssi, raw, len);
#endif
#if MESH_PACKET_LOGGING
  Serial.print(getLogDateTime());
  Serial.print(" RAW: ");
  mesh::Utils::printHex(Serial, raw, len);
  Serial.println();
#endif
}

void MyMesh::logRx(mesh::Packet *pkt, int len, float score) {
  // rssi= needs the receive-time reading: a delayed flood packet may be
  // processed after the radio has moved on to another packet.
  if (filter.needsRssi()) filter.noteRxRssi(pkt, _radio->getLastRSSI());
  if (radio2.isScanning()) {
    // logRx() runs before onRecvPacket(): stamp and count the profile recvRaw()
    // just read from, so the observer and later hooks see the origin. The stamp
    // must be taken here, not when the packet is processed: a flood packet can
    // sit in the delayed-inbound queue across a scheduler retune.
    const uint8_t rx = radio2.currentProfile();
    pkt->setRxProfile(rx);
    radio2.noteRx(rx);
  }
#ifdef WITH_MQTT_OBSERVER
  mqttObserver.capture(pkt, score);
#endif
  fleet.onHeardPacket(pkt);   // ack repeat confirmation (pre-dedup receive hook)

#ifdef WITH_BRIDGE
  if (_prefs.bridge_pkt_src == 1) {
    bridge.sendPacket(pkt);
  }
#endif

  if (_logging) {
    File f = openAppend(PACKET_LOG_FILE);
    if (f) {
      f.print(getLogDateTime());
      f.printf(": RX, len=%d (type=%d, route=%s, payload_len=%d) SNR=%d RSSI=%d score=%d", len,
               pkt->getPayloadType(), pkt->isRouteDirect() ? "D" : "F", pkt->payload_len,
               (int)_radio->getLastSNR(), (int)_radio->getLastRSSI(), (int)(score * 1000));

      if (pkt->getPayloadType() == PAYLOAD_TYPE_PATH || pkt->getPayloadType() == PAYLOAD_TYPE_REQ ||
          pkt->getPayloadType() == PAYLOAD_TYPE_RESPONSE || pkt->getPayloadType() == PAYLOAD_TYPE_TXT_MSG) {
        f.printf(" [%02X -> %02X]\n", (uint32_t)pkt->payload[1], (uint32_t)pkt->payload[0]);
      } else {
        f.printf("\n");
      }
      f.close();
    }
  }
}

void MyMesh::logTx(mesh::Packet *pkt, int len) {
  // The scanner's current preset is the one selectTxProfile() just tuned for;
  // a fallback send (paused/inactive) goes out on primary whatever the packet
  // asked for.
  if (radio2.isScanning()) radio2.noteTx(radio2.currentProfile());
#ifdef WITH_MQTT_OBSERVER
  mqttObserver.captureTx(pkt);
#endif
#ifdef WITH_BRIDGE
  if (_prefs.bridge_pkt_src == 0) {
    bridge.sendPacket(pkt);
  }
#endif
  ota.onTxResult(pkt, true);

  if (_logging) {
    File f = openAppend(PACKET_LOG_FILE);
    if (f) {
      f.print(getLogDateTime());
      f.printf(": TX, len=%d (type=%d, route=%s, payload_len=%d)", len, pkt->getPayloadType(),
               pkt->isRouteDirect() ? "D" : "F", pkt->payload_len);

      if (pkt->getPayloadType() == PAYLOAD_TYPE_PATH || pkt->getPayloadType() == PAYLOAD_TYPE_REQ ||
          pkt->getPayloadType() == PAYLOAD_TYPE_RESPONSE || pkt->getPayloadType() == PAYLOAD_TYPE_TXT_MSG) {
        f.printf(" [%02X -> %02X]\n", (uint32_t)pkt->payload[1], (uint32_t)pkt->payload[0]);
      } else {
        f.printf("\n");
      }
      f.close();
    }
  }
}

void MyMesh::logTxFail(mesh::Packet *pkt, int len) {
  ota.onTxResult(pkt, false);
  if (_logging) {
    File f = openAppend(PACKET_LOG_FILE);
    if (f) {
      f.print(getLogDateTime());
      f.printf(": TX FAIL!, len=%d (type=%d, route=%s, payload_len=%d)\n", len, pkt->getPayloadType(),
               pkt->isRouteDirect() ? "D" : "F", pkt->payload_len);
      f.close();
    }
  }
}

int MyMesh::calcRxDelay(float score, uint32_t air_time) const {
  if (_prefs.rx_delay_base <= 0.0f) return 0;
  return (int)((pow(_prefs.rx_delay_base, 0.85f - score) - 1.0) * air_time);
}

uint32_t MyMesh::getRetransmitDelay(const mesh::Packet *packet) {
  uint32_t t = (_radio->getEstAirtimeFor(packet->getPathByteLen() + packet->payload_len + 2) * _prefs.tx_delay_factor);
  return getRNG()->nextInt(0, 5*t + 1);
}
uint32_t MyMesh::getDirectRetransmitDelay(const mesh::Packet *packet) {
  uint32_t t = (_radio->getEstAirtimeFor(packet->getPathByteLen() + packet->payload_len + 2) * _prefs.direct_tx_delay_factor);
  return getRNG()->nextInt(0, 5*t + 1);
}

mesh::DispatcherAction MyMesh::onRecvPacket(mesh::Packet* pkt) {
  rx_forward_allowed = true;   // the off path must never inherit a stale drop
  const bool radio2_rx = radio2.isScanning();
  uint8_t rx_profile = RADIO_PROFILE_PRIMARY;
  Radio2Action rx_action = RADIO2_ACTION_SAME;
  if (radio2_rx) {
    // The origin is the profile stamped at reception, not the scanner's
    // current preset: a delayed flood packet may be processed after a retune.
    rx_profile = pkt->getRxProfile();
    if (rx_profile != RADIO_PROFILE_PRIMARY && rx_profile != RADIO_PROFILE_SECONDARY) {
      rx_profile = radio2.currentProfile();
    }
    rx_action = radio2.actionFor(rx_profile, pkt);
    rx_forward_allowed = rx_action != RADIO2_ACTION_DROP;

    pkt->setRxProfile(rx_profile);
    pkt->setTxProfile(radio2.targetFor(rx_action, rx_profile));
  }

  if (pkt->getRouteType() == ROUTE_TYPE_TRANSPORT_FLOOD) {
    recv_pkt_region = region_map.findMatch(pkt, REGION_DENY_FLOOD);
  } else if (pkt->getRouteType() == ROUTE_TYPE_FLOOD) {
    if (region_map.getWildcard().flags & REGION_DENY_FLOOD) {
      recv_pkt_region = NULL;
    } else {
      recv_pkt_region =  &region_map.getWildcard();
    }
  } else {
    recv_pkt_region = NULL;
  }
  // Replies revive dead request pairs before dedup and independent of forwarding.
  if (filter.deadPairActive()) filter.noteDeadPairReply(pkt, millis());
  // Bracket ONE receive operation: the content verdict stashed by onGroupDataRecv()
  // belongs to the packet being processed right now, and to no other. Clearing
  // on both sides means a verdict cannot survive into a later packet, whatever
  // core decides to do in between — including returning early or never reaching
  // the forwarding hook at all.
  filter.clearContentVerdict();

  mesh::DispatcherAction action;
  if (radio2_rx) {
    // Replies created anywhere below (core ACK/path return, CLI, fleet) inherit
    // the origin profile through obtainNewPacket().
    const uint8_t previous_default = getDefaultTxProfile();
    setDefaultTxProfile(radio2.replyProfile(rx_profile));
    action = Mesh::onRecvPacket(pkt);
    setDefaultTxProfile(previous_default);
  } else {
    action = Mesh::onRecvPacket(pkt);
  }

  filter.clearContentVerdict();
  filter.clearRxRssi(pkt);

  if (radio2_rx && rx_action == RADIO2_ACTION_BOTH &&
      action != ACTION_RELEASE && action != ACTION_MANUAL_HOLD) {
    radio2QueueDuplicate(pkt, action, rx_profile);
  }
  return action;
}

void MyMesh::radio2QueueDuplicate(mesh::Packet* pkt, mesh::DispatcherAction action,
                                  uint8_t origin) {
  uint8_t priority = (uint8_t)((action >> 24) - 1);
  uint32_t delay = action & 0xFFFFFF;
  mesh::Packet* copy = obtainNewPacket();
  if (!copy) return;
  *copy = *pkt;
  copy->setTxProfile(origin ^ 1);
  sendPacket(copy, priority, delay);
  radio2.noteBoth();
}

void MyMesh::syncRadio2ProfileControl() {
  radio_driver.setProfileControl(
      (radio2.isScanning() || radio2.currentProfile() != RADIO_PROFILE_PRIMARY)
          ? &radio2 : nullptr);
}

// Battery gate power policy: while forwarding is suspended, hold radio2 off
// (saved config untouched) and, if the operator had RXPS off, run receive duty
// cycling at the balanced preset once radio2 is back on primary. On resume,
// restore the stored RXPS config first, then release radio2 so the existing
// mutual exclusion is evaluated against the real settings.
void MyMesh::serviceBatteryPower() {
  if (!battGate.isEnabled() && !battery_power_held) return;
  if (battGate.isSuspended()) {
    if (!battery_power_held) {
      battery_power_held = true;
      radio2.setBatteryHold(true, _prefs.rxps.enabled, _prefs.extra_sf[0] != 0);
      battery_rxps_pending = !_prefs.rxps.enabled && !powerBatteryRxpsActive(_prefs);
      syncRadio2ProfileControl();
    }
    if (battery_rxps_pending && radio2.currentProfile() == RADIO_PROFILE_PRIMARY) {
      battery_rxps_pending = false;
      powerApplyBatteryRxps(_prefs);
    }
    return;
  }
  battery_rxps_pending = false;
  if (battery_power_held || radio2.isBatteryHeld() || powerBatteryRxpsActive(_prefs)) {
    if (!powerClearBatteryRxps(_prefs)) return;   // retry next loop
    battery_power_held = false;
    if (radio2.isBatteryHeld()) {
      radio2.setBatteryHold(false, _prefs.rxps.enabled, _prefs.extra_sf[0] != 0);
      syncRadio2ProfileControl();
    }
  }
}

void MyMesh::onAnonDataRecv(mesh::Packet *packet, const uint8_t *secret, const mesh::Identity &sender,
                            uint8_t *data, size_t len) {
  if (packet->getPayloadType() == PAYLOAD_TYPE_ANON_REQ) { // received an initial request by a possible admin
                                                           // client (unknown at this stage)
    uint32_t timestamp;
    memcpy(&timestamp, data, 4);

    data[len] = 0;  // ensure null terminator
    uint8_t reply_len;

    reply_path_len = 0xFF;
    if (data[4] == 0 || data[4] >= ' ') {   // is password, ie. a login request
      reply_len = handleLoginReq(sender, secret, timestamp, &data[4], packet->isRouteFlood());
    } else if (data[4] == ANON_REQ_TYPE_REGIONS && packet->isRouteDirect()) {
      reply_len = handleAnonRegionsReq(sender, timestamp, &data[5]);
    } else if (data[4] == ANON_REQ_TYPE_OWNER && packet->isRouteDirect()) {
      reply_len = handleAnonOwnerReq(sender, timestamp, &data[5]);
    } else if (data[4] == ANON_REQ_TYPE_BASIC && packet->isRouteDirect()) {
      reply_len = handleAnonClockReq(sender, timestamp, &data[5]);
    } else {
      reply_len = 0;  // unknown/invalid request type
    }

    if (reply_len == 0) return;   // invalid request

    // a DIRECT login can reply via the stored out_path, as onPeerDataRecv() does for REQ
    ClientInfo* client = acl.getClient(sender.pub_key, PUB_KEY_SIZE);
    bool have_out_path = client != NULL && client->out_path_len != OUT_PATH_UNKNOWN;

    auto route = mesh::chooseReplyRoute(packet->isRouteFlood(), reply_path_len != 0xFF, have_out_path);

    if (route == mesh::REPLY_ROUTE_PATH_RETURN) {
      // let this sender know path TO here, so they can use sendDirect(), and ALSO encode the response
      mesh::Packet* path = createPathReturn(sender, secret, packet->path, packet->path_len,
                                            PAYLOAD_TYPE_RESPONSE, reply_data, reply_len);
      if (path) sendFloodReply(path, SERVER_RESPONSE_DELAY, packet->getPathHashSize());
      return;
    }

    mesh::Packet* reply = createDatagram(PAYLOAD_TYPE_RESPONSE, sender, secret, reply_data, reply_len);
    if (reply == NULL) return;

    if (route == mesh::REPLY_ROUTE_DIRECT_SUPPLIED) {
      sendDirect(reply, reply_path, reply_path_len, SERVER_RESPONSE_DELAY);
    } else if (route == mesh::REPLY_ROUTE_DIRECT_OUT_PATH) {
      sendDirect(reply, client->out_path, client->out_path_len, SERVER_RESPONSE_DELAY);
    } else {
      sendFloodReply(reply, SERVER_RESPONSE_DELAY, packet->getPathHashSize());
    }
  }
}

int MyMesh::searchPeersByHash(const uint8_t *hash) {
  int n = 0;
  for (int i = 0; i < acl.getNumClients(); i++) {
    if (acl.getClientByIdx(i)->id.isHashMatch(hash)) {
      matching_peer_indexes[n++] = i; // store the INDEXES of matching contacts (for subsequent 'peer' methods)
    }
  }
  return n;
}

void MyMesh::getPeerSharedSecret(uint8_t *dest_secret, int peer_idx) {
  int i = matching_peer_indexes[peer_idx];
  if (i >= 0 && i < acl.getNumClients()) {
    // lookup pre-calculated shared_secret
    memcpy(dest_secret, acl.getClientByIdx(i)->shared_secret, PUB_KEY_SIZE);
  } else {
    MESH_DEBUG_PRINTLN("getPeerSharedSecret: Invalid peer idx: %d", i);
  }
}

static bool isShare(const mesh::Packet *packet) {
  if (packet->hasTransportCodes()) {
    return packet->transport_codes[0] == 0 && packet->transport_codes[1] == 0;  // codes { 0, 0 } means 'send to nowhere'
  }
  return false;
}

void MyMesh::onAdvertRecv(mesh::Packet *packet, const mesh::Identity &id, uint32_t timestamp,
                          const uint8_t *app_data, size_t app_data_len) {
  mesh::Mesh::onAdvertRecv(packet, id, timestamp, app_data, app_data_len); // chain to super impl

  // mesh clock sync: one vote per signature-verified advert source. Gated at
  // the call site so a disabled feature costs nothing on the receive path
  // (the getCurrentTime() call in particular).
  if (meshClock.isEnabled()) {
    meshClock.onAdvert(timestamp, id.pub_key, getRTCClock()->getCurrentTime(), millis());
  }

  // if this a zero hop advert (and not via 'Share'), add it to neighbours
  if (packet->getPathHashCount() == 0 && !isShare(packet)) {
    AdvertDataParser parser(app_data, app_data_len);
    if (parser.isValid() && parser.getType() == ADV_TYPE_REPEATER) { // just keep neigbouring Repeaters
      putNeighbour(id, timestamp, packet->getSNR());
    }
  }
}

void MyMesh::onPeerDataRecv(mesh::Packet *packet, uint8_t type, int sender_idx, const uint8_t *secret,
                            uint8_t *data, size_t len) {
  int i = matching_peer_indexes[sender_idx];
  if (i < 0 || i >= acl.getNumClients()) { // get from our known_clients table (sender SHOULD already be known in this context)
    MESH_DEBUG_PRINTLN("onPeerDataRecv: invalid peer idx: %d", i);
    return;
  }
  ClientInfo* client = acl.getClientByIdx(i);

  if (type == PAYLOAD_TYPE_REQ) { // request (from a Known admin client!)
    uint32_t timestamp;
    memcpy(&timestamp, data, 4);

    if (timestamp > client->last_req_timestamp) { // prevent replay attacks
      int reply_len = handleRequest(client, timestamp, &data[4], len - 4);
      if (reply_len == 0) return; // invalid command

      client->last_req_timestamp = timestamp;
      client->last_activity = getRTCClock()->getCurrentTime();

      if (packet->isRouteFlood()) {
        // let this sender know path TO here, so they can use sendDirect(), and ALSO encode the response
        mesh::Packet *path = createPathReturn(client->id, secret, packet->path, packet->path_len,
                                              PAYLOAD_TYPE_RESPONSE, reply_data, reply_len);
        if (path) sendFloodReply(path, SERVER_RESPONSE_DELAY, packet->getPathHashSize());
      } else {
        mesh::Packet *reply =
            createDatagram(PAYLOAD_TYPE_RESPONSE, client->id, secret, reply_data, reply_len);
        if (reply) {
          if (client->out_path_len != OUT_PATH_UNKNOWN) { // we have an out_path, so send DIRECT
            sendDirect(reply, client->out_path, client->out_path_len, SERVER_RESPONSE_DELAY);
          } else {
            sendFloodReply(reply, SERVER_RESPONSE_DELAY, packet->getPathHashSize());
          }
        }
      }
    } else {
      MESH_DEBUG_PRINTLN("onPeerDataRecv: possible replay attack detected");
    }
  } else if (type == PAYLOAD_TYPE_TXT_MSG && len > 5 && client->isAdmin()) { // a CLI command
    uint32_t sender_timestamp;
    memcpy(&sender_timestamp, data, 4); // timestamp (by sender's RTC clock - which could be wrong)
    uint8_t flags = (data[4] >> 2);        // message attempt number, and other flags

    if (!(flags == TXT_TYPE_PLAIN || flags == TXT_TYPE_CLI_DATA || flags == TXT_TYPE_CLI_COMMAND)) {
      MESH_DEBUG_PRINTLN("onPeerDataRecv: unsupported text type received: flags=%02x", (uint32_t)flags);
    } else if (!mesh::isValidUtf8TextAndPadding(&data[5], len - 5)) {
      MESH_DEBUG_PRINTLN("onPeerDataRecv: invalid text payload! (id prefix: %02X:%02X)", client->id.pub_key[0], client->id.pub_key[1]);
      _err_flags |= ERR_EVENT_DIAG1;   // report in next Get Stats
    } else if (_reply_echo.matches(data, 5 + strnlen((const char *)&data[5], len - 5))) {
      MESH_DEBUG_PRINTLN("onPeerDataRecv: text is our own CLI reply");
    } else if (sender_timestamp >= client->last_timestamp) { // prevent replay attacks
      bool is_retry = (sender_timestamp == client->last_timestamp);
      client->last_timestamp = sender_timestamp;
      client->last_activity = getRTCClock()->getCurrentTime();

      // len can be > original length, but 'text' will be padded with zeroes
      data[len] = 0; // need to make a C string again, with null terminator

      if (flags == TXT_TYPE_PLAIN) { // for legacy CLI, send Acks
        uint32_t ack_hash; // calc truncated hash of the message timestamp + text + sender pub_key, to prove
                           // to sender that we got it
        mesh::Utils::sha256((uint8_t *)&ack_hash, 4, data, 5 + strlen((char *)&data[5]), client->id.pub_key,
                            PUB_KEY_SIZE);

        mesh::Packet *ack = createAck(ack_hash);
        if (ack) {
          if (client->out_path_len == OUT_PATH_UNKNOWN) {
            sendFloodReply(ack, TXT_ACK_DELAY, packet->getPathHashSize());
          } else {
            sendDirect(ack, client->out_path, client->out_path_len, TXT_ACK_DELAY);
          }
        }
      }

      // 5-byte datagram header + 3-byte reflected CLI prefix + 160-byte reply text + NUL
      uint8_t temp[169];
      char *command = (char *)&data[5];
      char *reply = (char *)&temp[5];
      if (is_retry) {
        *reply = 0;
      } else {
        handleCommand(sender_timestamp, command, reply);
      }
      int text_len = strlen(reply);
      if (text_len > 0) {
        uint32_t timestamp = getRTCClock()->getCurrentTimeUnique();
        if (timestamp == sender_timestamp) {
          // WORKAROUND: the two timestamps need to be different, in the CLI view
          timestamp++;
        }
        memcpy(temp, &timestamp, 4);        // mostly an extra blob to help make packet_hash unique
        temp[4] = (TXT_TYPE_CLI_DATA << 2); // NOTE: legacy was: TXT_TYPE_PLAIN
        _reply_echo.note(temp, 5 + text_len);

        auto reply = createDatagram(PAYLOAD_TYPE_TXT_MSG, client->id, secret, temp, 5 + text_len);
        if (reply) {
          if (client->out_path_len == OUT_PATH_UNKNOWN) {
            sendFloodReply(reply, CLI_REPLY_DELAY_MILLIS, packet->getPathHashSize());
          } else {
            sendDirect(reply, client->out_path, client->out_path_len, CLI_REPLY_DELAY_MILLIS);
          }
        }
      }
    } else {
      MESH_DEBUG_PRINTLN("onPeerDataRecv: possible replay attack detected");
    }
  }
}

bool MyMesh::onPeerPathRecv(mesh::Packet *packet, int sender_idx, const uint8_t *secret, uint8_t *path,
                            uint8_t path_len, uint8_t extra_type, uint8_t *extra, uint8_t extra_len) {
  // TODO: prevent replay attacks
  int i = matching_peer_indexes[sender_idx];

  if (i >= 0 && i < acl.getNumClients()) { // get from our known_clients table (sender SHOULD already be known in this context)
    MESH_DEBUG_PRINTLN("PATH to client, path_len=%d", (uint32_t)path_len);
    auto client = acl.getClientByIdx(i);

    // store a copy of path, for sendDirect()
    client->out_path_len = mesh::Packet::copyPath(client->out_path, path, path_len);
    client->last_activity = getRTCClock()->getCurrentTime();
  } else {
    MESH_DEBUG_PRINTLN("onPeerPathRecv: invalid peer idx: %d", i);
  }

  // NOTE: no reciprocal path send!!
  return false;
}

#define CTL_TYPE_NODE_DISCOVER_REQ   0x80
#define CTL_TYPE_NODE_DISCOVER_RESP  0x90

void MyMesh::onControlDataRecv(mesh::Packet* packet) {
  uint8_t type = packet->payload[0] & 0xF0;    // just test upper 4 bits
  if (type == CTL_TYPE_NODE_DISCOVER_REQ && packet->payload_len >= 6
      && !_prefs.disable_fwd && discover_limiter.allow(rtc_clock.getCurrentTime())
      && !isHiddenNode()   // this node wishes to NOT be discoverable
  ) {
    int i = 1;
    uint8_t  filter = packet->payload[i++];
    uint32_t tag;
    memcpy(&tag, &packet->payload[i], 4); i += 4;
    uint32_t since;
    if (packet->payload_len >= i+4) {   // optional since field
      memcpy(&since, &packet->payload[i], 4); i += 4;
    } else {
      since = 0;
    }

    if ((filter & (1 << ADV_TYPE_REPEATER)) != 0 && _prefs.discovery_mod_timestamp >= since) {
      bool prefix_only = packet->payload[0] & 1;
      uint8_t data[6 + PUB_KEY_SIZE];
      data[0] = CTL_TYPE_NODE_DISCOVER_RESP | ADV_TYPE_REPEATER;   // low 4-bits for node type
      data[1] = packet->_snr;   // let sender know the inbound SNR ( x 4)
      memcpy(&data[2], &tag, 4);     // include tag from request, for client to match to
      memcpy(&data[6], self_id.pub_key, PUB_KEY_SIZE);
      auto resp = createControlData(data, prefix_only ? 6 + 8 : 6 + PUB_KEY_SIZE);
      if (resp) {
        sendZeroHop(resp, getRetransmitDelay(resp)*4);  // apply random delay (widened x4), as multiple nodes can respond to this
      }
    }
  } else if (type == CTL_TYPE_NODE_DISCOVER_RESP && packet->payload_len >= 6) {
    uint8_t node_type = packet->payload[0] & 0x0F;
    if (node_type != ADV_TYPE_REPEATER) {
      return;
    }
    if (packet->payload_len < 6 + PUB_KEY_SIZE) {
      MESH_DEBUG_PRINTLN("onControlDataRecv: DISCOVER_RESP pubkey too short: %d", (uint32_t)packet->payload_len);
      return;
    }

    if (pending_discover_tag == 0 || millisHasNowPassed(pending_discover_until)) {
      pending_discover_tag = 0;
      return;
    }
    uint32_t tag;
    memcpy(&tag, &packet->payload[2], 4);
    if (tag != pending_discover_tag) {
      return;
    }

    mesh::Identity id(&packet->payload[6]);
    if (id.matches(self_id)) {
      return;
    }
    putNeighbour(id, rtc_clock.getCurrentTime(), packet->getSNR());
  }
}

void MyMesh::sendNodeDiscoverReq() {
  uint8_t data[10];
  data[0] = CTL_TYPE_NODE_DISCOVER_REQ; // prefix_only=0
  data[1] = (1 << ADV_TYPE_REPEATER);
  getRNG()->random(&data[2], 4); // tag
  memcpy(&pending_discover_tag, &data[2], 4);
  pending_discover_until = futureMillis(60000);
  uint32_t since = 0;
  memcpy(&data[6], &since, 4);

  auto pkt = createControlData(data, sizeof(data));
  if (pkt) {
    sendZeroHop(pkt);
  }
}

MyMesh::MyMesh(mesh::MainBoard &board, mesh::Radio &radio, mesh::MillisecondClock &ms, mesh::RNG &rng,
               mesh::RTCClock &rtc, mesh::MeshTables &tables)
    : mesh::Mesh(radio, ms, rng, rtc, *new StaticPoolPacketManager(32), tables),
      region_map(key_store), temp_map(key_store),
      _cli(board, rtc, sensors, region_map, acl, &_prefs, this),
      radio2(radio2_device),
      fork(filter, battGate, fleet, bot, meshClock, radio2, ham),
      telemetry(MAX_PACKET_PAYLOAD - 4),
      discover_limiter(4, 120),  // max 4 every 2 minutes
      anon_limiter(4, 180)   // max 4 every 3 minutes
#if defined(WITH_RS232_BRIDGE)
      , bridge(&_prefs, WITH_RS232_BRIDGE, _mgr, &rtc)
#endif
#if defined(WITH_ESPNOW_BRIDGE)
      , bridge(&_prefs, _mgr, &rtc)
#endif
{
  last_millis = 0;
  uptime_millis = 0;
  next_local_advert = next_flood_advert = 0;
  dirty_contacts_expiry = 0;
  last_read_time = 0;
  set_radio_at = revert_radio_at = 0;
  _logging = false;
  region_load_active = false;
  recv_pkt_region = NULL;

  powerApplyDefaults(_prefs);

#if MAX_NEIGHBOURS
  memset(neighbours, 0, sizeof(neighbours));
#endif

  // defaults
  _prefs.airtime_factor = 1.0;
  _prefs.rx_delay_base = 0.0f;   // turn off by default, was 10.0;
  _prefs.tx_delay_factor = 0.5f; // was 0.25f
  _prefs.direct_tx_delay_factor = 0.3f; // was 0.2
  StrHelper::strncpy(_prefs.node_name, ADVERT_NAME, sizeof(_prefs.node_name));
  _prefs.node_lat = ADVERT_LAT;
  _prefs.node_lon = ADVERT_LON;
  StrHelper::strncpy(_prefs.password, ADMIN_PASSWORD, sizeof(_prefs.password));
  _prefs.freq = LORA_FREQ;
  _prefs.sf = LORA_SF;
  _prefs.bw = LORA_BW;
  _prefs.cr = LORA_CR;
  _prefs.tx_power_dbm = LORA_TX_POWER;
  _prefs.advert_interval = 1;        // default to 2 minutes for NEW installs
  _prefs.flood_advert_interval = 47; // 47 hours
  _prefs.flood_max = 64;
  _prefs.flood_max_unscoped = 64;
  _prefs.flood_max_advert = 8;
  _prefs.interference_threshold = 0; // disabled
  _prefs.cad_enabled = 0;            // hardware CAD before TX (off by default; 'set cad on')
  _prefs.loop_detect = LOOP_DETECT_MINIMAL;

  // bridge defaults
  _prefs.bridge_enabled = 1;    // enabled
  _prefs.bridge_delay   = 500;  // milliseconds
  _prefs.bridge_pkt_src = 0;    // logTx
  _prefs.bridge_baud = 115200;  // baud rate
  _prefs.bridge_channel = 1;    // channel 1

  StrHelper::strncpy(_prefs.bridge_secret, "LVSITANOS", sizeof(_prefs.bridge_secret));

  // GPS defaults
  _prefs.gps_enabled = 0;
  _prefs.gps_interval = 0;
  _prefs.advert_loc_policy = ADVERT_LOC_PREFS;

  _prefs.adc_multiplier = 0.0f; // 0.0f means use default board multiplier

#if defined(USE_SX1262) || defined(USE_SX1268)
#ifdef SX126X_RX_BOOSTED_GAIN
  _prefs.rx_boosted_gain = SX126X_RX_BOOSTED_GAIN;
#else
  _prefs.rx_boosted_gain = 1; // enabled by default;
#endif
#endif
  _prefs.radio_fem_rxgain = 1;
  _prefs.radio_fem_txgain = 0;

  pending_discover_tag = 0;
  pending_discover_until = 0;

  memset(default_scope.key, 0, sizeof(default_scope.key));
}

// Device services for the fleet manager, injected at begin(): the node RTC,
// the core RNG (for ack reply jitter) and the group-text send primitive.
static uint32_t fleetClock(void* ctx) {
  return ((MyMesh*)ctx)->getRTCClock()->getCurrentTime();
}

static void meshClockSet(void* ctx, uint32_t epoch) {
  ((MyMesh*)ctx)->getRTCClock()->setCurrentTime(epoch);
}

static uint32_t fleetJitter(void* ctx, uint32_t window) {
  return ((MyMesh*)ctx)->getRNG()->nextInt(0, window);
}

// The node name a reply is sent under. The fleet freezes it into the reply at
// its first send, so a byte-identical resend carries the same name even if the
// node was renamed in between.
static const char* fleetNodeName(void* ctx) {
  return ((MyMesh*)ctx)->getNodeName();
}

// Send one acknowledgement as a plain group text (txt_type 0x00) on the
// captured channel, with the repeater's own name as the sender — companions
// and other fleet members see an ordinary "<name>: <text>" message. The body
// starts with the job key (charset [A-Za-z0-9._-], never '!'), so no fleet
// member can ever parse a reply as a script. Returns true iff a packet was
// created and queued, and reports its hash so FleetManager can recognise a
// neighbour's relay of it. `ts` and `sender_name` are caller-supplied so a
// retry reproduces the exact same packet (hash).
static bool fleetReplySend(void* ctx, const uint8_t* chan_secret, uint8_t chan_hash,
                           uint32_t ts, const char* sender_name, const char* body,
                           uint8_t radio_profile, const CliReplyScope& reply_scope,
                           uint8_t* out_pkt_hash) {
  MyMesh* m = (MyMesh*)ctx;
  mesh::GroupChannel chan;
  memset(&chan, 0, sizeof(chan));
  chan.hash[0] = chan_hash;
  memcpy(chan.secret, chan_secret, sizeof(chan.secret));
  // on-air group text payload is [ts(4)][txt_type(1)]"<name>: <body>"; receivers
  // read the header before the text (BaseChatMesh::onGroupDataRecv), so an ack
  // composed without it parses as an unsupported txt_type and is dropped
  // "<name>: " + body must fit one packet's data limit (168 B): the fleet cuts
  // the body to the room this node's name leaves (fleetReplyRoom), so the
  // composition fits by construction; the bound below is the safety net
  uint8_t msg[FLEET_REPLY_DATA_MAX + 1];
  memcpy(msg, &ts, 4);
  msg[4] = 0;   // TXT_TYPE_PLAIN
  snprintf((char*)&msg[5], sizeof(msg) - 5, "%s: %s", sender_name, body);
  mesh::Packet* pkt = m->createGroupDatagram(PAYLOAD_TYPE_GRP_TXT, chan, msg,
                                             5 + strlen((char*)&msg[5]));
  if (!pkt) return false;   // pool empty: FleetManager retries later
  pkt->setTxProfile(radio_profile);
  if (out_pkt_hash) pkt->calculatePacketHash(out_pkt_hash);
  // flood is the only reply route (group texts carry no pubkey); the hook
  // method applies the repeater's configured path-hash size and the scope
  // captured when the request arrived
  m->sendFleetReply(pkt, reply_scope);
  return true;
}

// Chat bot replies are ordinary flooded group texts. MyMesh owns the timestamp
// and the RNG; ChatBot owns the text and the channel secret.
static bool botSend(void* ctx, const uint8_t* secret, uint8_t chan_hash, uint8_t radio_profile,
                    uint32_t delay_ms, const char* text, size_t text_len) {
  MyMesh* m = (MyMesh*)ctx;
  mesh::GroupChannel chan;
  memset(&chan, 0, sizeof(chan));
  chan.hash[0] = chan_hash;
  memcpy(chan.secret, secret, sizeof(chan.secret));
  uint8_t msg[BOT_REPLY_BUF];
  uint32_t ts = m->getRTCClock()->getCurrentTime();
  memcpy(msg, &ts, 4);
  msg[4] = 0;   // TXT_TYPE_PLAIN
  if (text_len > BOT_TEXT_MAX) text_len = BOT_TEXT_MAX;
  memcpy(msg + 5, text, text_len);
  msg[5 + text_len] = 0;
  mesh::Packet* pkt = m->createGroupDatagram(PAYLOAD_TYPE_GRP_TXT, chan, msg, 5 + text_len);
  if (!pkt) return false;
  pkt->setTxProfile(radio_profile);
  m->sendBotReply(pkt, delay_ms);
  return true;
}

static uint32_t botJitter(void* ctx) {
  MyMesh* m = (MyMesh*)ctx;
  return m->getRNG()->nextInt(BOT_REPLY_DELAY_MIN_MS, BOT_REPLY_DELAY_MAX_MS);
}

// Announce battery-gate transitions on the fleet channel: one packet per
// suspend/resume, as an ordinary "<name>: BATT ..." group text. sendAlert
// enforces "fleet on + channel set", so no policy lives here.
static void batteryAlerts(BatteryGate& gate, FleetManager& fleet) {
  bool sus; uint16_t mv;
  while (gate.takeStateChange(&sus, &mv)) {
    char body[48];
    snprintf(body, sizeof(body), "BATT %s %umV", sus ? "SUSPEND" : "RESUME", (unsigned)mv);
    fleet.sendAlert(body);
  }
}

#ifdef WITH_MQTT_OBSERVER
void MyMesh::mqttStatusStats(void* context, MQTTObserverFormat::StatusStats& stats) {
  MyMesh* self = static_cast<MyMesh*>(context);
  stats.battery_mv = board.getBattMilliVolts();
  stats.uptime_secs = static_cast<uint32_t>(self->uptime_millis / 1000);
  stats.noise_floor = static_cast<int16_t>(self->_radio->getNoiseFloor());
  stats.can_relay = !self->_prefs.disable_fwd;
}
#endif

// The OTA transfer rides inside an admin client's REQ and its OP_REPORT comes
// back inside the RESPONSE, both routed by stock mesh paths — see handleRequest().
// This sender originates only the boot health probe: a zero-hop RAW_CUSTOM
// OP_NOP whose transmission is the freshly-applied image's liveness check.
static bool otaSend(void* ctx, const uint8_t* payload, size_t len) {
  MyMesh* m = (MyMesh*)ctx;
  mesh::Packet* pkt = m->obtainNewPacket();
  if (!pkt) return false;
  pkt->header = (PAYLOAD_TYPE_RAW_CUSTOM << PH_TYPE_SHIFT);
  pkt->payload_len = (uint16_t)len;
  memcpy(pkt->payload, payload, len);
  m->sendZeroHop(pkt, (uint32_t)0);
  return true;
}

void MyMesh::begin(FILESYSTEM *fs) {
  mesh::Mesh::begin();
  _fs = fs;
  // load persisted prefs
  _cli.loadPrefs(_fs);
#ifdef WITH_MQTT_OBSERVER
  mqttObserver.begin(_fs, &self_id, _prefs.node_name, board.getManufacturerName(),
                     FIRMWARE_VERSION, _prefs.freq, _prefs.bw, _prefs.sf, _prefs.cr);
  mqttObserver.setStatusStatsFn(mqttStatusStats, this);
#endif
  acl.load(_fs, self_id);
  // Device-service wiring precedes the unified load, so applying a stored
  // fleet/bot/clock config never depends on wiring order.
  fleet.setClock(fleetClock, this);
  fleet.setJitter(fleetJitter, this);
  fleet.setNameProvider(fleetNodeName, this);
  fleet.setSender(fleetReplySend, this);
  bot.wire(this, botSend, botJitter);
  meshClock.setClockFn(meshClockSet, this);
#ifdef WITH_MQTT_OBSERVER
  fork.addFeature(FORK_FIELD_MQTT, mqttObserver);
#endif
  // Unified store: loads /fork_cfg, or imports the legacy per-feature
  // files once and writes the unified file (see ForkConfig.h).
  fork.begin(fs);
  ota.begin(fs, &battGate, &board, FIRMWARE_VERSION, getRNG());
  ota.setSender(otaSend, this);
  wifiOps.begin(&ota);
  bleOps.begin(&ota);
#ifdef WITH_MQTT_OBSERVER
  onlineOtaNet.begin(&mqttObserver);
  onlineOta.begin(&onlineOtaNet, &ota,
 #if defined(OTA_PIO_ENV)
                  OTA_PIO_ENV,
 #else
                  "",
 #endif
                  ota.slotSize());
#endif
  // TODO: key_store.begin();
  region_map.load(_fs);

  // establish default-scope
  {
    RegionEntry* r = region_map.getDefaultRegion();
    if (r) {
      region_map.getTransportKeysFor(*r, &default_scope, 1);
    } else {
#ifdef DEFAULT_FLOOD_SCOPE_NAME
      r = region_map.findByName(DEFAULT_FLOOD_SCOPE_NAME);
      if (r == NULL) {
        r = region_map.putRegion(DEFAULT_FLOOD_SCOPE_NAME, 0);  // auto-create the default scope region
        if (r) { r->flags = 0; }   // Allow-flood
      }
      if (r) {
        region_map.setDefaultRegion(r);
        region_map.getTransportKeysFor(*r, &default_scope, 1);
      }
#endif
    }
  }

#if defined(WITH_BRIDGE)
  if (_prefs.bridge_enabled) {
    bridge.begin();
  }
#endif

  radio_driver.setParams(_prefs.freq, _prefs.bw, _prefs.sf, _prefs.cr);
  powerApplyRadioProfile(_prefs);
  radio_driver.setTxPower(_prefs.tx_power_dbm);
  ham.noteRadioPower(_prefs.tx_power_dbm, radio_driver.lastTxPowerOk());

  radio2.setPrimary(_prefs.freq, _prefs.bw, _prefs.sf, _prefs.cr);
  radio2.start(_prefs.rxps.enabled, _prefs.extra_sf[0] != 0);
  // With radio2 off the radio layer keeps its upstream default behaviour: no
  // profile controller is installed at all.
  syncRadio2ProfileControl();

  radio_driver.setRxBoostedGainMode(_prefs.rx_boosted_gain);
  MESH_DEBUG_PRINTLN("RX Boosted Gain Mode: %s",
                     radio_driver.getRxBoostedGainMode() ? "Enabled" : "Disabled");

  board.attachDynamicPrefs(_prefs.getCustom());

  updateAdvertTimer();
  updateFloodAdvertTimer();

  board.setAdcMultiplier(_prefs.adc_multiplier);

#if ENV_INCLUDE_GPS == 1
  applyGpsPrefs();
#endif
}

void MyMesh::sendFloodScoped(const TransportKey& scope, mesh::Packet* pkt, uint32_t delay_millis, uint8_t path_hash_size) {
  if (scope.isNull()) {
    sendFlood(pkt, delay_millis, path_hash_size);
  } else {
    uint16_t codes[2];
    codes[0] = scope.calcTransportCode(pkt);
    codes[1] = 0;  // REVISIT: set to 'home' Region, for sender/return region?
    sendFlood(pkt, codes, delay_millis, path_hash_size);
  }
}

void MyMesh::applyTempRadioParams(float freq, float bw, uint8_t sf, uint8_t cr, int timeout_mins) {
  set_radio_at = futureMillis(2000); // give CLI reply some time to be sent back, before applying temp radio params
  pending_freq = freq;
  pending_bw = bw;
  pending_sf = sf;
  pending_cr = cr;

  revert_radio_at = futureMillis(2000 + timeout_mins * 60 * 1000); // schedule when to revert radio params
}

bool MyMesh::formatFileSystem() {
#if defined(NRF52_PLATFORM) || defined(STM32_PLATFORM)
  return InternalFS.format();
#elif defined(RP2040_PLATFORM)
  return LittleFS.format();
#elif defined(ESP32)
  return SPIFFS.format();
#else
#error "need to implement file system erase"
  return false;
#endif
}

void MyMesh::sendSelfAdvertisement(int delay_millis, bool flood) {
  mesh::Packet *pkt = createSelfAdvert();
  if (!pkt) {
    MESH_DEBUG_PRINTLN("ERROR: unable to create advertisement packet!");
    return;
  }
  // A local advert follows `radio2 advert`, not the preset that triggered it
  // (a remote `advert` command arrives on one preset, but the node's own
  // advert is primary by default).
  pkt->setTxProfile(RADIO_PROFILE_PRIMARY);
  // One reset for every advert path (scheduled, CLI zero-hop, radio2 both and
  // the ham ID itself); the ham timer early-returns while ham mode is off.
  ham.noteAdvertOnAir(millis());

  // Copy before queueing the first packet: the queued packet stays valid, but
  // copying first keeps the two independent from the start.
  mesh::Packet* copy = NULL;
  if (radio2.advertBoth()) {
    copy = obtainNewPacket();
    if (copy) *copy = *pkt;
  }

  if (flood) {
    sendFloodScoped(default_scope, pkt, delay_millis, _prefs.path_hash_mode + 1);
    if (copy) {
      copy->setTxProfile(RADIO_PROFILE_SECONDARY);
      sendFloodScoped(default_scope, copy, delay_millis, _prefs.path_hash_mode + 1);
    }
  } else {
    sendZeroHop(pkt, delay_millis);
    if (copy) {
      copy->setTxProfile(RADIO_PROFILE_SECONDARY);
      sendZeroHop(copy, delay_millis);
    }
  }
}

void MyMesh::updateAdvertTimer() {
  if (_prefs.advert_interval > 0) { // schedule local advert timer
    next_local_advert = futureMillis(((uint32_t)_prefs.advert_interval) * 2 * 60 * 1000);
  } else {
    next_local_advert = 0; // stop the timer
  }
}

void MyMesh::updateFloodAdvertTimer() {
  if (_prefs.flood_advert_interval > 0) { // schedule flood advert timer
    next_flood_advert = futureMillis(((uint32_t)_prefs.flood_advert_interval) * 60 * 60 * 1000);
  } else {
    next_flood_advert = 0; // stop the timer
  }
}

void MyMesh::dumpLogFile() {
#if defined(RP2040_PLATFORM)
  File f = _fs->open(PACKET_LOG_FILE, "r");
#else
  File f = _fs->open(PACKET_LOG_FILE);
#endif
  if (f) {
    while (f.available()) {
      int c = f.read();
      if (c < 0) break;
      Serial.print((char)c);
    }
    f.close();
  }
}

void MyMesh::setTxPower(int8_t power_dbm) {
  radio_driver.setTxPower(power_dbm);
  ham.noteRadioPower(power_dbm, radio_driver.lastTxPowerOk());
}

bool MyMesh::onBeforeTransmit(mesh::Packet* pkt) {
  return ham.prepareTransmit(radio_driver, pkt, hamAdvertName(), _prefs.tx_power_dbm);
}

bool MyMesh::setRxBoostedGain(bool enable) {
  return radio_driver.setRxBoostedGainMode(enable);
}

#if defined(USE_LR2021)
bool MyMesh::configSideDetectors(const uint8_t sideDetSFs[], uint8_t num, float bw) {
  return radio_driver.configSideDetectors(sideDetSFs, num, bw);
}
#endif

void MyMesh::formatNeighborsReply(char *reply) {
  char *dp = reply;

#if MAX_NEIGHBOURS
  // create copy of neighbours list, skipping empty entries so we can sort it separately from main list
  int16_t neighbours_count = 0;
  NeighbourInfo* sorted_neighbours[MAX_NEIGHBOURS];
  for (int i = 0; i < MAX_NEIGHBOURS; i++) {
    auto neighbour = &neighbours[i];
    if (neighbour->heard_timestamp > 0) {
      sorted_neighbours[neighbours_count] = neighbour;
      neighbours_count++;
    }
  }

  // sort neighbours newest to oldest
  std::sort(sorted_neighbours, sorted_neighbours + neighbours_count, [](const NeighbourInfo* a, const NeighbourInfo* b) {
    return a->heard_timestamp > b->heard_timestamp; // desc
  });

  for (int i = 0; i < neighbours_count && dp - reply < 134; i++) {
    NeighbourInfo *neighbour = sorted_neighbours[i];

    // add new line if not first item
    if (i > 0) *dp++ = '\n';

    char hex[10];
    // get 4 bytes of neighbour id as hex
    mesh::Utils::toHex(hex, neighbour->id.pub_key, 4);

    // add next neighbour
    uint32_t secs_ago = getRTCClock()->getCurrentTime() - neighbour->heard_timestamp;
    sprintf(dp, "%s:%d:%d", hex, secs_ago, neighbour->snr);
    while (*dp)
      dp++; // find end of string
  }
#endif
  if (dp == reply) { // no neighbours, need empty response
    strcpy(dp, "-none-");
    dp += 6;
  }
  *dp = 0; // null terminator
}

void MyMesh::removeNeighbor(const uint8_t *pubkey, int key_len) {
#if MAX_NEIGHBOURS
  for (int i = 0; i < MAX_NEIGHBOURS; i++) {
    NeighbourInfo *neighbour = &neighbours[i];
    if (memcmp(neighbour->id.pub_key, pubkey, key_len) == 0) {
      neighbours[i] = NeighbourInfo(); // clear neighbour entry
    }
  }
#endif
}

void MyMesh::startRegionsLoad() {
  temp_map.resetFrom(region_map);   // rebuild regions in a temp instance
  memset(load_stack, 0, sizeof(load_stack));
  load_stack[0] = &temp_map.getWildcard();
  region_load_active = true;
}

bool MyMesh::saveRegions() {
  return region_map.save(_fs);
}

void MyMesh::onDefaultRegionChanged(const RegionEntry* r) {
  if (r) {
    region_map.getTransportKeysFor(*r, &default_scope, 1);
  } else {
    memset(default_scope.key, 0, sizeof(default_scope.key));
  }
}

void MyMesh::formatStatsReply(char *reply) {
  StatsFormatHelper::formatCoreStats(reply, board, *_ms, _err_flags, _mgr);
}

void MyMesh::formatRadioStatsReply(char *reply) {
  StatsFormatHelper::formatRadioStats(reply, _radio, radio_driver, getTotalAirTime(), getReceiveAirTime());
}

void MyMesh::formatPacketStatsReply(char *reply) {
  StatsFormatHelper::formatPacketStats(reply, radio_driver, getNumSentFlood(), getNumSentDirect(),
                                       getNumRecvFlood(), getNumRecvDirect());
}

void MyMesh::saveIdentity(const mesh::LocalIdentity &new_id) {
#if defined(NRF52_PLATFORM) || defined(STM32_PLATFORM)
  IdentityStore store(*_fs, "");
#elif defined(ESP32)
  IdentityStore store(*_fs, "/identity");
#elif defined(RP2040_PLATFORM)
  IdentityStore store(*_fs, "/identity");
#else
#error "need to define saveIdentity()"
#endif
  store.save("_main", new_id);
}

void MyMesh::clearStats() {
  radio_driver.resetStats();
  resetStats();
  ((SimpleMeshTables *)getTables())->resetStats();
}

// ISO 8601 UTC ("2026-11-01T14:05:00Z"), the form `clock mesh` reports the
// node time in; one helper keeps that rendering in a single place.
static void formatIsoTime(uint32_t epoch, char* out, size_t cap) {
  DateTime dt(epoch);
  snprintf(out, cap, "%04d-%02d-%02dT%02d:%02d:%02dZ", dt.year(), dt.month(), dt.day(),
           dt.hour(), dt.minute(), dt.second());
}

void MyMesh::handleCommand(uint32_t sender_timestamp, char *command, char *reply) {
  if (region_load_active) {
    if (StrHelper::isBlank(command)) {  // empty/blank line, signal to terminate 'load' operation
      region_map = temp_map;  // copy over the temp instance as new current map
      region_load_active = false;

      sprintf(reply, "OK - loaded %d regions", region_map.getCount());
    } else {
      char *np = command;
      while (*np == ' ') np++;   // skip indent
      int indent = np - command;

      char *ep = np;
      while (RegionMap::is_name_char(*ep)) ep++;
      if (*ep) { *ep++ = 0; }  // set null terminator for end of name

      while (*ep && *ep != 'F') ep++;  // look for (optional) flags

      if (indent > 0 && indent < 8 && strlen(np) > 0) {
        auto parent = load_stack[indent - 1];
        if (parent) {
          auto old = region_map.findByName(np);
          auto nw = temp_map.putRegion(np, parent->id, old ? old->id : 0);  // carry-over the current ID (if name already exists)
          if (nw) {
            nw->flags = old ? old->flags : (*ep == 'F' ? 0 : REGION_DENY_FLOOD);   // carry-over flags from curr

            load_stack[indent] = nw;  // keep pointers to parent regions, to resolve parent_id's
          }
        }
      }
      reply[0] = 0;
    }
    return;
  }

  while (*command == ' ') command++; // skip leading spaces

  if (strlen(command) > 4 && command[2] == '|') { // optional prefix (for companion radio CLI)
    memcpy(reply, command, 3);                    // reflect the prefix back
    reply += 3;
    command += 3;
  }

  // handle ACL related commands
  if (memcmp(command, "setperm ", 8) == 0) {   // format:  setperm {pubkey-hex} {permissions-int8}
    char* hex = &command[8];
    char* sp = strchr(hex, ' ');   // look for separator char
    if (sp == NULL) {
      strcpy(reply, "Err - bad params");
    } else {
      *sp++ = 0;   // replace space with null terminator

      uint8_t pubkey[PUB_KEY_SIZE];
      int hex_len = min(sp - hex, PUB_KEY_SIZE*2);
      if (mesh::Utils::fromHex(pubkey, hex_len / 2, hex)) {
        uint8_t perms = atoi(sp);
        if (acl.applyPermissions(self_id, pubkey, hex_len / 2, perms)) {
          dirty_contacts_expiry = futureMillis(LAZY_CONTACTS_WRITE_DELAY);   // trigger acl.save()
          strcpy(reply, "OK");
        } else {
          strcpy(reply, "Err - invalid params");
        }
      } else {
        strcpy(reply, "Err - bad pubkey");
      }
    }
  } else if (sender_timestamp == 0 && strcmp(command, "get acl") == 0) {
    Serial.println("ACL:");
    for (int i = 0; i < acl.getNumClients(); i++) {
      auto c = acl.getClientByIdx(i);
      if (c->permissions == 0) continue;  // skip deleted (or guest) entries

      Serial.printf("%02X ", c->permissions);
      mesh::Utils::printHex(Serial, c->id.pub_key, PUB_KEY_SIZE);
      Serial.printf("\n");
    }
    reply[0] = 0;
  } else if (memcmp(command, "discover.neighbors", 18) == 0) {
    const char* sub = command + 18;
    while (*sub == ' ') sub++;
    if (*sub != 0) {
      strcpy(reply, "Err - discover.neighbors has no options");
    } else {
      sendNodeDiscoverReq();
      strcpy(reply, "OK - Discover sent");
    }
  }
#ifdef WITH_MQTT_OBSERVER
  else if (mqttObserver.handleCommand(command, reply)) {
    // observer configuration and status commands
  }
#endif
  else if (memcmp(command, "filter", 6) == 0 && (command[6] == ' ' || command[6] == 0)) {
    const char* sub = command + 6;
    while (*sub == ' ') sub++;
    filterCLI(filter, sub, reply, &region_map);
  } else if (memcmp(command, "battery", 7) == 0 && (command[7] == ' ' || command[7] == 0)) {
    const char* sub = command + 7;
    while (*sub == ' ') sub++;
    batteryCLI(battGate, board, sub, reply);
  } else if (memcmp(command, "ham", 3) == 0 && (command[3] == ' ' || command[3] == 0)) {
    const char* sub = command + 3;
    while (*sub == ' ') sub++;
    hamCLI(ham, hamAdvertName(), sub, reply);
  } else if (memcmp(command, "fleet", 5) == 0 && (command[5] == ' ' || command[5] == 0)) {
    const char* sub = command + 5;
    while (*sub == ' ') sub++;
    fleetCLI(fleet, sub, reply);
  } else if (memcmp(command, "bot", 3) == 0 && (command[3] == ' ' || command[3] == 0)) {
    const char* sub = command + 3;
    while (*sub == ' ') sub++;
    botCLI(bot, sub, reply);
  } else if (memcmp(command, "radio2", 6) == 0 && (command[6] == 0 || command[6] == ' ')) {
    const char* sub = command + 6;
    while (*sub == ' ') sub++;
    // Preset/off changes wait for a temporary primary to revert; read-only and
    // policy/advert commands are safe at any time.
    bool changes_rf = (*sub != 0 && strcmp(sub, "off") == 0) || strchr(sub, ',') != NULL;
    if (changes_rf && (set_radio_at || revert_radio_at)) {
      strcpy(reply, "Err - tempradio active; wait for it to revert");
    } else {
      radio2CLI(radio2, _prefs.rxps.enabled, _prefs.extra_sf[0] != 0, sub, reply);
    }
  } else if ((radio2.isScanning() || (radio2.isEnabled() && !radio2.isBatteryHeld())) &&
             cliStartsWith(command, "set radio.rxps ") &&
             strncmp(command + 15, "off", 3) != 0) {
    // radio.rxps and radio2 are mutually exclusive; turning RXPS off stays
    // available so the operator can recover, and `get radio.rxps` is read-only.
    // While the battery gate holds radio2 off, an RXPS command takes over the
    // stored setting instead of being refused by the saved radio2 config.
    strcpy(reply, "Err - radio2 is on; set radio2 off first");
#ifndef WITH_MQTT_OBSERVER
  } else if ((memcmp(command, "ota fetch", 9) == 0 &&
              (command[9] == ' ' || command[9] == 0)) ||
             strcmp(command, "ota net") == 0) {
    strcpy(reply, "Err - unsupported");
#endif
#ifdef WITH_MQTT_OBSERVER
  } else if ((memcmp(command, "ota fetch", 9) == 0 &&
              (command[9] == ' ' || command[9] == 0)) ||
             strcmp(command, "ota net") == 0) {
    const char* sub = command + 3;
    while (*sub == ' ') sub++;
    onlineOtaCLI(onlineOta, sub, reply);
#endif
  } else if (memcmp(command, "ota", 3) == 0 && (command[3] == ' ' || command[3] == 0)) {
    const char* sub = command + 3;
    while (*sub == ' ') sub++;
#ifdef WITH_MQTT_OBSERVER
    // The frozen reply comes from otaCLI; the online job must be dropped too.
    if (strcmp(sub, "abort") == 0) onlineOta.abort();
#endif
    otaCLI(ota, sub, reply);
    if (strcmp(sub, "abort") == 0 && strcmp(reply, "OK - aborted") == 0) {
      bleOps.stop();
    }
  } else if (memcmp(command, "clock mesh", 10) == 0 && (command[10] == 0 || command[10] == ' ')) {
    // before the common CLI's bare "clock" prefix match, which would swallow it
    char now[32];
    formatIsoTime(getRTCClock()->getCurrentTime(), now, sizeof(now));
    const char* sub = command + 10;
    while (*sub == ' ') sub++;
    meshClockCLI(meshClock, now, sub, reply);
  } else if (memcmp(command, "set tx ", 7) == 0) {
    // CommonRadioPrefs writes the radio directly and only updates the prefs
    // value, so this command never reaches MyMesh::setTxPower(). Sync ham's
    // applied-power cache here, or the next public packet could be sent at the
    // new private power.
    _cli.handleCommand(sender_timestamp, command, reply);
    ham.noteRadioPower(_prefs.tx_power_dbm, radio_driver.lastTxPowerOk());
  } else if (strcmp(command, "start ota ble") == 0) {
#ifdef OTA_HAS_BLE_OTA
#if defined(ESP32)
    if (!bleOps.start(_prefs.node_name, reply)) strcpy(reply, "Error");
#else
    // NRF52Board::startOTAUpdate owns the board's OTA BLE name.
    _cli.handleCommand(sender_timestamp, command, reply);
#endif
#else
    strcpy(reply, "Error");
#endif
  } else if (strcmp(command, "start ota") == 0) {
    _cli.handleCommand(sender_timestamp, command, reply);
    // The common CLI started ElegantOTA and the WiFi address. Start the
    // LoRa ops server only when that address was reported.
    if (strncmp(reply, "Started:", 8) == 0) {
      wifiOps.start();
    }
  } else{
    _cli.handleCommand(sender_timestamp, command, reply);  // common CLI commands
  }
}

// Executor for remote CLI scripts queued by the fleet manager (see
// CliScript.h): each line runs through handleCommand(0, ...) — serial-privilege
// dispatch, sender_timestamp = 0 — and both the line and its reply are logged
// in the serial CLI's style, so an operator at the console sees exactly what
// ran. `key` is the job's !id key string from the queued script itself.
static void execCliLine(void* ctx, const char* key, char* line, char* reply) {
  // logged before dispatch: the handlers tokenise the line in place
  Serial.printf("cli[%s] %s\n", key, line);
  ((MyMesh*)ctx)->handleCommand(0, line, reply);
  if (reply[0]) Serial.printf("  -> %s\n", reply);
}

void MyMesh::loop() {
#ifdef WITH_BRIDGE
  bridge.loop();
#endif

  // Battery FIRST, before any receive can be dispatched: at a sampling boundary
  // the receive that follows must see this loop's reading, not the previous one.
  // One sample per interval, not one per packet.
  battGate.loop(_fs, board);
  serviceBatteryPower();
  batteryAlerts(battGate, fleet);
  // OTA boot health check (only active right after a freshly-applied boot)
  ota.loop();
  bleOps.loop();
#ifdef WITH_MQTT_OBSERVER
  onlineOta.loop();   // one bounded step of a release download, or inert
#endif

  mesh::Mesh::loop();

  if (radio2.needsService()) {
    radio2.loop(_fs, _mgr->getOutboundTotal() == 0);
    // Keep the radio layer free of radio2 whenever it is not needed: with
    // radio2 off and on primary, selectTxProfile() is the upstream default.
    syncRadio2ProfileControl();
  }
  serviceBatteryPower();   // apply a deferred RXPS override once radio2 is home

  // Watches the active-state transition (arming the ID timer) and flushes a
  // pending config save. Runs before the advert branches so the ID decision
  // below sees this pass's state.
  ham.loop(millis(), _fs, hamAdvertName());

  if (next_flood_advert && millisHasNowPassed(next_flood_advert)) {
    sendSelfAdvertisement(0, true);

    updateFloodAdvertTimer(); // schedule next flood advert
    updateAdvertTimer();      // also schedule local advert (so they don't overlap)
  } else if (next_local_advert && millisHasNowPassed(next_local_advert)) {
    sendSelfAdvertisement(0, false);

    updateAdvertTimer(); // schedule next local advert
  } else if (ham.idDue(millis())) {
    // A station ID is an ordinary zero-hop advert. The ID timer is independent
    // of the normal advert schedule, which is left untouched.
    sendSelfAdvertisement(HAM_ID_SEND_DELAY_MS, false);
  }

  if (set_radio_at && millisHasNowPassed(set_radio_at)) { // apply pending (temporary) radio params
    set_radio_at = 0;                                     // clear timer
    radio2.pauseForPrimaryChange();
    radio_driver.setParams(pending_freq, pending_bw, pending_sf, pending_cr);
    powerApplyRadioProfile(_prefs, pending_sf, pending_bw);
    radio2.setPrimary(pending_freq, pending_bw, pending_sf, pending_cr);
    MESH_DEBUG_PRINTLN("Temp radio params");
  }

  if (revert_radio_at && millisHasNowPassed(revert_radio_at)) { // revert radio params to orig
    revert_radio_at = 0;                                        // clear timer
    radio_driver.setParams(_prefs.freq, _prefs.bw, _prefs.sf, _prefs.cr);
    powerApplyRadioProfile(_prefs);
    radio2.setPrimary(_prefs.freq, _prefs.bw, _prefs.sf, _prefs.cr);
    radio2.resumeAfterPrimaryChange(_prefs.rxps.enabled, _prefs.extra_sf[0] != 0);
    MESH_DEBUG_PRINTLN("Radio params restored");
  }

  uint32_t curr = getRTCClock()->getCurrentTime();
  if (curr >= last_read_time + SENSOR_READ_INTERVAL_SECS) {
    telemetry.reset();
    telemetry.addVoltage(TELEM_CHANNEL_SELF, (float)board.getBattMilliVolts() / 1000.0f);
    // query other sensors -- target specific
    sensors.querySensors(0xFF, telemetry);  // allow all telemetry permissions
  	// This MCU temperature will be overridden by external sensors (if any)
    float temperature = board.getMCUTemperature();
    if (!isnan(temperature)) {   // Supported boards with built-in temperature sensor. ESP32-C3 may return NAN
      telemetry.addTemperature(TELEM_CHANNEL_SELF, temperature);    // Built-in MCU Temperature
    }

    // compare with previous telemetry, check if any deltas are greater than subscriber minimums
    for (int i = 0; i < acl.getNumClients(); i++) {
      auto c = acl.getClientByIdx(i);
      if (c->permissions == 0 || c->extra.sensor.scope_region_id == 0 || c->extra.sensor.min_deltas_len == 0) continue;  // skip deleted entries, or Not subscribed to deltas
      RegionEntry* r = region_map.findById(c->extra.sensor.scope_region_id);
      if (r == NULL) continue;   // unknown region scope
      if (curr > c->extra.sensor.expiry_timestamp) continue;  // subscription now expired
      if (telemHasChanged(c)) {
        TransportKey scope;
        if (region_map.getTransportKeysFor(*r, &scope, 1) > 0) {
          uint8_t tlen = telemetry.getSize();
          memcpy(reply_data, &c->extra.sensor.push_tag, 4);
          uint32_t timestamp = getRTCClock()->getCurrentTimeUnique();
          memcpy(&reply_data[4], &timestamp, 4);
          memcpy(&reply_data[8], telemetry.getBuffer(), tlen);

          mesh::Packet* reply = createDatagram(PAYLOAD_TYPE_RESPONSE, c->id, c->shared_secret, reply_data, 8 + tlen);
          if (reply) {
            if (c->out_path_len != OUT_PATH_UNKNOWN) {  // we have an out_path, so send DIRECT
              sendDirect(reply, c->out_path, c->out_path_len, 0);
            } else {
              sendFloodScoped(scope, reply, 0, _prefs.path_hash_mode + 1);
            }
          }
        }
      }
    }

    last_read_time = curr;
  }

  // is pending dirty contacts write needed?
  if (dirty_contacts_expiry && millisHasNowPassed(dirty_contacts_expiry)) {
    acl.save(_fs);
    dirty_contacts_expiry = 0;
  }

  // lazy dirty-flag save for the packet filter config
  filter.loop(_fs);
  bot.loop(_fs);
  // unified fork-store flush (replaces the per-feature saves when managed)
  fork.loop(_fs);
#ifdef WITH_MQTT_OBSERVER
  mqttObserver.setRadio(_prefs.freq, _prefs.bw, _prefs.sf, _prefs.cr);
  mqttObserver.loop();
#endif

  // lazy dirty-flag save for the mesh clock sync config
  meshClock.loop(_fs, millis());

  // fleet config save + script drain (one per pass, after mesh::Mesh::loop()
  // and outside the receive bracket that produced it — never while the filter
  // is evaluating a packet; handleCommand(0, ...) gives a script line the same
  // dispatch and privilege as the serial console). Also sends due ack replies.
  fleet.loop(_fs);
  fleet.runScripts(execCliLine, this);

  // update uptime
  uint32_t now = millis();
  uptime_millis += now - last_millis;
  last_millis = now;
}

uint32_t MyMesh::getSleepMs() {
  return radio2.getSleepMs();
}

// To check if there is pending work
bool MyMesh::hasPendingWork() const {
#if defined(WITH_BRIDGE)
  if (bridge.isRunning()) return true;  // bridge needs WiFi radio, can't sleep
#endif
#ifdef WITH_MQTT_OBSERVER
  if (mqttObserver.needsAwake()) return true;
  if (onlineOta.needsAwake()) return true;
#endif
  if (bleOps.needsAwake()) return true;
  return _mgr->getOutboundTotal() > 0;
}
