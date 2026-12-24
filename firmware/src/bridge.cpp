/**
 * @file bridge.cpp
 * @brief Desired roast state and the single pending BLE write.
 *
 * Commands arrive as full desired state. This file writes the roaster only when
 * that state changes, a write must be retried, or a reconnect needs restoring.
 */

#include "bridge.h"

#include <Arduino.h>
#include <WiFi.h>

#include "config.h"
#include "sr900_ble.h"

namespace {

/**
 * @brief The one BLE write waiting to be sent.
 */
enum class PendingWrite : uint8_t {
  None = 0,  /**< Nothing queued. */
  Start,     /**< START once the roaster is idle. */
  Heat,      /**< HEAT at the intended level. */
  Fan,       /**< FAN at the intended level. */
  CoolDn,    /**< COOL_DN. */
  CoolHeat,  /**< Heat 0 after COOL_DN. */
  CoolFan,   /**< Fan @ref COOL_FAN_LEVEL after heat 0. */
  Stop,      /**< STOP. */
};

/**
 * @brief Full desired state from one accepted command.
 */
struct Intent {
  /** @brief MODE_IDLE, roast, cool, or stop. */
  uint8_t mode = MODE_IDLE;
  /** @brief Heater level 0–9. */
  uint8_t heat = 0;
  /** @brief Fan level 0–9. */
  uint8_t fan = 0;
  /** @brief Roast timer in minutes. */
  uint8_t roast_min = 0;
  /** @brief Cool timer in minutes. */
  uint8_t cool_min = 0;
  /** @brief Hardware auto-stop code written into START. */
  uint8_t auto_stop_code = 0;
  /** @brief Cooling fan written into START and after COOL_DN. */
  uint8_t cool_fan = COOL_FAN_LEVEL;
  /** @brief Validated 0x2B settings mask. */
  uint8_t settings = DEFAULT_SETTINGS;
  /** @brief One-shot settings apply counter. */
  uint8_t settings_seq = 0;
};

/** @brief Next BLE write. */
PendingWrite g_pending = PendingWrite::None;
/** @brief millis() of the last successful BLE write. */
uint32_t g_lastWriteMs = 0;
/** @brief True while roast commands have been absent for @ref WATCHDOG_MS. */
bool g_watchdog = false;
/** @brief True after the board button requests cool, until mode leaves that roast. */
bool g_localCool = false;
/** @brief True after COOL_DN has been acknowledged for the current cool. */
bool g_coolIssued = false;
/** @brief True after START has been acknowledged for the current roast intent. */
bool g_startIssued = false;
/** @brief True after the first accepted command. */
bool g_haveIntent = false;
/** @brief A heater write is still owed. */
bool g_needHeat = false;
/** @brief A fan write is still owed. */
bool g_needFan = false;
/** @brief BLE was ready on the previous loop, used to detect reconnect. */
bool g_bleReady = false;
/** @brief Restore the current intent after BLE becomes ready. */
bool g_resync = false;
/** @brief @ref UdpLinkState::command_gen already applied. */
uint32_t g_seenCommandGen = 0;
/** @brief Desired state from the last command that changed a relevant field. */
Intent g_intent{};
/** @brief settings_seq already applied or ignored. */
uint8_t g_seenSettingsSeq = 0;
/** @brief True after the first accepted command has seeded settings_seq. */
bool g_haveSettingsSeq = false;
/** @brief A settings write is waiting for idle. */
bool g_needSettings = false;

/**
 * @brief Clamp a timer, treating 0 as the default.
 * @param value Commanded minutes.
 * @param fallback Minutes used when @p value is 0.
 * @param maxValue Highest accepted value.
 */
uint8_t clampTimer(uint8_t value, uint8_t fallback, uint8_t maxValue) {
  if (value == 0) {
    return fallback;
  }
  if (value > maxValue) {
    return maxValue;
  }
  return value;
}

/**
 * @brief Copy a command into desired state, applying timer defaults.
 * @param cmd Accepted command.
 */
Intent intentFrom(const Command &cmd) {
  Intent intent{};
  intent.mode = cmd.mode;
  intent.heat = cmd.heat;
  intent.fan = cmd.fan;
  intent.roast_min = clampTimer(cmd.roast_min, DEFAULT_ROAST_MIN, MAX_ROAST_MIN);
  intent.cool_min = clampTimer(cmd.cool_min, DEFAULT_COOL_MIN, MAX_COOL_MIN);
  intent.auto_stop_code = cmd.auto_stop_code;
  intent.cool_fan = cmd.cool_fan;
  intent.settings = cmd.settings;
  intent.settings_seq = cmd.settings_seq;
  return intent;
}

/**
 * @brief True when two desired states would drive the roaster the same way.
 * @param a First intent.
 * @param b Second intent.
 */
bool sameIntent(const Intent &a, const Intent &b) {
  return a.mode == b.mode && a.heat == b.heat && a.fan == b.fan &&
         a.roast_min == b.roast_min && a.cool_min == b.cool_min &&
         a.auto_stop_code == b.auto_stop_code && a.cool_fan == b.cool_fan;
}

/**
 * @brief True when @ref BLE_WRITE_MIN_INTERVAL_MS has passed.
 * @param now Current millis().
 */
bool writeDue(uint32_t now) {
  return (now - g_lastWriteMs) >= BLE_WRITE_MIN_INTERVAL_MS;
}

/**
 * @brief Record that a BLE write just succeeded.
 * @param now Current millis().
 */
void markWrite(uint32_t now) {
  g_lastWriteMs = now;
}

/**
 * @brief True after a status frame in the current BLE session.
 * @param st Current roaster status.
 */
bool statusKnown(const Sr900Status &st) {
  return st.last_status_ms != 0 && st.roaster_state != ROASTER_UNKNOWN;
}

/** @brief Queue COOL_DN, then heat 0 and the cool fan level. */
void queueCool() {
  g_coolIssued = false;
  g_needHeat = false;
  g_needFan = false;
  g_pending = PendingWrite::CoolDn;
}

/** @brief Queue heater and fan writes for a roast that is already running. */
void queueHeatFan() {
  g_needHeat = true;
  g_needFan = true;
  g_pending = PendingWrite::Heat;
}

/**
 * @brief Choose START or a heat/fan update from the current roaster state.
 * @param st Current roaster status.
 */
void queueRoastAction(const Sr900Status &st) {
  if (!statusKnown(st)) {
    g_pending = PendingWrite::Start;
    return;
  }
  if (st.roaster_state == ROASTER_ROASTING) {
    g_startIssued = true;
    queueHeatFan();
    return;
  }
  if (st.roaster_state == ROASTER_IDLE && !g_startIssued) {
    g_pending = PendingWrite::Start;
    return;
  }
  // The roaster ignores START while the cooler is running. Keep the roast
  // intent pending and send START once status returns to idle.
  if (st.roaster_state == ROASTER_COOLING && !g_startIssued) {
    g_pending = PendingWrite::Start;
    return;
  }
  g_pending = PendingWrite::None;
}

/**
 * @brief Replace desired state and queue the write that change requires.
 * @param next New desired state.
 * @param st Current roaster status.
 */
void acceptIntent(const Intent &next, const Sr900Status &st) {
  const uint8_t prevMode = g_haveIntent ? g_intent.mode : MODE_IDLE;
  const Intent prev = g_intent;
  const bool first = !g_haveIntent;
  g_intent = next;
  g_haveIntent = true;

  if (g_localCool) {
    if (next.mode == MODE_ROAST && prevMode == MODE_ROAST) {
      return;
    }
    if (next.mode == MODE_COOL) {
      g_localCool = false;
      queueCool();
      return;
    }
    g_localCool = false;
  }

  if (next.mode == MODE_COOL) {
    g_startIssued = false;
    queueCool();
    return;
  }
  if (next.mode == MODE_STOP) {
    g_startIssued = false;
    g_coolIssued = false;
    g_needHeat = false;
    g_needFan = false;
    g_pending = PendingWrite::Stop;
    return;
  }
  if (next.mode == MODE_IDLE) {
    g_coolIssued = false;
    g_needHeat = false;
    g_needFan = false;
    g_pending = PendingWrite::None;
    return;
  }

  g_coolIssued = false;
  if (first || prevMode != MODE_ROAST) {
    g_startIssued = false;
    queueRoastAction(st);
    return;
  }

  // Keep an outstanding START. Heat/fan changes only update intent; START
  // carries the latest levels, and a follow-up write can still apply 0.
  if (g_pending == PendingWrite::Start || !g_startIssued) {
    g_pending = PendingWrite::Start;
    return;
  }

  // Accumulate unfinished writes. A later fan change must not drop a heat
  // write that is still waiting for the 200 ms BLE gap.
  if (next.heat != prev.heat) {
    g_needHeat = true;
  }
  if (next.fan != prev.fan) {
    g_needFan = true;
  }
  if (g_needHeat) {
    g_pending = PendingWrite::Heat;
  } else if (g_needFan) {
    g_pending = PendingWrite::Fan;
  }
}

/**
 * @brief Restore the current intent after BLE reconnects.
 * @param st Status after the first frame of the new session.
 */
void applyResync(const Sr900Status &st) {
  if (!g_haveIntent && !g_localCool) {
    g_resync = false;
    return;
  }
  if (!statusKnown(st)) {
    return;
  }
  g_resync = false;
  if (g_localCool || (g_haveIntent && g_intent.mode == MODE_COOL)) {
    queueCool();
    return;
  }
  if (g_intent.mode == MODE_ROAST) {
    queueRoastAction(st);
    return;
  }
  if (g_intent.mode == MODE_STOP) {
    g_pending = PendingWrite::Stop;
  }
}

/**
 * @brief Advance COOL_DN, heat 0, then fan @ref COOL_FAN_LEVEL.
 * @param now Current millis().
 */
void issueCoolSequence(uint32_t now) {
  if (!writeDue(now)) {
    return;
  }
  const Sr900Status st = g_sr900.status();
  if (!g_coolIssued || g_pending == PendingWrite::CoolDn) {
    if (g_sr900.coolDown()) {
      g_coolIssued = true;
      g_pending = PendingWrite::CoolHeat;
      markWrite(now);
    }
    return;
  }
  if (g_pending == PendingWrite::CoolHeat) {
    if (statusKnown(st) && st.heat_raw == 0) {
      g_pending = PendingWrite::CoolFan;
      return;
    }
    if (g_sr900.setHeat(0)) {
      g_pending = PendingWrite::CoolFan;
      markWrite(now);
    }
    return;
  }
  if (g_pending == PendingWrite::CoolFan) {
    const uint8_t coolFan = g_haveIntent ? g_intent.cool_fan : COOL_FAN_LEVEL;
    if (statusKnown(st) && st.fan_raw == coolFan) {
      g_pending = PendingWrite::None;
      return;
    }
    if (g_sr900.setFan(coolFan)) {
      g_pending = PendingWrite::None;
      markWrite(now);
    }
  }
}

/**
 * @brief Send the pending write when BLE is ready and the spacing allows it.
 * @param now Current millis().
 */
void applyPending(uint32_t now) {
  if (!g_sr900.ready() || g_pending == PendingWrite::None) {
    return;
  }
  if (g_pending == PendingWrite::CoolDn || g_pending == PendingWrite::CoolHeat ||
      g_pending == PendingWrite::CoolFan) {
    issueCoolSequence(now);
    return;
  }
  if (!writeDue(now)) {
    return;
  }

  const Sr900Status st = g_sr900.status();
  if (g_pending == PendingWrite::Start) {
    if (!statusKnown(st)) {
      return;
    }
    if (st.roaster_state == ROASTER_ROASTING) {
      g_startIssued = true;
      queueHeatFan();
      return;
    }
    if (g_startIssued) {
      g_pending = PendingWrite::None;
      return;
    }
    if (st.roaster_state == ROASTER_COOLING) {
      return;
    }
    if (st.roaster_state != ROASTER_IDLE) {
      g_pending = PendingWrite::None;
      return;
    }
    uint8_t heat = g_intent.heat < START_LEVEL_MIN ? START_LEVEL_MIN : g_intent.heat;
    uint8_t fan = g_intent.fan < START_LEVEL_MIN ? START_LEVEL_MIN : g_intent.fan;
    if (g_sr900.startRoast(g_intent.roast_min, g_intent.cool_min, heat, fan,
                           g_intent.auto_stop_code, g_intent.cool_fan)) {
      g_startIssued = true;
      // START cannot carry 0. Queue the real intent so heat/fan 0 is written
      // once the roaster reports roasting.
      g_needHeat = g_intent.heat != heat;
      g_needFan = g_intent.fan != fan;
      if (g_needHeat) {
        g_pending = PendingWrite::Heat;
      } else if (g_needFan) {
        g_pending = PendingWrite::Fan;
      } else {
        g_pending = PendingWrite::None;
      }
      markWrite(now);
    }
    return;
  }

  if (g_pending == PendingWrite::Heat) {
    if (!statusKnown(st) || (g_startIssued && st.roaster_state == ROASTER_IDLE)) {
      return;
    }
    if (st.roaster_state != ROASTER_ROASTING) {
      g_needHeat = false;
      g_pending = g_needFan ? PendingWrite::Fan : PendingWrite::None;
      return;
    }
    if (g_sr900.setHeat(g_intent.heat)) {
      g_needHeat = false;
      g_pending = g_needFan ? PendingWrite::Fan : PendingWrite::None;
      markWrite(now);
    }
    return;
  }

  if (g_pending == PendingWrite::Fan) {
    if (!statusKnown(st) || (g_startIssued && st.roaster_state == ROASTER_IDLE)) {
      return;
    }
    if (st.roaster_state != ROASTER_ROASTING) {
      g_needFan = false;
      g_pending = g_needHeat ? PendingWrite::Heat : PendingWrite::None;
      return;
    }
    if (g_sr900.setFan(g_intent.fan)) {
      g_needFan = false;
      g_pending = g_needHeat ? PendingWrite::Heat : PendingWrite::None;
      markWrite(now);
    }
    return;
  }

  if (g_pending == PendingWrite::Stop) {
    if (statusKnown(st) && st.roaster_state == ROASTER_IDLE) {
      g_pending = PendingWrite::None;
      return;
    }
    if (g_sr900.stopRoast(g_intent.cool_min)) {
      g_pending = PendingWrite::None;
      markWrite(now);
    }
  }
}

/**
 * @brief Set or clear @ref FAULT_WATCHDOG. Does not change the roaster.
 * @param now Current millis().
 * @param link Accepted-command timestamps.
 */
void updateWatchdog(uint32_t now, const UdpLinkState &link) {
  const Sr900Status st = g_sr900.status();
  const bool armed = (g_haveIntent && g_intent.mode == MODE_ROAST) ||
                     st.roaster_state == ROASTER_ROASTING;
  if (!armed || !link.have_command) {
    if (g_watchdog && link.have_command &&
        (now - link.last_command_ms) < WATCHDOG_MS) {
      g_watchdog = false;
    }
    return;
  }
  if ((now - link.last_command_ms) < WATCHDOG_MS) {
    g_watchdog = false;
    return;
  }
  if (!g_watchdog) {
    Serial.println("Watchdog: no accepted command for 500 ms, holding last outputs");
  }
  g_watchdog = true;
}

}  // namespace

