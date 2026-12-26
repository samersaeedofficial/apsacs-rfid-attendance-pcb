# APSACS Connect — Smart RFID Attendance Hardware (v2.0)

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
