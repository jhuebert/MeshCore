// Radio2Config.h — constants for the repeater's second radio preset.
// Fork-owned; see RADIO2.md for the user-facing model.

#ifndef _RADIO2_CONFIG_H
#define _RADIO2_CONFIG_H

#include <stdint.h>

#define RADIO2_CFG_FILE          "/radio2_cfg"
#define RADIO2_CFG_VERSION       1
#define RADIO2_CFG_MAGIC         "R2CF"

// The persisted payload is 20 B; the file appends a 2 B CRC-16.
#define RADIO2_CFG_PAYLOAD_BYTES 20
#define RADIO2_CFG_RECORD_BYTES  22

struct Radio2CfgRecord {
  char     magic[4];          // "R2CF"
  uint8_t  version;           // 1
  uint8_t  enabled;           // 0/1
  uint8_t  policy_primary;    // Radio2Action
  uint8_t  policy_secondary;  // Radio2Action
  uint8_t  advert;            // Radio2Advert
  uint8_t  sf;
  uint8_t  cr;
  float    freq_mhz;
  float    bw_khz;
};
static_assert(sizeof(Radio2CfgRecord) == RADIO2_CFG_PAYLOAD_BYTES,
              "Radio2CfgRecord payload is frozen at 20 B");

// Scheduler timing. RADIO2_SWITCH_US is the cold-start retune estimate; the
// running node measures actual retunes and adapts it in RAM (see
// Radio2::noteRetuneSample), so this only bounds the first visits of a boot.
#define RADIO2_SWITCH_US             3000UL
// Retune samples are quantized up to this grid, absorbing coarse micros()
// resolution on targets whose fast clock is unavailable.
#define RADIO2_SWITCH_QUANTUM_US     250UL
// Successful retunes slower than this are treated as pathological stalls, not
// timing samples. The estimator's ceiling mechanism bounds their effect.
#define RADIO2_SWITCH_SANITY_MAX_US  100000UL
// Downward adaptation per retune sample: the estimate moves at most 1/256 of
// the gap to the latest sample, so its memory spans a few hundred retunes.
#define RADIO2_SWITCH_DECAY_DIV      256U
#define RADIO2_LOOP_MARGIN_US        2000UL
#define RADIO2_SLEEP_MAX_MS          1000UL
#define RADIO2_APPLY_DELAY_MS        2000UL
// An unacknowledged reply can keep the outbound queue busy forever. Bound the
// extra quiet wait so a deferred retune cannot strand the node on the secondary.
#define RADIO2_APPLY_MAX_QUIET_WAIT_MS 8000UL
#define RADIO2_MAX_SWITCH_FAILURES   10U
#define RADIO2_SWITCH_RETRY_MS       1000UL
#define RADIO2_OVERLAP_GUARD_KHZ     6.0f

#endif  // _RADIO2_CONFIG_H
