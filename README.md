# Dimplex Opti-myst BLE bridge (ESP32)

Control a **Dimplex Opti-myst electric fireplace** from your browser and from **Home Assistant**, using an ESP32 that talks to the fireplace over Bluetooth LE. The bridge replaces the Bluetooth remote, or runs next to it: one button releases the Bluetooth link so the original remote works again.

Built and tested on a **Dimplex Engine 56/600** (Pro Range, ENG56-600, firmware EP4120). It is based on the work of Lammerink (see below), who used a different model. Other Pro Range models probably work, but nothing here has been verified on them.

## Features

- **Fireplace control:** flame effect on/off, flame level F1–F6, heater on/off, setpoint, heater power low/high (0.9 / 1.8 kW).
- **Temperature control in the bridge:** the fireplace's own thermostat does not regulate reliably, so the bridge can do it itself, with hysteresis. Three modes, chosen on the Settings page: *Fireplace thermostat* (the bridge only switches the heater on and off), *Room sensor (MQTT)* and *Internal sensor*. See "Temperature control" below.
- **One-press heating:** *Heating On* on the web page switches the flame effect on first when it is off, and then starts the heater. The separate *Flame effect* and *Heating* buttons stay, so you can still do it step by step. Over MQTT (Home Assistant) the heater still only starts when the flame effect is already on.
- **Low water:** the bridge watches register `0x003c`, which falls from about 1000 to 3 when the mist maker is out of the water, and publishes `ON`/`OFF` on `dimplex/low_water/state` as the Home Assistant binary sensor *Low water*. It needs the flame effect to be on, switches on after 10 s of dry readings and off after 15 s of wet readings, and shows a red notice on the Main page. The fireplace switches the flame effect off by itself; the bridge only reports.
- **Heater switched off by the fireplace:** when the heater falls back to off while the flame effect stays on and the bridge did not ask for it (the fireplace's protection, probably over-temperature, for example a chair in front of it), the Main page shows a red notice with the internal temperature and the fireplace setpoint, the event is logged (tag `trip`), and the bridge does not start the heater again by itself: switch the heating on again after removing the cause. The fireplace gives no reason, so the notice says "probably". Requirements and design: `docs/design.md`, section 1 and 5.9.
- **Weekly program:** the bridge switches the fireplace on and off at programmed days and times, independent of Home Assistant and of manual operation: every moment is carried out, also after you used the fireplace by hand in between. A rule is a set of weekdays with an on time and an off time (it may run past midnight), or with an off time only (switch the fireplace off at a fixed time, for example at bedtime; it does nothing when the fireplace is already off); you add and delete rules yourself on the *Program* page (up to 20, they may not overlap) and can switch a rule or the whole program off. *On* starts the flame effect and the heating with the current settings, *off* switches everything off. If the fireplace cannot be reached the bridge tries for 5 minutes. The program survives a restart; moments missed while the bridge was off are not caught up. In Home Assistant there is a *Program* switch. The time zone (with summer time) is set on the Settings page.
- **Smart heater power (Auto):** an *Auto heater power* setting on the Settings page lets the bridge choose low or high heater power from the temperature: high when the temperature is at least 1.1 °C below the setpoint, back to low when it is within 1.0 °C (both adjustable). While Auto is on, the manual Low/High choice is switched off. Needs a temperature sensor mode (not in the mode *Fireplace thermostat*). Requirements and design: `docs/design.md`, section 1 and 5.8.
- **Web interface** at `http://dimplex-control.local/` with four pages:
  - **Main:** Bluetooth link (with the error code of the last failed connect attempt while connecting), flame effect, volume (only when *My fireplace has sound* is on), heating, setpoint, thermostat status, room temperature and the internal temperature.
  - **Program:** the weekly program: the list of rules, a form to add one, and a switch for the whole program. At the top it shows the clock the bridge works with (weekday, date, time) and the NTP status including the last sync.
  - **Settings:** time zone, flame level, heater power, temperature control mode with margins and time-out, the setting "My fireplace has sound" (the volume register exists on every unit, so the bridge cannot see this itself), choosing the fireplace (scan or enter the address and passkey) and a factory reset.
  - **Debug:** CSV status log download, the registers that are not understood yet (`0x003c`, `0x0063`, and the watched `0x0051`, `0x0026`, `0x0036`, `0x0024`), temperature history, connection and system info, and the versions of the ESP32 board package, ESP-IDF and NimBLE-Arduino (also in the boot log). The raw MQTT sensor and the CSV log show the same registers; registers that are understood are not repeated there.
- **MQTT with Home Assistant auto-discovery:** switches for the fireplace, heater and Bluetooth link, numbers for flame level and setpoint, a select for heater power (low/high, `dimplex/heater_power/set`), and sensors for internal temperature and raw registers (only the registers that are not understood yet). Volume and Sound are only offered when you switch on *My fireplace has sound* on the Settings page. Model and firmware read from the fireplace appear on the device page.
- **Responsive:** web, BLE and MQTT run in separate FreeRTOS tasks, so a slow broker or a fireplace that is out of range does not freeze the page.
- **Installable as an app:** add the web interface to the home screen of an iPhone or Android phone so it opens full screen with its own icon (see below).
- **Diagnostics:** the Debug page and Home Assistant show why the bridge last restarted, how many starts there have been and health values such as uptime, memory and Wi-Fi signal. The last log lines before a crash survive the restart.
- **Status LED:** blink codes show Wi-Fi, MQTT and Bluetooth state (optional external LEDs per connection).
- **Setup without re-flashing:** Wi-Fi, MQTT broker and fireplace are configured through a captive portal (`Dimplex-Setup`) and stored in flash.
- The fireplace clock is set from NTP every time the bridge connects.

## What you need

- An ESP32 board (developed on the *ESP32 Dev Module*).
- Arduino IDE (or compatible) with the ESP32 board package and these libraries: **NimBLE-Arduino 2.x**, **PubSubClient** (2.8 or newer), **WiFiManager**.
- **ESP32 board package:** tested with 3.3.13 (NimBLE-Arduino 2.3.9) and with **4.0.0 (NimBLE-Arduino 2.5.2)**. With board package 4.0.0 and NimBLE-Arduino 2.5.1 the Bluetooth connection to the fireplace failed at once (`connect failed after 0 ms, error 0`); core 4.0 has a rewritten Bluetooth layer (see NimBLE-Arduino issues 1199 and 1219). The sketch therefore includes `esp32-hal-alloc-ble-mem.h` when the core has it; it is not known yet whether NimBLE-Arduino 2.5.2 alone is enough. Switch off automatic updates of the board package and the libraries if you want to stay on a tested combination. The Debug page and the boot log show the versions in use; if the BLE stack does not start, the log says `BLE init FAILED`.
- An MQTT broker (for example the Mosquitto add-on in Home Assistant) if you want Home Assistant integration. The web interface works without it.
- The **pairing passkey** of your fireplace (see below).

## Getting started

1. Open `Dimplex-Control/Dimplex-Control.ino` in the Arduino IDE (the folder also contains `icons.h`, which shows up as a second tab) and check the settings at the top: the time zone string in `loop()` (default is Central European Time), and the default fireplace address, passkey and MQTT credentials. You can also change these later in the setup portal.
2. Flash the sketch to the ESP32.
3. On first boot (or after a factory reset) the ESP32 opens the Wi-Fi network **Dimplex-Setup** (password `dimplex123`). Join it, choose your Wi-Fi network and enter the MQTT broker, the fireplace and the passkey. Leave the fireplace address empty to detect it automatically by its Bluetooth name (`FI####<Dimplex>`).
4. Open `http://dimplex-control.local/` (or the IP address in the serial log).
5. In Home Assistant the device **Dimplex Control** appears automatically through MQTT discovery. The web interface carries the same name.

**The passkey is different for every fireplace.** You get it by sniffing the pairing between the original remote and the fireplace and cracking it. Lammerink's repository describes how.

The fireplace accepts only **one Bluetooth connection at a time**. While the bridge is connected the original remote cannot connect: press *Released (use remote)* on the Main page (or switch off the *Bluetooth link* in Home Assistant) and the remote works again.

## Install on your phone

The web interface can be put on the home screen of a phone, so it opens like an app: full screen, without an address bar, with the flame icon. It is the same web page, so the phone has to be on the same Wi-Fi network as the bridge.

**iPhone (Safari, or Chrome on iOS 16.4 and newer):** open `http://dimplex-control.local/`, tap the *Share* button and choose *Add to Home Screen*. This works over plain HTTP.

**Android (Chrome):** Chrome offers *Install app* only for pages served over HTTPS, and the bridge serves plain HTTP. Two ways around that:

1. *Allow it for this address* (simple, personal use): open `chrome://flags`, search for **Insecure origins treated as secure**, enter `http://dimplex-control.local` (or the bridge's IP address, exactly as you use it), set it to *Enabled* and restart Chrome. Then open the page and use the menu (three dots) → *Install app*.
2. *Serve it over HTTPS:* put a reverse proxy with a trusted certificate in front of the bridge (for example the Nginx or Caddy add-on of Home Assistant, or Nabu Casa remote access) and install the app from that address.

Without either, *Add to Home screen* in the Chrome menu still puts a shortcut with the icon on your home screen. Chrome may then open it as a normal browser tab instead of an app.

If your phone cannot resolve `dimplex-control.local`, use the bridge's IP address instead (give it a fixed address in your router so it does not change).

## LED codes

| Pattern | Meaning |
|---|---|
| fast blink | setup portal open |
| 1 flash + pause | no Wi-Fi |
| 2 flashes + pause | Wi-Fi ok, no MQTT broker |
| 3 flashes + pause | Wi-Fi and MQTT ok, no Bluetooth link to the fireplace |
| slow blink | everything ok, but Bluetooth released for the original remote |
| steady on | everything connected |

The onboard LED on GPIO 2 is used; many ESP32 boards have one. Set `LED_PIN_WIFI`, `LED_PIN_MQTT` and `LED_PIN_BLE` at the top of the sketch for one external LED per connection.

## Temperature control

The Settings page has three modes:

| Mode | What the bridge does |
|---|---|
| **Fireplace thermostat** (default) | Nothing special: the heater is switched on and off, the fireplace regulates itself. The setpoint is the fireplace's setpoint. |
| **Room sensor (MQTT)** | The bridge regulates on a room temperature it receives over MQTT. |
| **Internal sensor** | The bridge regulates on the sensor inside the fireplace. |

In the two bridge modes the heater switches **off** when the temperature reaches the setpoint plus a margin and **on** again when it has dropped to the setpoint minus a margin (hysteresis). Defaults: room sensor +0.3 / -0.3 °C; internal sensor +1.0 / -0.2 °C (the internal sensor lags, so it needs a wider band). Margins and the time-out are next to it on the same page. The **Heating** buttons on the web page and the **Heating control** switch in Home Assistant mean "I want heating": the heater may be off for a while because the temperature was reached, and the switch stays on. Whether the element is really on is a separate Home Assistant sensor, *Heater element* (`dimplex/heater_element/state`). The line under the buttons shows what the thermostat is doing.

- **Setpoint:** in a bridge mode the setpoint is the bridge's own, saved in flash (it survives a restart and power loss, and can be set with the heater off). The fireplace gets this value **plus 2 °C** (at most its maximum of 30 °C) as a back-up thermostat. With the same value its own thermostat, which follows the warm sensor inside the fireplace, switched the element off long before the room was warm. The 2 °C is a compromise between cutting out too early and never cutting out; the element can still be switched off by the fireplace before the room reaches the setpoint. After switching back to *Fireplace thermostat* the fireplace keeps the raised value until you change it or the heater is restarted.
- **Room temperature over MQTT:** publish the temperature in degrees as a plain number (for example `21.3`) to `dimplex/room_temperature/set`, **without retain**. Values that are not a number (`unavailable`, `21,5`, `21.5 C`) or are outside -30 to 60 °C are ignored and do not count as a new reading. Example Home Assistant automation: trigger on a state change of your room temperature sensor, action *mqtt.publish* with `topic: dimplex/room_temperature/set` and `payload: "{{ states('sensor.living_room_temperature') }}"`.
- **Fail-safe:** if no valid room temperature has arrived for the time-out (default 15 minutes, 1 to 240 on the Settings page), or none since the bridge started, the heater is switched off and the page says why. When a new temperature arrives the control continues by itself, until you switch the heater off.
- A heater that is running when no one asked for it (started with the remote, or after a restart of the bridge) is taken over by the control, so it never runs unregulated. Releasing the Bluetooth link ends the control.
- Home Assistant gets two extra sensors: *Temperature control* (the mode) and *Thermostat status* (`heating`, `target reached`, `no room temperature`, `off`, `not used`).

The fireplace's own thermostat and safety cut-outs stay active in all modes. Do not rely on the bridge for safety.

## About the temperature

The temperature the fireplace reports comes from a sensor **inside the fireplace**, not from the room. It rises quickly when the heater runs and keeps rising for a while after it is switched off. The fireplace has no room sensor, so use this value as the room temperature only through the *Internal sensor* mode, which accepts that it lags; for real room control use the *Room sensor (MQTT)* mode.

## Documentation

- [`design.md`](docs/design.md): the design of the project: external interfaces (Bluetooth, Wi-Fi, MQTT, web), program structure, key flows and design decisions.
- [`register-map.md`](docs/register-map.md): the GATT registers of the fireplace, with a confidence level per register.
- [`experiments.md`](docs/experiments.md): how the registers were found (dumps, comparisons, measurements).
- [`task-architecture.md`](docs/task-architecture.md): how the task layout was reviewed and specified (history; `design.md` describes the current state).

## Credits

This project builds on **[Lammerink/Dimplex-Optimyst-BLE](https://github.com/Lammerink/Dimplex-Optimyst-BLE)**. Go there to learn how the Bluetooth communication between remote and fireplace can be **sniffed and cracked** (to find the pairing passkey) and how the **register dumping** works (comparing the fireplace's registers before and after one change to find out what each register does). Lammerink's project was made for a different fireplace model (CAS400LNH); this one was made for the Dimplex Engine 56/600, so behaviour and register details can differ between models.

## How this was made

The firmware and the documentation in this repository were written with the help of [Claude](https://claude.ai) (an AI assistant from Anthropic), working from my own register dumps, sniffed traffic and test results. I tested the result on my own fireplace, but the code has not been through a formal review, so read it before you trust it with a heater.

## Disclaimer

This is a hobby project, not affiliated with or supported by Dimplex. It controls a heating appliance: test with the fireplace within reach and keep the power switch accessible. Writing to unknown registers is at your own risk. Use it at your own risk.
