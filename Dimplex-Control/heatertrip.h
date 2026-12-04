/*
 * Dimplex Control: detection of a heater that the fireplace switched off by itself (over-temperature protection).
 *
 * Plain C++ without Arduino, Bluetooth or MQTT calls, so it can be compiled and tested on a PC (test/heatertrip_test.cpp).
 *
 * WHAT IS SEEN
 *   On 4 Dec 2026 the heater of the fireplace switched itself off because the air flow was blocked by a chair. The status log
 *   (docs/experiments.md section 12) shows: heater `on` -> `off` and the setpoint 0x0018 -> 0 in one step, flame effect still on,
 *   while the internal temperature (0x0055) was only 26.7 C and the fireplace setpoint 20 C. So the temperature itself is not a
 *   usable signal (the normal thermostat cuts the element at about 25 C without touching the heater mode), but the *mode* of the
 *   heater falls back to off, and nobody asked for it.
 *
 * WHEN IS THERE A "TRIP"
 *   The heater was seen on, the flame effect is still on, and the heater is seen off in HEATER_TRIP_CONFIRM_READS consecutive
 *   readings, while the bridge did not switch it off itself (heaterTripExpectOff() was not called). The state stays on
 *   (latched) until the heater is on again or the flame effect is off (the user switched everything off, or the fireplace did so
 *   for another reason such as low water). Not counted as a trip:
 *     - the bridge or the user switched the heater or the fireplace off (expected),
 *     - the flame effect went off with the heater (everything off: low water, standby, the user),
 *     - the first readings after a (re)connect: nothing was seen "on" yet, so there is nothing to fall back from.
 *   The first reading of "off" after a trip is not repeated: one switch-off gives one trip.
 */
#pragma once
#include <stdint.h>

#define HEATER_TRIP_CONFIRM_READS 2      // consecutive "heater off" readings before it counts (one odd reading is not enough)

struct HeaterTrip {
  bool tripped;                          // the fireplace switched the heater off by itself and it has not been on since
  bool prevHeaterOn;                     // the previous reading showed the heater on
  bool offExpected;                      // the bridge asked for "heater off" (or "everything off"): the next off is not a trip
  uint8_t offReads;                      // consecutive readings "heater off, effect on" after prevHeaterOn
  int lastSetpointOn;                    // setpoint (C) last seen while the heater was on
  int tripTempTenths;                    // internal temperature (tenths of a degree) at the trip, -1 = not known
  int tripSetpoint;                      // fireplace setpoint (C) at the trip
  uint32_t tripAtMs;                     // millis() at the trip
};

static inline void heaterTripReset(HeaterTrip &t) {
  t.tripped = false; t.prevHeaterOn = false; t.offExpected = false; t.offReads = 0;
  t.lastSetpointOn = 0; t.tripTempTenths = -1; t.tripSetpoint = 0; t.tripAtMs = 0;
}

// Call just before the bridge writes "heater off" or "everything off", so the resulting off is not taken for a trip.
static inline void heaterTripExpectOff(HeaterTrip &t) { t.offExpected = true; }

// Internal temperature from register 0x0055 (`01 <degrees> <tenths>`) in tenths of a degree, or -1 when it is not a measurement.
static inline int heaterTripTempTenths(const uint8_t reg[3]) {
  if (reg[0] != 0x01 || reg[1] == 0) return -1;
  return reg[1] * 10 + reg[2] % 10;
}

// Call once after every complete read of the registers. effectOn = 0x0040 byte 0 is not 0; heaterOn = effect on and the heater
// mode register shows the heater on; setpoint = 0x0018 in C (0 while the heater is off); tempTenths from heaterTripTempTenths().
// Returns true when a trip has just been detected (once per trip); t.tripped keeps the state.
static inline bool heaterTripUpdate(HeaterTrip &t, bool effectOn, bool heaterOn, int setpoint, int tempTenths, uint32_t nowMs) {
  if (heaterOn) {                                    // running: nothing to report, and the next off is a new event
    t.tripped = false; t.offExpected = false; t.offReads = 0; t.prevHeaterOn = true;
    if (setpoint > 0) t.lastSetpointOn = setpoint;
    return false;
  }
  if (!effectOn) {                                   // everything off: acknowledged, nothing is regulated any more
    t.tripped = false; t.offExpected = false; t.offReads = 0; t.prevHeaterOn = false;
    return false;
  }
  if (!t.prevHeaterOn) return false;                 // heater was not on before (or the trip was already reported)
  if (t.offExpected) { t.prevHeaterOn = false; t.offExpected = false; t.offReads = 0; return false; }   // we asked for it
  if (t.offReads < 255) t.offReads++;
  if (t.offReads < HEATER_TRIP_CONFIRM_READS) return false;
  t.tripped = true; t.prevHeaterOn = false; t.offReads = 0;
  t.tripTempTenths = tempTenths; t.tripSetpoint = t.lastSetpointOn; t.tripAtMs = nowMs;
  return true;
}
