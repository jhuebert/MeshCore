// MQTTObserverCli.cpp: the observer's CLI command handling. See
// MQTTObserverCli.h for what this unit is and why it is separate from the
// observer itself.
//
// The device state the commands report arrives in MQTTObserverCliFacts
// instead of being read from the Wi-Fi stack and the broker clients.

#include "MQTTObserverCli.h"
#include "MQTTObserverPolicy.h"
#include "../simple_repeater/CliUtil.h"

namespace {

// Replace a fixed-size field value, clearing the tail so no stale bytes remain
// for the config record. Returns true only when the value changed.
bool updateString(char* destination, size_t capacity, const char* value) {
  if (strcmp(destination, value) == 0) return false;
  memset(destination, 0, capacity);
  memcpy(destination, value, strlen(value));
  return true;
}

// The broker slot a command names, and the property after it.
bool commandSlot(const char* command, const char* operation, size_t& slot,
                 const char*& property) {
  return MQTTObserverCommandPolicy::parseSlot(command, operation,
                                               MQTT_OBSERVER_MAX_BROKERS, slot, property);
}

enum CommonProp : uint8_t {
  CP_NONE = 0, CP_IATA, CP_ORIGIN, CP_NTP, CP_RX, CP_STATUS,
  CP_PACKETS, CP_RAW, CP_TX, CP_INTERVAL
};

enum SlotProp : uint8_t {
  SP_NONE = 0, SP_ENABLED, SP_PORT, SP_SERVER, SP_USERNAME, SP_PASSWORD,
  SP_AUDIENCE, SP_TOPIC, SP_TOKEN, SP_OWNER, SP_EMAIL, SP_DIAG, SP_STATUS
};

enum WifiProp : uint8_t {
  WP_NONE = 0, WP_SSID, WP_PWD, WP_POWERSAVE, WP_STATUS
};

struct NameId {
  const char* name;
  uint8_t id;
};

const NameId kCommonProps[] = {
    {"iata", CP_IATA}, {"origin", CP_ORIGIN}, {"ntp", CP_NTP},
    {"rx", CP_RX}, {"status", CP_STATUS}, {"status.enabled", CP_STATUS},
    {"packets", CP_PACKETS}, {"raw", CP_RAW}, {"tx", CP_TX},
    {"interval", CP_INTERVAL},
};

const NameId kSlotProps[] = {
    {"enabled", SP_ENABLED}, {"port", SP_PORT}, {"server", SP_SERVER},
    {"username", SP_USERNAME}, {"password", SP_PASSWORD}, {"audience", SP_AUDIENCE},
    {"topic", SP_TOPIC}, {"token", SP_TOKEN}, {"owner", SP_OWNER},
    {"email", SP_EMAIL}, {"diag", SP_DIAG}, {"status", SP_STATUS},
};

const NameId kWifiProps[] = {
    {"ssid", WP_SSID}, {"pwd", WP_PWD}, {"powersave", WP_POWERSAVE},
    {"status", WP_STATUS},
};

uint8_t lookupProp(const char* p, size_t len, const NameId* table, size_t count) {
  for (size_t i = 0; i < count; i++) {
    if (strncmp(p, table[i].name, len) == 0 && table[i].name[len] == 0) {
      return table[i].id;
    }
  }
  return 0;
}

template <size_t N>
uint8_t lookupProp(const char* p, size_t len, const NameId (&table)[N]) {
  return lookupProp(p, len, table, N);
}

}  // namespace

const char* mqttObserverStateName(MQTTObserverSlotState state) {
  switch (state) {
    case STATE_OFF: return "off";
    case STATE_CONFIG: return "config";
    case STATE_WIFI: return "wifi";
    case STATE_TIME: return "time";
    case STATE_CONNECTING: return "connecting";
    case STATE_CONNECTED: return "connected";
    case STATE_RETRY: return "retry";
    default: return "error";
  }
}

