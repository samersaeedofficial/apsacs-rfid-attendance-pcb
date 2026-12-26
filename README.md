# APSACS Connect — Smart RFID Attendance Hardware (v2.2)

## What is this project?

This is a Smart Attendance IOT Device. Students, Teachers and even staff can mark attendance from this hardware, student can tap their rfid card and mark attendance and beacuse of fingerprint feature teacher and staff even mark attendance by fingerprint.

## Why did I build it?

My Core Purpose behind building this project is that I want to implement this hardware in my school beacuse currently my school APSACS NMC Bahawalpur still working with paper work and registers which are so manual and I want to make a device that make these manual works automated

## How does it work?

The Working of this hardware is simple, I use esp32 as microcontroller, When this device on then it firstly connect to wifi (the wifi which is pre listed in esp32) and after connecting to wifi it fetch all data from database with secure encrption and this device write all attendance on database, I also build a complete school management web app (APSACS CONNECT) from which teachers and principal and all other staff (allowed staff) can see attendance.
If it cannot connect to any wifi then as fallback its auto open hotspot with password(and this password is only knowned by adminstators) from which any admin can change wifi name and password so that this hardware only connect to that wifi
and when this device is offline it still mark attendance and beacuse of esp32 it store data on it memory and when online then it sync automaticaly
Students cards and fingerprint ids are pre defined in database from that my app (APSACS CONNECT).

## Photos & Renders

![3D Case Isometric View](images/cad-isometric.png)
![3D Case Top View](images/cad-top.png)
![3D Case Bottom Isometric View](images/cad-bottom-iso.png)
![3D Case Bottom View](images/cad-bottom.png)

## CAD Link (Onshape)

https://cad.onshape.com/documents/9b0aea9cbe21b3172e24f590/w/020d8dc85215d6b83bc9f98d/e/6582ef9e69a1e40d477a27fd?renderMode=0&uiState=6b268efd89f1e413b2a1b2b0

## Bill of Materials (BOM)

See [BOM.csv](BOM.csv) for full itemized pricing and links.

## Firmware (ESP32-WROOM-32E)

The complete production firmware is located in [`firmware/smart_attendance_esp32.cpp`](firmware/smart_attendance_esp32.cpp):
- **Dual Connectivity & Captive Portal:** Wi-Fi (`ESP32`), wired **W5500 Ethernet**, and fallback SoftAP hotspot (`192.168.4.1`) for credential updates.
- **Identification & Short-Leave Check-OUT:** Reads **PN532 SPI RFID** cards (students) and **R503Pro UART** fingerprints (`1..1500` slots for teachers/staff), supporting morning check-in and post-10:00 AM approved short-leave check-out synced with Supabase.
- **16x2 I2C LCD & Offline Failover:** Displays `"Scan Card/Finger"` + live PKT date/time (`DD Mon| HH:MM AM`), switches to `"Wifi Not Conn..."` / `"But You can Scan"` when offline using **SPIFFS** roster + **DS3231 RTC** queue persistence, and manages **18650 UPS** telemetry (`Charging!!!`, `<= 15% Battery is Dead`, `<= 6%` 5-second countdown deep sleep).

## Virtual Hardware Simulator & Testing

See [`simulation/README.md`](simulation/README.md) and [`simulation/virtual_terminal.py`](simulation/virtual_terminal.py) to test the full hardware UI, live Supabase RPCs, fingerprint enrollment, and battery states without physical boards:

```bash
python3 simulation/virtual_terminal.py
```

## Build Journal

See [`JOURNAL.md`](JOURNAL.md) for the complete chronological hardware, PCB, CAD, and BOM log (`30h 42m` total logged time).
