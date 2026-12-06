// LegacyConfigs.cpp, see LegacyConfigs.h for the deprecation note.

#include "LegacyConfigs.h"
#include "PacketFilter.h"
#include "BatteryGate.h"
#include "FleetManager.h"
#include "ChatBot.h"
#include "MeshClockSync.h"
#include "Radio2.h"
#include "HamMode.h"

#include <string.h>

static bool exists(FILESYSTEM* fs, const char* path) { return fs->exists(path); }

bool importLegacyConfigs(FILESYSTEM* fs, FilterRules& filter, BatteryGate& batt,
                         FleetManager& fleet, ChatBot& bot, MeshClockSync& clock,
                         Radio2& radio2, HamMode& ham) {
  bool found = false;
  // Order is irrelevant; each load() resets to defaults first.
  if (exists(fs, "/filter_cfg") || exists(fs, "/filter_cfg.bak")) { filter.load(fs); found = true; }
  if (exists(fs, "/batt_cfg") || exists(fs, "/batt_cfg.bak")) { batt.load(fs); found = true; }
  if (exists(fs, "/fleet_cfg") || exists(fs, "/fleet_cfg.bak")) { fleet.load(fs); found = true; }
  if (exists(fs, "/bot_cfg") || exists(fs, "/bot_cfg.bak")) { bot.load(fs); found = true; }
  if (exists(fs, "/meshclock") || exists(fs, "/meshclock.bak")) { clock.legacyLoad(fs); found = true; }
  if (exists(fs, "/radio2_cfg") || exists(fs, "/radio2_cfg.bak")) { radio2.load(fs); found = true; }
  if (exists(fs, "/ham_cfg") || exists(fs, "/ham_cfg.bak")) { ham.load(fs); found = true; }
  return found;
}

void removeLegacyConfigs(FILESYSTEM* fs) {
  fs->remove("/filter_cfg"); fs->remove("/filter_cfg.tmp"); fs->remove("/filter_cfg.bak");
  fs->remove("/batt_cfg"); fs->remove("/batt_cfg.tmp"); fs->remove("/batt_cfg.bak");
  fs->remove("/fleet_cfg"); fs->remove("/fleet_cfg.tmp"); fs->remove("/fleet_cfg.bak");
  fs->remove("/bot_cfg"); fs->remove("/bot_cfg.tmp"); fs->remove("/bot_cfg.bak");
  fs->remove("/meshclock"); fs->remove("/meshclock.tmp"); fs->remove("/meshclock.bak");
  fs->remove("/radio2_cfg"); fs->remove("/radio2_cfg.tmp"); fs->remove("/radio2_cfg.bak");
  fs->remove("/ham_cfg"); fs->remove("/ham_cfg.tmp"); fs->remove("/ham_cfg.bak");
}
