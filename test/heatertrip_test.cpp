// Tests for Dimplex-Control/heatertrip.h (plain C++, no Arduino needed).
// Build and run:  g++ -std=c++17 -Wall -Wextra -I Dimplex-Control test/heatertrip_test.cpp -o /tmp/heatertrip_test && /tmp/heatertrip_test
#include <cstdio>
#include "heatertrip.h"

static int g_failed = 0, g_checks = 0;
#define CHECK(cond) do { g_checks++; if (!(cond)) { g_failed++; printf("FAIL line %d: %s\n", __LINE__, #cond); } } while (0)

// One poll: effect, heater, setpoint (0 when the heater is off), temperature in tenths.
static bool poll(HeaterTrip &t, bool effect, bool heater, int sp, int temp, uint32_t ms) { return heaterTripUpdate(t, effect, heater, sp, temp, ms); }

int main() {
  uint8_t r[3];
  r[0] = 0x01; r[1] = 0x1a; r[2] = 0x07; CHECK(heaterTripTempTenths(r) == 267);        // 26.7 C
  r[0] = 0x01; r[1] = 0x00; r[2] = 0x00; CHECK(heaterTripTempTenths(r) == -1);
  r[0] = 0x00; r[1] = 0x1a; r[2] = 0x07; CHECK(heaterTripTempTenths(r) == -1);

  // --- the morning of 4 Dec: heater on for a long time, then off by itself at 26.7 C, setpoint 20, effect still on ---
  HeaterTrip t; heaterTripReset(t);
  for (uint32_t i = 0; i < 20; i++) CHECK(!poll(t, true, true, 20, 255 + i, i * 5000));
  CHECK(!poll(t, true, false, 0, 267, 100000));                                      // first "off": not yet
  CHECK(!t.tripped);
  CHECK(poll(t, true, false, 0, 268, 105000));                                       // second: trip
  CHECK(t.tripped && t.tripTempTenths == 268 && t.tripSetpoint == 20 && t.tripAtMs == 105000);
  CHECK(!poll(t, true, false, 0, 270, 110000)); CHECK(t.tripped);                    // reported once, stays latched
  CHECK(!poll(t, true, false, 0, 270, 115000)); CHECK(t.tripped);
  CHECK(!poll(t, true, true, 20, 265, 120000)); CHECK(!t.tripped);                   // heater started again: cleared
  CHECK(poll(t, true, false, 0, 270, 125000) == false);                              // a second trip needs two reads again
  CHECK(poll(t, true, false, 0, 270, 130000) && t.tripped);

  // --- everything off by the user or the fireplace (effect off): no trip, and a latched trip is acknowledged ---
  heaterTripReset(t);
  poll(t, true, true, 21, 250, 0);
  CHECK(!poll(t, false, false, 0, 250, 5000)); CHECK(!poll(t, false, false, 0, 250, 10000)); CHECK(!t.tripped);
  heaterTripReset(t);
  poll(t, true, true, 21, 250, 0); poll(t, true, false, 0, 270, 5000); CHECK(poll(t, true, false, 0, 270, 10000));
  poll(t, false, false, 0, 270, 15000); CHECK(!t.tripped);

  // --- the bridge switched the heater off itself (user, thermostat, program, fail-safe): no trip ---
  heaterTripReset(t);
  poll(t, true, true, 20, 250, 0);
  heaterTripExpectOff(t);
  CHECK(!poll(t, true, false, 0, 255, 5000)); CHECK(!poll(t, true, false, 0, 255, 10000)); CHECK(!poll(t, true, false, 0, 255, 15000)); CHECK(!t.tripped);
  poll(t, true, true, 20, 255, 20000);                                               // on again: a later real trip is still seen
  poll(t, true, false, 0, 270, 25000); CHECK(poll(t, true, false, 0, 270, 30000));

  // --- an expected off that never happened (heater was already off) must not hide a later trip ---
  heaterTripReset(t);
  heaterTripExpectOff(t);
  poll(t, true, false, 0, 200, 0);
  poll(t, true, true, 20, 210, 5000);                                                // heater on: the flag is cleared
  poll(t, true, false, 0, 270, 10000); CHECK(poll(t, true, false, 0, 270, 15000));

  // --- first readings after a connect: heater is already off, nothing was seen on: no trip ---
  heaterTripReset(t);
  for (uint32_t i = 0; i < 10; i++) CHECK(!poll(t, true, false, 0, 200, i * 5000));
  CHECK(!t.tripped);

  // --- one odd reading (heater "off" for one poll, then on again) is not a trip ---
  heaterTripReset(t);
  poll(t, true, true, 20, 250, 0); CHECK(!poll(t, true, false, 0, 250, 5000)); CHECK(!poll(t, true, true, 20, 250, 10000)); CHECK(!t.tripped);
  CHECK(!poll(t, true, false, 0, 250, 15000)); CHECK(!t.tripped);                    // the counter started over

  printf("%d checks, %d failed\n", g_checks, g_failed);
  return g_failed ? 1 : 0;
}
