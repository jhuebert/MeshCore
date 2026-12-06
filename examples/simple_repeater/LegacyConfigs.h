// LegacyConfigs.h, one-time importers from the old binary stores.
// DEPRECATED: delete after the field has migrated to /fork.json. Everything
// here exists only to read the pre-unified files once; new code writes
// /fork.json only via ForkConfig.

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
// old per-feature load()s). Returns true if any legacy file was found.
bool importLegacyConfigs(FILESYSTEM* fs, FilterRules& filter, BatteryGate& batt,
                         FleetManager& fleet, ChatBot& bot, MeshClockSync& clock,
                         Radio2& radio2, HamMode& ham);

// Remove the legacy files after the unified write has committed.
void removeLegacyConfigs(FILESYSTEM* fs);
