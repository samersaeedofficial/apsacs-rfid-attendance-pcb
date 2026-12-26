# APSACS Smart Attendance v2.2 — Simulation & Testing Suite

Everything needed to **virtually test** and **compile** the v2.2 custom PCB firmware (`/firmware/smart_attendance_esp32.cpp`) without physical hardware yet.

## 1. Interactive Virtual Hardware + Live Supabase Simulator (Recommended)
No extra Python libraries or Arduino tools required. Connects directly to your live **APSACS Connect** Supabase backend (`esp32_heartbeat`, `esp32_get_rfid_roster`, `esp32_get_fp_roster`, `esp32_mark_rfid_tap`, `esp32_mark_fp_tap`, `esp32_fp_poll_command`, `esp32_update_fp_enroll_step`).

```bash
python3 virtual_terminal.py
```
Then open **http://127.0.0.1:5055** in your browser:
- **16x2 LCD + WS2812B + Red/Green LEDs + Buzzer (No Slide; `...` Only When `> 16` Chars):**
  - Online Idle: `Scan Card/Finger` / `26 Dec| 08:15 AM` (live PKT clock).
  - Offline Mode Idle: `Wifi Not Conn...` (`Wifi Not Connected` fitted to 16 chars) / `But You can Scan` (local cards & fingerprints keep scanning & queueing).
  - Check-IN: `<Name>` (auto `...` if `> 16` chars, e.g. `Muhammad Mate...`) / `IN: 07:55 AM`.
  - Pre-10:00 AM Re-tap / Post-OUT Re-tap: `<Name>` / `Already Marked!!`.
  - Short-Leave Check-OUT (`>= 10:00 AM` Students & Teachers/Staff):
    - Approved Short Leave in APSACS Connect: `<Name>` / `OUT: 01:30 PM`.
    - No Approved Short Leave: `<Name>` / `No Short Leave!`.
  - Unknown Card / Fingerprint: `Unknown User!` / `Contact Admin`.
  - Battery States: USB plug/unplug shows `Charging!!!` or `Discharged!!!` / `Percentage: XX%`; `<= 15%` unplugged replaces idle LCD with `Battery is Dead` / `Percentage: XX%` while keeping attendance active; `<= 6%` unplugged triggers a 5-second `Power Off in 5s` countdown into Deep Sleep until USB wake.
- **Clock & Weekday Presets:** Override Date & PKT Time (`07:55 AM (IN)`, `01:30 PM (OUT)`, or `Live Clock`) to test Check-IN vs Short-Leave Check-OUT and weekend behavior anytime.
- **R503Pro Fingerprint & PN532 RFID:** Tap real student cards from DB, scan staff fingerprint slots (`1..1500`), or run full live Web App fingerprint enrollment (`step_1 -> lift -> step_2 -> completed`).
- **Offline SPIFFS Queue:** Go Offline, tap cards/fingers (persisted in `sim_flash_queue.json`), go Online to watch FIFO sync.

Automated smoke & state-machine test:
```bash
python3 virtual_terminal.py --self-test
```

## 2. Arduino CLI & PlatformIO Compilation (Real PCB + Virtual Builds)
Using bundled Arduino CLI (or PlatformIO inside `simulation/`):
```bash
# Real 4-Layer PCB Hardware build
pio run -e esp32_pcb_v2

# Virtual Simulation build (adds Serial triggers: TAP:, FP:, BAT:, CHG:, OFFLINE:)
pio run -e sim_virtual

# Upload when real ESP32 arrives on USB:
pio run -e esp32_pcb_v2 -t upload
```

## 3. Wokwi Circuit Simulation (`diagram.json` + `wokwi.toml`)
1. Open `simulation/` in VS Code with the **Wokwi Simulator** extension (or upload `diagram.json` + `firmware/smart_attendance_esp32.cpp` on `wokwi.com`).
2. Start simulation: ESP32 connects via `Wokwi-GUEST` Wi-Fi to Supabase, drives the real `16x2 I2C LCD`, `DS3231 RTC`, `WS2812B`, `Red/Green LEDs`, `Buzzer`, `IO33 Wi-Fi Button`, `IO34 Battery Potentiometer`, and `IO35 USB Charging Switch`.
3. Send virtual card/fingerprint commands over the Serial Monitor:
   - `TAP:A1B2C3D4`
   - `FP:1`
   - `FP_TOUCH` / `FP_LIFT` (during active Web App fingerprint enrollment)
   - `BAT:3.40` / `CHG:0` / `OFFLINE:1`
   - `WIFI_PORTAL`