/** @brief Forget desired state and any queued write. */
void bridgeBegin() {
  g_pending = PendingWrite::None;
  g_lastWriteMs = 0;
  g_watchdog = false;
  g_localCool = false;
  g_coolIssued = false;
  g_startIssued = false;
  g_haveIntent = false;
  g_needHeat = false;
  g_needFan = false;
  g_bleReady = false;
  g_resync = false;
  g_seenCommandGen = 0;
  g_intent = Intent{};
  g_seenSettingsSeq = 0;
  g_haveSettingsSeq = false;
  g_needSettings = false;
}

/** @brief Start emergency cool from the board button. */
void bridgeRequestLocalCool() {
  Serial.println("Local button: emergency cool");
  g_localCool = true;
  g_startIssued = false;
  queueCool();
}

/** @brief Accept new commands, update the watchdog, and try one write. */
void bridgeLoop() {
  const uint32_t now = millis();
  const UdpLinkState link = udpLinkState();
  const Sr900Status st = g_sr900.status();
  const bool ready = g_sr900.ready();

  if (ready && !g_bleReady) {
    g_resync = true;
  }
  if (!ready) {
    g_bleReady = false;
  } else {
    g_bleReady = true;
  }

  if (st.start_refused) {
    g_startIssued = false;
    if (g_pending == PendingWrite::Start) {
      g_pending = PendingWrite::None;
    }
  }

  if (link.have_command && link.command_gen != g_seenCommandGen) {
    g_seenCommandGen = link.command_gen;
    const Intent next = intentFrom(link.last_command);
    if (!g_haveIntent || !sameIntent(next, g_intent)) {
      acceptIntent(next, st);
    } else {
      g_intent.settings = next.settings;
      g_intent.settings_seq = next.settings_seq;
      g_intent.cool_fan = next.cool_fan;
    }
    if (!g_haveSettingsSeq) {
      g_haveSettingsSeq = true;
      g_seenSettingsSeq = next.settings_seq;
    } else if (next.settings_seq != g_seenSettingsSeq) {
      g_seenSettingsSeq = next.settings_seq;
      g_needSettings = true;
    }
  }

  updateWatchdog(now, link);

  if (ready && g_resync) {
    applyResync(st);
  }
  if (ready) {
    applyPending(now);
  }
  if (ready && g_needSettings && writeDue(now)) {
    if (st.roaster_state == ROASTER_IDLE && !st.status_cooling) {
      if (g_sr900.applySettings(g_intent.settings)) {
        g_needSettings = false;
        markWrite(now);
      }
    } else if (st.roaster_state == ROASTER_ROASTING || st.roaster_state == ROASTER_COOLING ||
               st.status_cooling) {
      g_needSettings = false;
    }
  }
}

