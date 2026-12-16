#include "RXPowerSavingCLI.h"

#include <Utils.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "../../../examples/simple_repeater/CliUtil.h"

// Suffix printed after the level so an unguarded profile is never mistaken for
// an ordinary one in the `get` report.
static const char* rxPowerSavingLevelTag(uint8_t level) {
  if (isRxPowerSavingRiskyWorkingMaxLevel(level)) return "(riskyWorkingMax)";
  if (isRxPowerSavingOverdriveLevel(level)) return "(overdrive)";
  return "";
}

bool RXPowerSavingCLI::set(const char* value, uint8_t sf, float bw,
                           RxPowerSavingConfig* config, RxPowerSavingControl* control,
                           char* reply, size_t reply_size) {
  if (value == nullptr || config == nullptr || reply == nullptr || reply_size == 0) return false;

  RxPowerSavingConfig proposed = *config;
  uint8_t level = 0;
  uint8_t preamble = rxPowerSavingPreambleForSF(sf);
  bool level_requested = false;
  bool preamble_overridden = false;

  ensureRxPowerSavingDefaults(&proposed.rx_us, &proposed.sleep_us);

  if (strcmp(value, "off") == 0) {
    proposed.enabled = 0;
  } else if (strcmp(value, "on") == 0) {
    proposed.enabled = 1;
    level = RX_POWERSAVING_CONSERVATIVE_LEVEL;
    preamble = RX_POWERSAVING_PROFILE_PREAMBLE;
    level_requested = true;
    preamble_overridden = true;
  } else {
    char input[128];
    if (strlen(value) >= sizeof(input)) {
      strcpy(reply, cliErrValue);
      return false;
    }
    strcpy(input, value);
    const char* parts[4];
    int count = mesh::Utils::parseTextParts(input, parts, 4, ' ');
    long first = 0;
    long second = 0;
    if (count == 2 && strcmp(parts[0], "level") == 0 &&
        parseIntRange(parts[1], 1, RX_POWERSAVING_RISKY_WORKING_MAX_LEVEL, &first)) {
      level = (uint8_t)first;
      level_requested = true;
      proposed.enabled = 1;
    } else if (count == 4 && strcmp(parts[0], "level") == 0 &&
               parseIntRange(parts[1], 1, RX_POWERSAVING_RISKY_WORKING_MAX_LEVEL, &first) &&
               strcmp(parts[2], "preamble") == 0 &&
               parseIntRange(parts[3], 16, 32, &second) &&
               (second == 16 || second == 32)) {
      level = (uint8_t)first;
      preamble = (uint8_t)second;
      level_requested = true;
      preamble_overridden = true;
      proposed.enabled = 1;
    } else if (count == 2 &&
               parseIntRange(parts[0], 0, RX_POWERSAVING_MAX_PERIOD_US, &first) &&
               parseIntRange(parts[1], 0, RX_POWERSAVING_MAX_PERIOD_US, &second)) {
      proposed.rx_us = (uint32_t)first;
      proposed.sleep_us = (uint32_t)second;
      proposed.enabled = 1;
    } else {
      strcpy(reply, cliErrValue);
      return false;
    }
  }

  if (proposed.enabled && (sf < 5 || sf > 12 || !isfinite(bw) || bw <= 0)) {
    if (control) {
      control->setRxPowerSaving(false, proposed.rx_us, proposed.sleep_us);
      control->setRxPowerSavingConfigError(true);
    }
    strcpy(reply, cliErrValue);
    return false;
  }
  if (level_requested &&
      !recalcRxPowerSavingFromLevel(level, sf, bw, preamble,
                              &proposed.rx_us, &proposed.sleep_us,
                              rxPowerSavingCaptureCost(control),
                              rxPowerSavingTransition(control))) {
    if (control) {
      control->setRxPowerSaving(false, proposed.rx_us, proposed.sleep_us);
      control->setRxPowerSavingConfigError(true);
    }
    strcpy(reply, cliErrValue);
    return false;
  }
  if (!isValidRxPowerSavingPeriod(proposed.rx_us) ||
      !isValidRxPowerSavingPeriod(proposed.sleep_us)) {
    strcpy(reply, cliErrValue);
    return false;
  }

  if (level_requested) {
    proposed.level = level;
    proposed.preamble = preamble_overridden ? preamble : 0;
  } else if (strcmp(value, "off") != 0) {
    proposed.level = 0;
    proposed.preamble = 0;
  }
  if (control) control->setRxPowerSavingLevel(proposed.level);

  bool applied = control != nullptr
      ? control->setRxPowerSaving(proposed.enabled != 0, proposed.rx_us, proposed.sleep_us)
      : proposed.enabled == 0;
  if (!applied) {
    strcpy(reply, cliErrUnsupported);
    return false;
  }

  if (control) control->setRxPowerSavingConfigError(false);

  *config = proposed;
  cliReplyOk(reply);
  return true;
}

void RXPowerSavingCLI::get(const RxPowerSavingConfig* config,
                           const RxPowerSavingControl* control,
                           char* reply, size_t reply_size) {
  if (config == nullptr || reply == nullptr || reply_size == 0) return;

  RxPowerSavingStatus status = control != nullptr
      ? control->getRxPowerSavingStatus()
      : RxPowerSavingStatus{};
  snprintf(reply, reply_size,
           "> desired=%s,effective=%s,supported=%s,err=%d,fail=%lu,level=%lu%s,preamble=%lu,rx=%lu,sleep=%lu",
           config->enabled ? "on" : "off", status.armed ? "armed" : "continuous",
           status.supported ? "yes" : "no", (int)status.last_error,
           (unsigned long)status.arm_failures, (unsigned long)config->level,
           rxPowerSavingLevelTag(config->level),
           (unsigned long)config->preamble, (unsigned long)config->rx_us,
           (unsigned long)config->sleep_us);
}
