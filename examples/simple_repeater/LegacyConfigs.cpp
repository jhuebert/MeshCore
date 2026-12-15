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

void importLegacyConfigs(FILESYSTEM* fs, FilterRules& filter, BatteryGate& batt,
                         FleetManager& fleet, ChatBot& bot, MeshClockSync& clock,
                         Radio2& radio2, HamMode& ham) {
  // begin() loads /filter_cfg when present and provisions Public when fresh.
  // (Three legacy paths are #defines inside their feature .cpp files, so
  // they are spelled out here.)
  filter.begin(fs);
  if (legacyExists(fs, "/batt_cfg")) batt.load(fs);
  if (legacyExists(fs, "/fleet_cfg")) fleet.load(fs);
  if (legacyExists(fs, BOT_CFG_FILE)) bot.load(fs);
  if (legacyExists(fs, MESHCLOCK_CFG_FILE)) clock.begin(fs);  // begin() is the public load entry
  if (legacyExists(fs, RADIO2_CFG_FILE)) radio2.load(fs);
  if (legacyExists(fs, HAM_CFG_FILE)) ham.load(fs);
  // The MQTT observer config was already loaded by MQTTObserver::begin().
}

void removeLegacyConfigs(FILESYSTEM* fs) {
  static const char* const legacyFiles[] = {
    "/filter_cfg", "/batt_cfg", "/fleet_cfg", BOT_CFG_FILE, MESHCLOCK_CFG_FILE,
    RADIO2_CFG_FILE, HAM_CFG_FILE,
#ifdef WITH_MQTT_OBSERVER
    "/mqtt_prefs",
#endif
  };
  for (size_t i = 0; i < sizeof(legacyFiles) / sizeof(legacyFiles[0]); i++) {
    removeLegacyOne(fs, legacyFiles[i]);
  }
}