/**
 * @brief Fill telemetry from the roaster and the UDP link.
 * @param pkt Destination. Ignored when null.
 */
void bridgeFillTelemetry(Telemetry *pkt) {
  const Sr900Status st = g_sr900.status();
  const UdpLinkState link = udpLinkState();
  Telemetry out{};
  out.control_loopback_fb = link.control_loopback_fb;
  out.status_seq = st.status_seq;
  out.ble_state = st.ble_state;
  out.roaster_state = st.roaster_state;
  out.bt_f = st.bt_f;
  out.et_f = st.et_f;
  out.heat = st.heat;
  out.fan = st.fan;
  out.active_f = st.active_f;
  out.event_bits = st.event_bits;
  out.last_reply = st.last_reply;
  out.base_temp_f = st.base_temp_f;
  out.fw_major = st.fw_major;
  out.fw_minor = st.fw_minor;
  out.fw_patch = st.fw_patch;
  out.ble_chip = st.ble_chip;
  out.thermistor_flag = st.thermistor_flag;
  out.roast_time_s = st.roast_time_s;
  if (st.last_status_ms == 0) {
    out.status_age_ms = 65535;
  } else {
    const uint32_t age = millis() - st.last_status_ms;
    out.status_age_ms = age > 65535u ? 65535u : static_cast<uint16_t>(age);
  }
  uint16_t faults = 0;
  if (g_watchdog) {
    faults |= FAULT_WATCHDOG;
  }
  if (st.ble_state != BLE_STATE_READY) {
    faults |= FAULT_BLE_DOWN;
  }
  if (st.token_fault) {
    faults |= FAULT_TOKEN;
  }
  if (WiFi.status() != WL_CONNECTED) {
    faults |= FAULT_WIFI_DOWN;
  }
  if (st.handshake_fault) {
    faults |= FAULT_HANDSHAKE;
  }
  if (g_localCool) {
    faults |= FAULT_LOCAL_COOL;
  }
  faults |= link.cmd_range_fault;
  if (st.settings_timeout) {
    faults |= FAULT_SETTINGS_TIMEOUT;
  }
  if (st.event_bits & EVENT_NO_ZERO_CROSSING) {
    faults |= FAULT_NO_ZERO_CROSSING;
  }
  out.fault_bits = faults;
  out.rx_crc_errors = link.rx_crc_errors;

  if (pkt != nullptr) {
    *pkt = out;
  }
}