void mqttObserverCliStatus(const MQTTObserverConfig& config,
                            const MQTTObserverCliFacts& facts, char* reply, size_t capacity) {
  if (!reply || capacity == 0) return;
  size_t connected = 0;
  for (size_t i = 0; i < MQTT_OBSERVER_MAX_BROKERS; i++)
    if (facts.slot_connected[i]) connected++;
  // the configured slots, not the build-time maximum: one broker configured
  // reads "slots:0/1", not "slots:0/2"
  size_t configured = 0;
  for (size_t i = 0; i < MQTT_OBSERVER_MAX_BROKERS; i++)
    if (config.brokers[i].enabled) configured++;
  snprintf(reply, capacity,
      "mqtt wifi:%s time:%s slots:%u/%u rx:%lu pub:%lu drop:%lu q:%u/%u heap:%u/%u",
      facts.wifi_up ? "up" : "down", facts.clock_valid ? "ok" : "wait",
      static_cast<unsigned>(connected),
      static_cast<unsigned>(configured),
      static_cast<unsigned long>(facts.received),
      static_cast<unsigned long>(facts.published),
      static_cast<unsigned long>(facts.disconnected_drops + facts.queue_drops +
                                  facts.publish_drops),
      static_cast<unsigned>(facts.queue_size),
      static_cast<unsigned>(facts.queue_capacity),
      static_cast<unsigned>(facts.free_heap), static_cast<unsigned>(facts.max_heap));
}

