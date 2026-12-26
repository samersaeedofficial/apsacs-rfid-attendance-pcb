# APSACS Smart Attendance v2.0 — Simulation & Testing Suite

Everything needed to **virtually test** and **compile** the v2.0 custom PCB firmware (`/firmware/smart_attendance_esp32.cpp`) without physical hardware yet.

## 1. Interactive Virtual Hardware + Live Supabase Simulator (Recommended)
No extra Python libraries or Arduino tools required. Connects directly to your live **APSACS Connect** Supabase backend (`esp32_heartbeat`, `esp32_get_rfid_roster`, `esp32_get_fp_roster`, `esp32_mark_rfid_tap`, `esp32_mark_fp_tap`, `esp32_fp_poll_command`, `esp32_update_fp_enroll_step`).

```bash
python3 virtual_terminal.py
```
Then open **http://127.0.0.1:5055** in your browser:
- **16x2 LCD + WS2812B + Red/Green Panel LEDs + Audio Buzzer** mirror exact firmware states.
- **PN532 RFID Reader:** Tap any real student card loaded from Supabase, generate unknown UIDs, or test **Pairing Mode**.
- **R503Pro Fingerprint Touch Pad:** Scan existing staff slots (`1..1500`) OR enroll a staff member live when triggered from **APSACS Connect -> Attendance -> Fingerprints** (`step_1 -> lift -> step_2 -> completed`).
- **Offline SPIFFS Queue + Battery Slider + Weekday Override:** Go Offline, tap cards/fingers (saved in `sim_flash_queue.json`), go Online to watch FIFO sync, or test **Today vs Weekday Date** if testing on Saturday/Sunday.

Automated smoke test:
```bash
python3 virtual_terminal.py --self-test
```

## 2. PlatformIO Firmware Compilation (Real PCB + Wokwi Builds)
Inside `simulation/`:
```bash
# Real 4-Layer PCB Hardware build (PN532 SPI + R503Pro UART + W5500 + DS3231 + LCD)
pio run -e esp32_pcb_v2

# Virtual Simulation build (adds Serial triggers: TAP:<UID>, FP:<SLOT>, FP_TOUCH, BAT:<V>)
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
   - `BAT:3.10` / `CHG:0`
   - `STATUS`
