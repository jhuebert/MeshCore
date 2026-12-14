// LegacyConfigs.cpp, see LegacyConfigs.h for the deprecation note.

#include "LegacyConfigs.h"
#include "PacketFilter.h"
#include "BatteryGate.h"
#include "FleetManager.h"
#include "ChatBot.h"
#include "MeshClockSync.h"
#include "Radio2.h"
#include "HamMode.h"

static bool legacyExists(FILESYSTEM* fs, const char* path) {
  char bak[64];
  persistPath(bak, sizeof(bak), path, PERSIST_BAK_SUFFIX);
  return fs->exists(path) || fs->exists(bak);
}

static void removeLegacyOne(FILESYSTEM* fs, const char* path) {
  char tmp[64], bak[64];
  persistPath(tmp, sizeof(tmp), path, PERSIST_TMP_SUFFIX);
  persistPath(bak, sizeof(bak), path, PERSIST_BAK_SUFFIX);
  fs->remove(path);
  fs->remove(tmp);
  fs->remove(bak);
}

bool importLegacyConfigs(FILESYSTEM* fs, FilterRules& filter, BatteryGate& batt,
                         FleetManager& fleet, ChatBot& bot, MeshClockSync& clock,
                         Radio2& radio2, HamMode& ham) {
  bool found = false;
  // begin() loads /filter_cfg when present and provisions Public when fresh.
  // (Three legacy paths are #defines inside their feature .cpp files, so
  // they are spelled out here.)
  if (legacyExists(fs, "/filter_cfg")) found = true;
  filter.begin(fs);
  if (legacyExists(fs, "/batt_cfg")) { batt.load(fs); found = true; }
  if (legacyExists(fs, "/fleet_cfg")) { fleet.load(fs); found = true; }
  if (legacyExists(fs, BOT_CFG_FILE)) { bot.load(fs); found = true; }
  if (legacyExists(fs, MESHCLOCK_CFG_FILE)) { clock.begin(fs); found = true; }  // public load entry
  if (legacyExists(fs, RADIO2_CFG_FILE)) { radio2.load(fs); found = true; }
  if (legacyExists(fs, HAM_CFG_FILE)) { ham.load(fs); found = true; }
#ifdef WITH_MQTT_OBSERVER
  if (legacyExists(fs, "/mqtt_prefs")) found = true;  // loaded by MQTTObserver::begin()
#endif
  return found;
}

void removeLegacyConfigs(FILESYSTEM* fs) {
  removeLegacyOne(fs, "/filter_cfg");
  removeLegacyOne(fs, "/batt_cfg");
  removeLegacyOne(fs, "/fleet_cfg");
  removeLegacyOne(fs, BOT_CFG_FILE);
  removeLegacyOne(fs, MESHCLOCK_CFG_FILE);
  removeLegacyOne(fs, RADIO2_CFG_FILE);
  removeLegacyOne(fs, HAM_CFG_FILE);
#ifdef WITH_MQTT_OBSERVER
  removeLegacyOne(fs, "/mqtt_prefs");
#endif
}