namespace {

// ------------------------------------------------------------------- set

bool handleSetCommand(MQTTObserverConfig& config, const char* command, char* reply,
                      bool* changed) {
  if (cliStartsWith(command, "set mqtt.")) {
    const char* p = command + 9;
    const char* sp = strchr(p, ' ');
    const size_t n = sp ? static_cast<size_t>(sp - p) : strlen(p);
    CommonProp prop = static_cast<CommonProp>(lookupProp(p, n, kCommonProps));
    if (prop == CP_NONE) {
      strcpy(reply, cliErrUnsupported);
      return true;
    }
    const char* value = sp ? sp + 1 : "";
    while (*value == ' ') value++;
    switch (prop) {
      case CP_IATA: {
        char iata[sizeof(config.iata)];
        if (strlen(value) >= sizeof(iata)) {
          strcpy(reply, cliErrValue);
          return true;
        }
        for (size_t i = 0; i <= strlen(value); i++)
          iata[i] = value[i] >= 'a' && value[i] <= 'z' ? value[i] - 'a' + 'A' : value[i];
        if (!MQTTObserverConfigCodec::validIata(iata)) {
          strcpy(reply, cliErrValue);
          return true;
        }
        *changed = updateString(config.iata, sizeof(config.iata), iata);
        break;
      }
      case CP_ORIGIN:
        if (strlen(value) >= sizeof(config.origin)) {
          strcpy(reply, cliErrName);
          return true;
        }
        *changed = updateString(config.origin, sizeof(config.origin), value);
        break;
      case CP_NTP: {
        const char* ntp = strcmp(value, "none") == 0 ? "" : value;
        if (!MQTTObserverConfigCodec::validNtpServer(ntp) ||
            strlen(ntp) >= sizeof(config.ntp_server)) {
          strcpy(reply, cliErrValue);
          return true;
        }
        *changed = updateString(config.ntp_server, sizeof(config.ntp_server), ntp);
        break;
      }
      case CP_INTERVAL: {
        long minutes;
        if (!parseIntRange(value, 1, 60, &minutes)) {
          strcpy(reply, cliErrRange);
          return true;
        }
        *changed = config.status_interval_minutes != minutes;
        config.status_interval_minutes = static_cast<uint8_t>(minutes);
        break;
      }
      case CP_TX: {
        uint8_t mode;
        bool on = false;
        if (strcmp(value, "advert") == 0) mode = 2;
        else if (cliOnOff(value, on)) mode = on ? 1 : 0;
        else {
          strcpy(reply, cliErrValue);
          return true;
        }
        *changed = config.tx_enabled != mode;
        config.tx_enabled = mode;
        break;
      }
      default: {
        bool on = false;
        if (!cliOnOff(value, on)) {
          strcpy(reply, cliErrValue);
          return true;
        }
        const uint8_t toggle = on ? 1 : 0;
        uint8_t* field = prop == CP_RX ? &config.rx_enabled :
                         prop == CP_STATUS ? &config.status_enabled :
                         prop == CP_PACKETS ? &config.packets_enabled :
                         &config.raw_enabled;
        *changed = *field != toggle;
        *field = toggle;
        break;
      }
    }
    cliReplyOk(reply);
    return true;
  }

  size_t slot = 0;
  const char* property = nullptr;
  if (commandSlot(command, "set ", slot, property)) {
    const char* space = strchr(property, ' ');
    size_t property_len = space ? static_cast<size_t>(space - property) : strlen(property);
    SlotProp prop = static_cast<SlotProp>(
        lookupProp(property, property_len, kSlotProps));
    const char* value = "";
    if (space) {
      value = space + 1;
      while (*value == ' ') value++;
    }
    if (prop == SP_NONE || prop == SP_DIAG || prop == SP_STATUS) {
      strcpy(reply, cliErrUnsupported);
      return true;
    }

    MQTTObserverBrokerConfig& broker = config.brokers[slot];
    if (prop == SP_ENABLED) {
      bool on = false;
      if (!cliOnOff(value, on)) {
        strcpy(reply, cliErrValue);
        return true;
      }
      const uint8_t enabled = on ? 1 : 0;
      *changed = broker.enabled != enabled;
      broker.enabled = enabled;
      cliReplyOk(reply);
      return true;
    }
    if (prop == SP_PORT) {
      long port;
      if (!parseIntRange(value, 1, 65535, &port)) {
        strcpy(reply, cliErrRange);
        return true;
      }
      *changed = broker.port != port;
      broker.port = static_cast<uint16_t>(port);
      cliReplyOk(reply);
      return true;
    }

    char* field = nullptr;
    size_t capacity = 0;
    bool valid = true;
    switch (prop) {
      case SP_SERVER:
        field = broker.server;
        capacity = sizeof(broker.server);
        if (*value) valid = MQTTObserverConfigCodec::validServer(value);
        break;
      case SP_USERNAME:
        field = broker.username;
        capacity = sizeof(broker.username);
        break;
      case SP_PASSWORD:
        field = broker.password;
        capacity = sizeof(broker.password);
        break;
      case SP_AUDIENCE:
        field = broker.audience;
        capacity = sizeof(broker.audience);
        valid = MQTTObserverConfigCodec::validAudience(value);
        break;
      case SP_TOPIC:
        field = broker.topic;
        capacity = sizeof(broker.topic);
        if (*value) valid = MQTTObserverConfigCodec::validTopicTemplate(value);
        break;
      case SP_TOKEN:
        field = broker.token;
        capacity = sizeof(broker.token);
        valid = MQTTObserverConfigCodec::validTopic(value);
        break;
      case SP_OWNER:
        field = broker.owner;
        capacity = sizeof(broker.owner);
        valid = MQTTObserverConfigCodec::validOwner(value);
        break;
      default:
        field = broker.email;
        capacity = sizeof(broker.email);
        valid = MQTTObserverConfigCodec::validEmail(value);
        break;
    }
    if (!valid || strlen(value) >= capacity) {
      strcpy(reply, cliErrValue);
      return true;
    }
    *changed = updateString(field, capacity, value);
    cliReplyOk(reply);
    return true;
  }

  if (cliStartsWith(command, "set wifi.")) {
    const char* p = command + 9;
    const char* sp = strchr(p, ' ');
    const size_t n = sp ? static_cast<size_t>(sp - p) : strlen(p);
    WifiProp prop = static_cast<WifiProp>(lookupProp(p, n, kWifiProps));
    if (prop == WP_NONE || prop == WP_STATUS) {
      strcpy(reply, cliErrUnsupported);
      return true;
    }
    const char* value = sp ? sp + 1 : "";
    while (*value == ' ') value++;
    if (prop == WP_POWERSAVE) {
      uint8_t power_save;
      if (strcmp(value, "min") == 0) power_save = 0;
      else if (strcmp(value, "none") == 0) power_save = 1;
      else if (strcmp(value, "max") == 0) power_save = 2;
      else {
        strcpy(reply, cliErrValue);
        return true;
      }
      *changed = config.wifi_power_save != power_save;
      config.wifi_power_save = power_save;
      cliReplyOk(reply);
      return true;
    }
    char* field = prop == WP_PWD ? config.wifi_password : config.wifi_ssid;
    size_t capacity = prop == WP_PWD ? sizeof(config.wifi_password) : sizeof(config.wifi_ssid);
    if (strlen(value) >= capacity) {
      strcpy(reply, cliErrValue);
      return true;
    }
    *changed = updateString(field, capacity, value);
    cliReplyOk(reply);
    return true;
  }

  strcpy(reply, cliErrUnsupported);
  return true;
}

// ------------------------------------------------------------------- get

bool handleGetCommand(const MQTTObserverConfig& config, const char* origin_source,
                      const MQTTObserverCliFacts& facts, const char* command, char* reply) {
  if (cliStartsWith(command, "get mqtt.")) {
    const char* p = command + 9;
    if (strcmp(p, "status") == 0) {
      mqttObserverCliStatus(config, facts, reply, CLI_REPLY_MAX);
      return true;
    }
    CommonProp prop = static_cast<CommonProp>(lookupProp(p, strlen(p), kCommonProps));
    if (prop == CP_NONE) return false;
    const char* text = nullptr;
    switch (prop) {
      case CP_IATA: text = config.iata[0] ? config.iata : "not configured"; break;
      case CP_ORIGIN:
        text = config.origin[0] ? config.origin :
               (origin_source && *origin_source ? origin_source : "not configured");
        break;
      case CP_NTP: text = config.ntp_server[0] ? config.ntp_server : "pool.ntp.org"; break;
      case CP_RX: text = config.rx_enabled ? "on" : "off"; break;
      case CP_STATUS: text = config.status_enabled ? "on" : "off"; break;
      case CP_PACKETS: text = config.packets_enabled ? "on" : "off"; break;
      case CP_RAW: text = config.raw_enabled ? "on" : "off"; break;
      case CP_TX:
        text = config.tx_enabled == 2 ? "advert" : config.tx_enabled == 1 ? "on" : "off";
        break;
      default:
        snprintf(reply, CLI_REPLY_MAX, "%u",
                 static_cast<unsigned>(config.status_interval_minutes));
        return true;
    }
    strcpy(reply, text);
    return true;
  }
  if (cliStartsWith(command, "get wifi.")) {
    const char* p = command + 9;
    WifiProp prop = static_cast<WifiProp>(lookupProp(p, strlen(p), kWifiProps));
    if (prop == WP_NONE) return false;
    if (prop == WP_STATUS) {
      snprintf(reply, CLI_REPLY_MAX, "wifi %s ip:%u.%u.%u.%u rssi:%d",
               facts.wifi_up ? "connected" : "disconnected",
               static_cast<unsigned>(facts.wifi_ip[0]), static_cast<unsigned>(facts.wifi_ip[1]),
               static_cast<unsigned>(facts.wifi_ip[2]), static_cast<unsigned>(facts.wifi_ip[3]),
               facts.wifi_up ? facts.wifi_rssi : 0);
      return true;
    }
    const char* value;
    if (prop == WP_POWERSAVE)
      value = config.wifi_power_save == 1 ? "none" :
              config.wifi_power_save == 2 ? "max" : "min";
    else if (prop == WP_SSID)
      value = config.wifi_ssid[0] ? config.wifi_ssid : "not set";
    else
      value = config.wifi_password[0] ? config.wifi_password : "not set";
    strcpy(reply, value);
    return true;
  }

  size_t slot = 0;
  const char* property = nullptr;
  if (!commandSlot(command, "get ", slot, property)) return false;
  size_t property_len = strcspn(property, " ");
  SlotProp prop = static_cast<SlotProp>(lookupProp(property, property_len, kSlotProps));
  if (prop == SP_NONE) return false;
  const MQTTObserverBrokerConfig& broker = config.brokers[slot];
  if (prop == SP_DIAG) {
    const MQTTObserverSlotDiag& diag = facts.slot_diag[slot];
    char other[16];
    const char* error;
    switch (diag.error_type) {
      case DIAG_ERR_TRANSPORT: error = "transport"; break;
      case DIAG_ERR_MQTT: error = "mqtt"; break;
      case DIAG_ERR_TIMEOUT: error = "timeout"; break;
      case DIAG_ERR_CONFIG: error = "config"; break;
      case DIAG_ERR_LIVENESS: error = "liveness"; break;
      case DIAG_ERR_CLOSED: error = "closed"; break;
      case DIAG_ERR_NONE: error = "none"; break;
      default:
        snprintf(other, sizeof(other), "other/%u", static_cast<unsigned>(diag.error_type));
        error = other;
        break;
    }
    snprintf(reply, CLI_REPLY_MAX,
             "mqtt%u diag %s err:%s tls:0x%X stk:0x%X cert:0x%X sock:%d "
             "att:%u fail:%u age:%lus up:%lus retry:%lus",
             static_cast<unsigned>(slot + 1), mqttObserverStateName(facts.slot_state[slot]),
             error, static_cast<unsigned>(diag.tls_err),
             static_cast<unsigned>(diag.tls_stack),
             static_cast<unsigned>(diag.tls_flags), static_cast<int>(diag.sock_errno),
             static_cast<unsigned>(diag.attempts),
             static_cast<unsigned>(diag.failures),
             static_cast<unsigned long>(diag.error_age_s),
             static_cast<unsigned long>(diag.connected_age_s),
             static_cast<unsigned long>(diag.retry_in_s));
    return true;
  }
  if (prop == SP_STATUS) {
    snprintf(reply, CLI_REPLY_MAX, "mqtt%u %s wifi:%s q:%u",
             static_cast<unsigned>(slot + 1), mqttObserverStateName(facts.slot_state[slot]),
             facts.wifi_up ? "up" : "down", static_cast<unsigned>(facts.queue_size));
    return true;
  }
  switch (prop) {
    case SP_SERVER:
      MQTTObserverConfigCodec::hostLabel(broker.server, reply, CLI_REPLY_MAX);
      if (!reply[0]) strcpy(reply, "not configured");
      break;
    case SP_PORT:
      snprintf(reply, CLI_REPLY_MAX, "%u",
               static_cast<unsigned>(MQTTObserverConfigCodec::configuredPort(broker)));
      break;
    case SP_AUDIENCE:
      strcpy(reply, broker.audience[0] ? broker.audience : "not configured");
      break;
    case SP_TOPIC:
      strcpy(reply, broker.topic[0] ? broker.topic : "meshcore/{iata}/{device}/{type}");
      break;
    case SP_OWNER:
      strcpy(reply, broker.owner[0] ? broker.owner : "not configured");
      break;
    case SP_EMAIL:
      strcpy(reply, broker.email[0] ? broker.email : "not configured");
      break;
    case SP_ENABLED: strcpy(reply, broker.enabled ? "on" : "off"); break;
    case SP_PASSWORD: strcpy(reply, broker.password[0] ? broker.password : "not set"); break;
    case SP_USERNAME: strcpy(reply, broker.username[0] ? broker.username : "not set"); break;
    case SP_TOKEN: strcpy(reply, broker.token[0] ? broker.token : "not set"); break;
    default: return false;
  }
  return true;
}

}  // namespace

bool mqttObserverCliCommand(MQTTObserverConfig& config, const char* origin_source,
                            const MQTTObserverCliFacts& facts, const char* command,
                            char* reply, bool* changed) {
  if (!command || !reply) return false;
  if (cliStartsWith(command, "get ")) {
    return handleGetCommand(config, origin_source, facts, command, reply);
  }
  if (cliStartsWith(command, "set mqtt") || cliStartsWith(command, "set wifi")) {
    bool local_changed = false;
    bool handled = handleSetCommand(config, command, reply, &local_changed);
    if (changed && local_changed) *changed = true;
    return handled;
  }
  return false;
}
