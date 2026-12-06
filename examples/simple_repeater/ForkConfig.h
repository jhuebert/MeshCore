// ForkConfig.h, unified fork-owned config store.
// Fork-owned. One text file in upstream ConfigSerializer dialect; RAM stays
// binary for the hot path. Legacy binary files are imported once by
// LegacyConfigs and then removed.

#pragma once

#include <Arduino.h>
#include <helpers/ConfigSerializer.h>
#include <helpers/IdentityStore.h>
#include "PersistUtil.h"

class FilterRules;
class BatteryGate;
class FleetManager;
class ChatBot;
class MeshClockSync;
class Radio2;
class HamMode;

#define FORK_CFG_FILE "/fork.json"
#define FORK_CFG_VERSION 1

class ForkConfig : public ConfigSerializer {
public:
  ForkConfig(FilterRules& filter, BatteryGate& batt, FleetManager& fleet,
             ChatBot& bot, MeshClockSync& clock, Radio2& radio2, HamMode& ham);
  ~ForkConfig() = default;

  void begin(FILESYSTEM* fs);
  void loop(FILESYSTEM* fs);
  void load(FILESYSTEM* fs);
  void save(FILESYSTEM* fs);
  bool validateStream(Stream& s);

  bool anyDirty() const;
  void clear();
  bool loaded() const { return loaded_; }
  bool allocScratch();
  void freeScratch();
  void syncTempsFromLive();

private:
  FilterRules& filter_;
  BatteryGate& batt_;
  FleetManager& fleet_;
  ChatBot& bot_;
  MeshClockSync& clock_;
  Radio2& radio2_;
  HamMode& ham_;

  uint8_t version_ = FORK_CFG_VERSION;
  bool loaded_ = false;
  bool prev_any_dirty_ = false;
  LazySave save_flag_;

  // Scratch store for load/save cycles. Scalars live inline; filter lists are
  // heap-allocated on demand so the persistent BSS cost stays tiny.
  // Sized to fork defaults at construction (features are default-constructed
  // before bind, so syncTemps() can capture them).
  struct Scratch {
    // battery
    bool b_en; uint16_t b_sus; uint16_t b_res;
    // bot
    bool bot_en; char bot_name[17]; uint8_t bot_psklen; uint8_t bot_psk[32];
    // radio2
    bool r2_en; uint8_t r2_polp, r2_pols, r2_adv, r2_sf, r2_cr;
    float r2_freq, r2_bw;
    // fleet
    bool fl_en; uint8_t fl_psklen; uint8_t fl_psk[32];
    uint8_t fl_tagc; char fl_tag[8][17]; uint32_t fl_rwin;
    // clock
    bool clk_en; uint8_t clk_slots, clk_minag;
    uint16_t clk_tol, clk_mind;
    // ham
    bool ham_en; int8_t ham_dbm; char ham_call[16];
    uint8_t ham_tagc; char ham_tag[8][16];
    // filter header
    bool filt_en; uint16_t filt_advh;
    uint8_t filt_rulec, filt_chanc;
  };
  Scratch s_;
  // Heap scratch for filter lists (null when idle).
  void* scratch_rules_ = nullptr;
  void* scratch_chans_ = nullptr;

  void zeroScratchDefaults();
  void applyTempsToLive();
  bool validateAndCommit();

  void structure() override;
};
