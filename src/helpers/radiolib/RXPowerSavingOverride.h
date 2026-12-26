#pragma once

#include <stdint.h>

#include "RXPowerSaving.h"

// Temporary receive duty-cycle override used by the battery gate. It owns no
// radio state: apply() programs a temporary config through RxPowerSavingControl
// and clear() reapplies the operator's stored config. The stored config is
// never modified, so the override is RAM-only and disappears on reboot.
class RxPowerSavingOverride {
public:
  bool active() const { return active_; }
  const RxPowerSavingConfig& config() const { return config_; }

  const RxPowerSavingConfig& effective(const RxPowerSavingConfig& stored) const {
    return active_ ? config_ : stored;
  }

  // Apply a temporary config over `stored`. On failure the previous override
  // (or the stored config) is put back and false is returned.
  bool apply(const RxPowerSavingConfig& config, const RxPowerSavingConfig& stored,
             uint8_t sf, float bw, RxPowerSavingControl* control) {
    const bool previous_active = active_;
    const RxPowerSavingConfig previous = config_;
    config_ = config;
    active_ = true;
    RxPowerSavingConfig applied = config_;
    if (applyRxPowerSavingConfig(&applied, sf, bw, control)) return true;

    active_ = previous_active;
    config_ = previous;
    RxPowerSavingConfig restore = active_ ? config_ : stored;
    (void)applyRxPowerSavingConfig(&restore, sf, bw, control);
    return false;
  }

  // Restore the stored config. The override stays active until the radio
  // accepts the restore, so a later loop can retry.
  bool clear(const RxPowerSavingConfig& stored, uint8_t sf, float bw,
             RxPowerSavingControl* control) {
    if (!active_) return true;
    RxPowerSavingConfig restore = stored;
    if (!applyRxPowerSavingConfig(&restore, sf, bw, control)) return false;
    active_ = false;
    return true;
  }

  // Drop the override without reprogramming the radio. Used when an explicit
  // `set radio.rxps` command takes over the stored config.
  void discard() { active_ = false; }

private:
  bool active_ = false;
  RxPowerSavingConfig config_;
};
