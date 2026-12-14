// LegacyConfigs.h, one-time importers from the pre-unified per-feature
// stores (/filter_cfg, /batt_cfg, /fleet_cfg, /bot_cfg, /meshclock,
// /radio2_cfg, /ham_cfg, /mqtt_prefs).
// DEPRECATED: delete after the field has migrated to /fork_cfg. Everything
// here exists only to read the old files once through the existing
// per-feature load()s; new code writes /fork_cfg only via ForkConfig.

#pragma once

#include <Arduino.h>
#include <helpers/IdentityStore.h>

class FilterRules;
class BatteryGate;
class FleetManager;
class ChatBot;
class MeshClockSync;
class Radio2;
class HamMode;

// Import every legacy store that exists into the live objects (calling the
// old per-feature load()s, so .bak fallback and the filter/clock stepwise
// migrations apply unchanged). The MQTT observer config is loaded by
// MQTTObserver::begin() before ForkConfig::begin() runs, so it needs no
// importer here. FilterRules::begin() always runs so a fresh node gets the
// Public channel provision exactly as before.
void importLegacyConfigs(FILESYSTEM* fs, FilterRules& filter, BatteryGate& batt,
                         FleetManager& fleet, ChatBot& bot, MeshClockSync& clock,
                         Radio2& radio2, HamMode& ham);

// Remove the legacy files after the unified write has committed. The MQTT
// file is removed only in observer builds: a plain build has no field to
// migrate it into, and leaving the file lets a later observer build load it
// through MQTTObserver::begin() as before.
void removeLegacyConfigs(FILESYSTEM* fs);
