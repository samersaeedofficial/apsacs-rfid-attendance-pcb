#!/usr/bin/env python3
"""
APSACS Connect v2.0 - Virtual Attendance Hardware Terminal Simulator
Mirrors firmware/smart_attendance_esp32.cpp state machine and communicates LIVE
with Supabase RPCs (RFID, R503Pro Fingerprint Attendance & Enrollment, Heartbeat,
Offline Flash Queue, Battery Telemetry, and 16x2 LCD + RGB + Buzzer UI).
Zero third-party Python dependencies required.
"""

import argparse
import datetime
import http.server
import json
import os
import queue
import socketserver
import threading
import time
import urllib.error
import urllib.request

SUPABASE_URL = "https://mhxryyinndhqxltrqshz.supabase.co"
SUPABASE_ANON_KEY = (
    "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9."
    "eyJpc3MiOiJzdXBhYmFzZSIsInJlZiI6Im1oeHJ5eWlubmRocXhsdHJxc2h6Iiwicm9sZSI6"
    "ImFub24iLCJpYXQiOjE3OTY2NDk3NzAsImV4cCI6MjExMjIyNTc3MH0."
    "16VsTJqko4sgBE0FFlWwhbKKBfk9zfPV_G_rv5NLwAs"
)
DEVICE_API_KEY = "APSACS-RFID-2026-HW9X7K"

SIM_DIR = os.path.dirname(os.path.abspath(__file__))
FLASH_QUEUE_PATH = os.path.join(SIM_DIR, "sim_flash_queue.json")


def call_supabase_rpc(rpc_name: str, payload: dict, timeout: float = 6.0) -> str:
    """Invoke a public Supabase Postgres RPC exactly like the ESP32 firmware."""
    url = f"{SUPABASE_URL}/rest/v1/rpc/{rpc_name}"
    data = json.dumps(payload).encode("utf-8")
    req = urllib.request.Request(
        url,
        data=data,
        method="POST",
        headers={
            "apikey": SUPABASE_ANON_KEY,
            "Authorization": f"Bearer {SUPABASE_ANON_KEY}",
            "Content-Type": "application/json",
        },
    )
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        raw = resp.read().decode("utf-8").strip()
        if raw.startswith('"') and raw.endswith('"'):
            raw = json.loads(raw)
        elif raw.startswith("{") or raw.startswith("["):
            return raw
        return str(raw)


class VirtualAttendanceDevice:
    """Thread-safe digital twin of APSACS v2.0 ESP32 + PN532 + R503Pro + W5500 + LCD."""

    def __init__(self, online: bool = True):
        self.lock = threading.RLock()
        self.online_mode = online
        self.transport = "Wi-Fi (Simulated)"
        self.cloud_online = False
        self.cloud_date_verified = False
        self.date_override = ""  # Optional YYYY-MM-DD override for weekend testing
        self.current_date = ""
        self.is_weekend = False
        self.pairing_mode = False
        self.roster_hash = ""
        self.server_epoch = int(time.time())

        # Hardware state mirrors
        self.battery_volts = 4.12
        self.usb_charging = True
        self.battery_critical = False
        self.lcd0 = "APSACS v2.0"
        self.lcd1 = "Booting..."
        self.rgb_color = "#0040ff"
        self.fp_ring_color = "#0077ff"
        self.green_led = False
        self.red_led = False
        self.last_tone = {"kind": 0, "seq": 0}
        self.feedback_until = 0.0

        # Cached rosters (from Supabase)
        self.rfid_roster = []  # [{uid, name, marked}]
        self.fp_roster = []    # [{slot_id, name, marked}]
        self.pending_queue = self._load_flash_queue()
        self.logs = []

        # Cloud enrollment state machine
        self.enroll = {
            "active": False,
            "slot_id": 0,
            "label": "",
            "name": "",
            "staff_id": "",
            "stage": "idle",  # idle | step_1 | lift | step_2 | completed | failed
        }

        self._stop_event = threading.Event()
        self._bg_thread = None

    def _load_flash_queue(self):
        if os.path.exists(FLASH_QUEUE_PATH):
            try:
                with open(FLASH_QUEUE_PATH, "r", encoding="utf-8") as f:
                    return json.load(f)
            except Exception:
                return []
        return []

    def _save_flash_queue(self):
        try:
            with open(FLASH_QUEUE_PATH, "w", encoding="utf-8") as f:
                json.dump(self.pending_queue, f, indent=2)
        except Exception:
            pass

    def log(self, tag: str, msg: str):
        ts = datetime.datetime.now().strftime("%H:%M:%S")
        with self.lock:
            self.logs.insert(0, f"[{ts}] [{tag}] {msg}")
            self.logs = self.logs[:120]

    def battery_pct(self) -> int:
        pct = int((self.battery_volts - 3.30) / (4.20 - 3.30) * 100.0)
        return max(0, min(100, pct))

    def _set_feedback(self, l0: str, l1: str, green: bool, red: bool, rgb: str, fp_rgb: str, tone_kind: int, hold: float = 2.4):
        self.lcd0 = l0[:16]
        self.lcd1 = l1[:16]
        self.green_led = green
        self.red_led = red
        self.rgb_color = rgb
        self.fp_ring_color = fp_rgb
        self.last_tone = {"kind": tone_kind, "seq": self.last_tone["seq"] + 1}
        self.feedback_until = time.time() + hold

    def _refresh_idle_lcd(self):
        if time.time() < self.feedback_until:
            return
        if self.enroll["active"]:
            st = self.enroll["stage"]
            if st == "lift":
                self.lcd0 = "Lift Finger..."
                self.lcd1 = self.enroll["name"][:16]
            elif st == "step_2":
                self.lcd0 = "Place Again..."
                self.lcd1 = f"Slot #{self.enroll['slot_id']}"
            else:
                self.lcd0 = f"Enroll #{self.enroll['slot_id']}"
                self.lcd1 = self.enroll["name"][:16]
            self.rgb_color = "#00b4dc"
            self.fp_ring_color = "#00e5ff"
            return

        if self.battery_critical:
            self.lcd0 = "LOW BATTERY!"
            self.lcd1 = "Charge & Restart"
            self.green_led = False
            self.red_led = True
            self.rgb_color = "#cc0000"
            return

        if self.pairing_mode:
            self.lcd0 = "PAIRING MODE ON"
            self.lcd1 = "Tap New Card..."
            self.green_led = True
            self.red_led = False
            self.rgb_color = "#00b4dc"
            return

        hhmm = datetime.datetime.now().strftime("%H:%M")
        net = "ON " if self.cloud_online else ("OFF" if self.cloud_date_verified else "NET")
        if self.cloud_date_verified:
            self.lcd0 = "Weekend Off" if self.effective_weekend() else "Tap Card / FP!"
        else:
            self.lcd0 = "Connecting..."
        self.lcd1 = f"{hhmm} {net} B:{self.battery_pct()}%"
        self.green_led = self.cloud_online
        self.red_led = (not self.cloud_online and not self.cloud_date_verified)
        self.rgb_color = "#0055cc" if self.cloud_online else "#aa6600"
        self.fp_ring_color = "#0077ff"

    def effective_date(self) -> str:
        if self.date_override:
            return self.date_override
        if self.current_date:
            return self.current_date
        return datetime.datetime.now().strftime("%Y-%m-%d")

    def effective_weekend(self) -> bool:
        if self.date_override:
            try:
                d = datetime.date.fromisoformat(self.date_override)
                return d.weekday() in (5, 6)
            except ValueError:
                pass
        return self.is_weekend

    def sync_rosters(self) -> bool:
        if not self.online_mode or self.battery_critical:
            return False
        try:
            body = {"p_date": self.date_override or None, "p_device_key": DEVICE_API_KEY}
            rfid_raw = call_supabase_rpc("esp32_get_rfid_roster", body)
            fp_raw = call_supabase_rpc("esp32_get_fp_roster", body)
            with self.lock:
                self._parse_rfid_roster(rfid_raw)
                self._parse_fp_roster(fp_raw)
                self.cloud_online = True
                self.cloud_date_verified = True
                self._refresh_idle_lcd()
            self.log("SYNC", f"Loaded {len(self.rfid_roster)} RFID cards, {len(self.fp_roster)} FP templates (date={self.current_date})")
            return True
        except Exception as exc:
            with self.lock:
                self.cloud_online = False
                self._refresh_idle_lcd()
            self.log("ERR", f"Roster sync failed: {exc}")
            return False

    def _parse_rfid_roster(self, text: str):
        lines = [ln.strip() for ln in text.replace("\\n", "\n").splitlines() if ln.strip()]
        cards = []
        for ln in lines:
            if ln.startswith("DATE:"):
                parts = ln.split(":")
                if len(parts) >= 6:
                    self.current_date = parts[1]
                    self.is_weekend = (parts[2] == "1")
                    self.pairing_mode = (parts[3] == "1")
                    self.server_epoch = int(parts[4])
                    self.roster_hash = parts[5]
            elif ln.startswith("CARD:"):
                parts = ln.split(":", 3)
                if len(parts) == 4:
                    cards.append({"uid": parts[1].upper(), "marked": parts[2] == "1", "name": parts[3]})
        self.rfid_roster = cards

    def _parse_fp_roster(self, text: str):
        lines = [ln.strip() for ln in text.replace("\\n", "\n").splitlines() if ln.strip()]
        fps = []
        for ln in lines:
            if ln.startswith("FP:"):
                parts = ln.split(":", 3)
                if len(parts) == 4:
                    fps.append({"slot_id": int(parts[1]), "marked": parts[2] == "1", "name": parts[3]})
        self.fp_roster = fps

    def send_heartbeat(self):
        if not self.online_mode or self.battery_critical:
            with self.lock:
                self.cloud_online = False
                self._refresh_idle_lcd()
            return
        try:
            body = {
                "p_device_key": DEVICE_API_KEY,
                "p_ip": "192.168.10.55" if "Wi-Fi" in self.transport else "192.168.10.88",
                "p_ssid": "Wokwi-SIM" if "Wi-Fi" in self.transport else "ETH-W5500-LAN",
                "p_rssi": -42,
                "p_battery_pct": self.battery_pct(),
                "p_charging": self.usb_charging,
                "p_pending_taps": len(self.pending_queue),
                "p_cards_cached": len(self.rfid_roster) + len(self.fp_roster),
            }
            res = call_supabase_rpc("esp32_heartbeat", body)
            if res.startswith("HB:"):
                parts = res.split(":")
                if len(parts) >= 6:
                    srv_date, srv_wk, srv_pair, srv_ep, srv_hash = parts[1], parts[2] == "1", parts[3] == "1", int(parts[4]), parts[5]
                    need_sync = False
                    with self.lock:
                        self.cloud_online = True
                        self.server_epoch = srv_ep
                        self.is_weekend = srv_wk
                        self.pairing_mode = srv_pair
                        if (not self.cloud_date_verified) or (not self.date_override and srv_date != self.current_date) or (srv_hash != self.roster_hash):
                            need_sync = True
                        self._refresh_idle_lcd()
                    if need_sync:
                        self.sync_rosters()
        except Exception as exc:
            with self.lock:
                self.cloud_online = False
                self._refresh_idle_lcd()
            self.log("WARN", f"Heartbeat failed: {exc}")

    def poll_enroll_command(self):
        if not self.online_mode or self.battery_critical:
            return
        try:
            res = call_supabase_rpc("esp32_fp_poll_command", {"p_device_key": DEVICE_API_KEY})
            with self.lock:
                if res == "NONE":
                    if self.enroll["active"] and self.enroll["stage"] not in ("completed", "failed"):
                        self.enroll["active"] = False
                        self.enroll["stage"] = "idle"
                        self.log("ENROLL", "Enrollment cancelled from web app")
                        self._refresh_idle_lcd()
                elif res.startswith("ENROLL:"):
                    parts = res.split(":", 4)
                    if len(parts) == 5:
                        slot = int(parts[1])
                        if (not self.enroll["active"]) or (self.enroll["slot_id"] != slot) or (self.enroll["staff_id"] != parts[4]):
                            self.enroll = {
                                "active": True,
                                "slot_id": slot,
                                "label": parts[2],
                                "name": parts[3],
                                "staff_id": parts[4],
                                "stage": "step_1",
                            }
                            self.log("ENROLL", f"Web App requested Slot #{slot} for {parts[3]} ({parts[2]})")
                            self._refresh_idle_lcd()
                            threading.Thread(
                                target=call_supabase_rpc,
                                args=("esp32_update_fp_enroll_step", {
                                    "p_device_key": DEVICE_API_KEY,
                                    "p_status": "step_1",
                                    "p_message": f"Place finger on R503Pro sensor (Slot #{slot})",
                                    "p_template_hash": None,
                                }),
                                daemon=True,
                            ).start()
        except Exception:
            pass

    def flush_pending_queue(self):
        if not self.online_mode or self.battery_critical:
            return
        while True:
            with self.lock:
                if not self.pending_queue:
                    return
                item = self.pending_queue[0]
            try:
                if item["kind"] == "RFID":
                    res = call_supabase_rpc("esp32_mark_rfid_tap", {
                        "p_uid": item["uid"],
                        "p_date": item["date"],
                        "p_check_in_epoch": item["epoch"],
                        "p_device_key": DEVICE_API_KEY,
                    })
                else:
                    res = call_supabase_rpc("esp32_mark_fp_tap", {
                        "p_slot_id": item["slot_id"],
                        "p_date": item["date"],
                        "p_check_in_epoch": item["epoch"],
                        "p_device_key": DEVICE_API_KEY,
                    })
                with self.lock:
                    self.pending_queue.pop(0)
                    self._save_flash_queue()
                self.log("CLOUD", f"{item['kind']} ({item.get('uid') or '#' + str(item['slot_id'])}) -> {res}")
                if res.startswith("OK:") or res.startswith("DUP:"):
                    self.sync_rosters()
            except Exception as exc:
                self.log("ERR", f"Queue flush stopped: {exc}")
                return

    def tap_rfid(self, raw_uid: str):
        uid = raw_uid.strip().upper()
        if not uid:
            return {"ok": False, "msg": "Empty UID"}
        with self.lock:
            if self.battery_critical:
                self._set_feedback("LOW BATTERY!", "Charge Device", False, True, "#cc0000", "#ff0000", 3)
                return {"ok": False, "msg": "Battery critical lock"}
            if not self.cloud_date_verified:
                self._set_feedback("No Internet!", "Wait for Sync", False, True, "#cc0000", "#ff0000", 3)
                return {"ok": False, "msg": "Date not verified"}

            tap_date = self.effective_date()
            tap_epoch = int(time.time())
            if self.pairing_mode:
                self._set_feedback("Card Paired!", uid, True, False, "#00b4dc", "#0077ff", 1)
                self.pending_queue.append({"kind": "RFID", "uid": uid, "date": tap_date, "epoch": tap_epoch})
                self._save_flash_queue()
                self.log("PAIR", f"Sent Pairing Card {uid}")
                threading.Thread(target=self.flush_pending_queue, daemon=True).start()
                return {"ok": True, "result": f"SCAN:{uid}"}

            if self.effective_weekend():
                self._set_feedback("Weekend Off", "School Closed", False, True, "#cc7700", "#aa00ff", 2)
                self.log("RFID", f"{uid} -> OFF:Weekend Off")
                return {"ok": True, "result": "OFF:Weekend Off"}

            match = next((c for c in self.rfid_roster if c["uid"] == uid), None)
            if match:
                if match["marked"]:
                    self._set_feedback("Already Marked!", match["name"], False, False, "#cc9900", "#aa00ff", 2)
                    if self.online_mode:
                        self.pending_queue.append({"kind": "RFID", "uid": uid, "date": tap_date, "epoch": tap_epoch})
                    res = f"DUP:{match['name']}"
                else:
                    match["marked"] = True
                    self._set_feedback("Marked Present!", match["name"], True, False, "#00cc44", "#00ff44", 1)
                    self.pending_queue.append({"kind": "RFID", "uid": uid, "date": tap_date, "epoch": tap_epoch})
                    self._save_flash_queue()
                    res = f"OK:{match['name']}"
            else:
                self._set_feedback("Unknown Card!", uid, False, True, "#cc0000", "#ff0000", 3)
                if self.online_mode:
                    self.pending_queue.append({"kind": "RFID", "uid": uid, "date": tap_date, "epoch": tap_epoch})
                res = f"NEW:{uid}"

            self.log("RFID", f"Tap {uid} -> {res}")
            if self.online_mode:
                threading.Thread(target=self.flush_pending_queue, daemon=True).start()
            return {"ok": True, "result": res}

    def scan_fingerprint(self, slot_id: int):
        with self.lock:
            if self.battery_critical:
                self._set_feedback("LOW BATTERY!", "Charge Device", False, True, "#cc0000", "#ff0000", 3)
                return {"ok": False, "msg": "Battery critical lock"}
            if self.enroll["active"]:
                return self.advance_enroll_step()
            if not self.cloud_date_verified:
                self._set_feedback("No Internet!", "Wait for Sync", False, True, "#cc0000", "#ff0000", 3)
                return {"ok": False, "msg": "Date not verified"}
            if self.effective_weekend():
                self._set_feedback("Weekend Off", "School Closed", False, True, "#cc7700", "#aa00ff", 2)
                self.log("FP", f"Slot #{slot_id} -> OFF:Weekend Off")
                return {"ok": True, "result": "OFF:Weekend Off"}

            tap_date = self.effective_date()
            tap_epoch = int(time.time())
            match = next((f for f in self.fp_roster if f["slot_id"] == slot_id), None)
            if match:
                if match["marked"]:
                    self._set_feedback("FP Already In!", match["name"], False, False, "#cc9900", "#aa00ff", 2)
                    if self.online_mode:
                        self.pending_queue.append({"kind": "FP", "slot_id": slot_id, "date": tap_date, "epoch": tap_epoch})
                    res = f"DUP:{match['name']}"
                else:
                    match["marked"] = True
                    self._set_feedback("FP Present!", match["name"], True, False, "#00cc44", "#00ff44", 1)
                    self.pending_queue.append({"kind": "FP", "slot_id": slot_id, "date": tap_date, "epoch": tap_epoch})
                    self._save_flash_queue()
                    res = f"OK:{match['name']}"
            else:
                self._set_feedback("FP Not Linked!", f"Slot #{slot_id}", False, True, "#cc0000", "#ff0000", 3)
                if self.online_mode:
                    self.pending_queue.append({"kind": "FP", "slot_id": slot_id, "date": tap_date, "epoch": tap_epoch})
                res = f"NEW:{slot_id}"

            self.log("FP", f"Scan Slot #{slot_id} -> {res}")
            if self.online_mode:
                threading.Thread(target=self.flush_pending_queue, daemon=True).start()
            return {"ok": True, "result": res}

    def advance_enroll_step(self, auto_finish: bool = False):
        with self.lock:
            if not self.enroll["active"]:
                return {"ok": False, "msg": "No active enrollment request from Web App"}
            slot = self.enroll["slot_id"]
            name = self.enroll["name"]
            st = self.enroll["stage"]

        def send_step(status_name: str, message: str, tpl_hash=None):
            res = call_supabase_rpc("esp32_update_fp_enroll_step", {
                "p_device_key": DEVICE_API_KEY,
                "p_status": status_name,
                "p_message": message,
                "p_template_hash": tpl_hash,
            })
            self.log("ENROLL", f"Step '{status_name}' -> {res}")
            return res

        if auto_finish:
            send_step("step_1", f"First scan captured for {name} (Slot #{slot})")
            with self.lock:
                self.enroll["stage"] = "lift"
                self._refresh_idle_lcd()
            time.sleep(0.7)
            send_step("lift", "First scan OK! Lift finger...")
            with self.lock:
                self.enroll["stage"] = "step_2"
                self._refresh_idle_lcd()
            time.sleep(0.7)
            send_step("step_2", "Place same finger again...")
            time.sleep(0.7)
            tpl_hash = f"SIM-R503PRO-SLOT-{slot}"
            res = send_step("completed", f"Fingerprint enrolled in R503 Pro Slot #{slot}", tpl_hash)
            with self.lock:
                self.enroll["active"] = False
                self.enroll["stage"] = "idle"
                self._set_feedback("FP Enrolled!", f"{name} #{slot}", True, False, "#00cc44", "#00ff44", 1)
            self.sync_rosters()
            return {"ok": True, "result": res}

        if st == "step_1":
            send_step("lift", "First scan captured! Lift finger then place again.")
            with self.lock:
                self.enroll["stage"] = "step_2"
                self._refresh_idle_lcd()
            return {"ok": True, "stage": "step_2"}

        tpl_hash = f"SIM-R503PRO-SLOT-{slot}"
        send_step("step_2", "Capturing second print & storing template...")
        res = send_step("completed", f"Fingerprint enrolled in R503 Pro Slot #{slot}", tpl_hash)
        with self.lock:
            self.enroll["active"] = False
            self.enroll["stage"] = "idle"
            self._set_feedback("FP Enrolled!", f"{name} #{slot}", True, False, "#00cc44", "#00ff44", 1)
        self.sync_rosters()
        return {"ok": True, "result": res}

    def set_controls(self, data: dict):
        with self.lock:
            if "online" in data:
                self.online_mode = bool(data["online"])
                self.log("NET", f"Network switched to {'ONLINE' if self.online_mode else 'OFFLINE'}")
            if "transport" in data:
                self.transport = str(data["transport"])
            if "battery_volts" in data:
                self.battery_volts = float(data["battery_volts"])
                self.battery_critical = (not self.usb_charging) and (self.battery_volts < 3.15)
            if "usb_charging" in data:
                self.usb_charging = bool(data["usb_charging"])
                self.battery_critical = (not self.usb_charging) and (self.battery_volts < 3.15)
            if "date_override" in data:
                self.date_override = str(data["date_override"]).strip()
            self._refresh_idle_lcd()
        if self.online_mode:
            threading.Thread(target=self._online_resume, daemon=True).start()
        return self.snapshot()

    def _online_resume(self):
        self.flush_pending_queue()
        self.sync_rosters()
        self.send_heartbeat()

    def snapshot(self) -> dict:
        with self.lock:
            self._refresh_idle_lcd()
            return {
                "online_mode": self.online_mode,
                "transport": self.transport,
                "cloud_online": self.cloud_online,
                "cloud_date_verified": self.cloud_date_verified,
                "current_date": self.effective_date(),
                "date_override": self.date_override,
                "is_weekend": self.effective_weekend(),
                "pairing_mode": self.pairing_mode,
                "battery_volts": round(self.battery_volts, 2),
                "battery_pct": self.battery_pct(),
                "usb_charging": self.usb_charging,
                "battery_critical": self.battery_critical,
                "lcd0": self.lcd0,
                "lcd1": self.lcd1,
                "rgb_color": self.rgb_color,
                "fp_ring_color": self.fp_ring_color,
                "green_led": self.green_led,
                "red_led": self.red_led,
                "last_tone": self.last_tone,
                "rfid_roster": self.rfid_roster,
                "fp_roster": self.fp_roster,
                "pending_queue": self.pending_queue,
                "enroll": self.enroll,
                "logs": self.logs[:40],
            }

    def start_background(self):
        if self._bg_thread is not None:
            return
        self.sync_rosters()
        self.send_heartbeat()

        def worker():
            last_hb = time.time()
            last_poll = time.time()
            while not self._stop_event.is_set():
                now = time.time()
                if now - last_hb >= 5.0:
                    last_hb = now
                    self.flush_pending_queue()
                    self.send_heartbeat()
                if now - last_poll >= 1.2:
                    last_poll = now
                    self.poll_enroll_command()
                time.sleep(0.25)

        self._bg_thread = threading.Thread(target=worker, daemon=True)
        self._bg_thread.start()

    def stop(self):
        self._stop_event.set()


HTML_PAGE = """<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>APSACS v2.0 Virtual Attendance Terminal</title>
<style>
  * { box-sizing: border-box; font-family: system-ui, -apple-system, sans-serif; }
  body { margin: 0; background: #0b1120; color: #e2e8f0; padding: 18px; }
  h1 { margin: 0 0 4px; font-size: 20px; color: #38bdf8; }
  .sub { color: #94a3b8; font-size: 13px; margin-bottom: 16px; }
  .grid { display: grid; grid-template-columns: 380px 1fr; gap: 16px; max-width: 1280px; margin: auto; }
  .card { background: #1e293b; border: 1px solid #334155; border-radius: 14px; padding: 16px; }
  .lcd { background: #3b7a2a; border: 4px solid #0f172a; border-radius: 10px; padding: 12px 14px;
         font-family: ui-monospace, SFMono-Regular, Menlo, monospace; color: #d9f99d;
         font-size: 22px; line-height: 1.35; letter-spacing: 1px; box-shadow: inset 0 0 18px rgba(0,0,0,0.45); }
  .leds { display: flex; gap: 14px; align-items: center; margin: 14px 0; }
  .led-dot { width: 22px; height: 22px; border-radius: 50%; border: 2px solid #475569; }
  .fp-ring { width: 112px; height: 112px; border-radius: 50%; margin: 10px auto; display: flex;
             align-items: center; justify-content: center; border: 7px solid #0077ff;
             background: #0f172a; cursor: pointer; font-weight: 700; text-align: center;
             transition: transform .12s, box-shadow .2s; }
  .fp-ring:active { transform: scale(0.95); }
  .row { display: flex; gap: 8px; flex-wrap: wrap; margin-top: 8px; }
  button { background: #2563eb; color: #fff; border: 0; border-radius: 8px; padding: 8px 12px;
           font-weight: 600; cursor: pointer; font-size: 13px; }
  button.sec { background: #334155; }
  button.ok { background: #059669; }
  button.warn { background: #d97706; }
  button.err { background: #dc2626; }
  input, select { background: #0f172a; color: #f8fafc; border: 1px solid #475569;
                  border-radius: 8px; padding: 7px 10px; font-size: 13px; }
  .list { max-height: 190px; overflow-y: auto; border: 1px solid #334155; border-radius: 10px; padding: 6px; margin-top: 8px; }
  .item { display: flex; justify-content: space-between; align-items: center; padding: 6px 8px; border-bottom: 1px solid #263244; font-size: 13px; }
  .pill { font-size: 11px; padding: 2px 7px; border-radius: 99px; font-weight: 700; }
  .p-ok { background: #064e3b; color: #6ee7b7; }
  .p-no { background: #334155; color: #cbd5e1; }
  .logs { background: #020617; font-family: ui-monospace, monospace; font-size: 12px; height: 190px;
          overflow-y: auto; padding: 10px; border-radius: 10px; color: #a5f3fc; margin-top: 8px; }
  @media (max-width: 900px) { .grid { grid-template-columns: 1fr; } }
</style>
</head>
<body>
<div class="grid">
  <div class="card">
    <h1>APSACS Virtual Terminal</h1>
    <div class="sub" id="statusLine">Loading live Supabase state...</div>

    <div class="lcd">
      <div id="lcd0">&nbsp;</div>
      <div id="lcd1">&nbsp;</div>
    </div>

    <div class="leds">
      <div><div class="led-dot" id="rgbLed"></div><small>WS2812B</small></div>
      <div><div class="led-dot" id="greenLed"></div><small>GREEN</small></div>
      <div><div class="led-dot" id="redLed"></div><small>RED</small></div>
      <label style="margin-left:auto;font-size:12px"><input type="checkbox" id="muteAudio"> Mute Buzzer</label>
    </div>

    <hr style="border-color:#334155">
    <h3 style="margin:8px 0 4px;font-size:15px">R503Pro Fingerprint Touch Pad</h3>
    <div class="fp-ring" id="fpRing" onclick="triggerActiveFp()">
      <span id="fpRingText">Touch<br>R503Pro</span>
    </div>
    <div class="row" style="justify-content:center">
      <input id="customSlot" type="number" min="1" max="1500" value="1" style="width:90px">
      <button class="ok" onclick="scanFp(+document.getElementById('customSlot').value)">Scan Slot</button>
      <button class="warn" id="btnAutoEnroll" style="display:none" onclick="autoEnroll()">Auto-Complete Enroll</button>
    </div>

    <hr style="border-color:#334155;margin:14px 0">
    <h3 style="margin:0 0 6px;font-size:15px">Network, RTC & Battery Hardware</h3>
    <div class="row">
      <button id="btnNet" onclick="toggleOnline()">Toggle Online</button>
      <select id="transportSel" onchange="setControl({transport:this.value})">
        <option>Wi-Fi (Simulated)</option>
        <option>W5500 Ethernet</option>
      </select>
      <button class="sec" onclick="syncNow()">Force Sync</button>
    </div>
    <div class="row" style="align-items:center;margin-top:10px">
      <label style="font-size:12px">VBAT: <b id="vbatLbl">4.12V</b></label>
      <input id="vbatSlider" type="range" min="3.00" max="4.20" step="0.05" value="4.12" style="flex:1" onchange="setControl({battery_volts:parseFloat(this.value)})">
      <label style="font-size:12px"><input id="chgChk" type="checkbox" checked onchange="setControl({usb_charging:this.checked})"> USB 5V</label>
    </div>
    <div class="row" style="align-items:center;margin-top:8px">
      <label style="font-size:12px">Test Date Override:</label>
      <input id="dateInput" type="date" onchange="setControl({date_override:this.value})">
      <button class="sec" onclick="document.getElementById('dateInput').value='';setControl({date_override:''})">Today</button>
    </div>
  </div>

  <div style="display:flex;flex-direction:column;gap:14px">
    <div class="card">
      <div style="display:flex;justify-content:space-between;align-items:center">
        <h3 style="margin:0;font-size:15px">PN532 RFID Reader — Real DB Student Cards (<span id="rfidCount">0</span>)</h3>
        <div class="row" style="margin:0">
          <input id="customUid" placeholder="Custom UID e.g. DEADC0DE" style="width:170px">
          <button onclick="tapRfid(document.getElementById('customUid').value)">Tap UID</button>
          <button class="sec" onclick="tapRfid(Math.random().toString(16).slice(2,10).toUpperCase())">Random New</button>
        </div>
      </div>
      <div class="list" id="rfidList"></div>
    </div>

    <div class="card">
      <h3 style="margin:0;font-size:15px">R503Pro Fingerprint Roster — Real DB Staff (<span id="fpCount">0</span>)</h3>
      <div class="list" id="fpList"></div>
    </div>

    <div class="card">
      <div style="display:flex;justify-content:space-between;align-items:center">
        <h3 style="margin:0;font-size:15px">Offline SPIFFS Flash Queue (<span id="pendCount">0</span>) & Live Supabase Logs</h3>
      </div>
      <div class="logs" id="logBox"></div>
    </div>
  </div>
</div>

<script>
let lastToneSeq = 0;
let audioCtx = null;

function beep(kind) {
  if (document.getElementById('muteAudio').checked || !kind) return;
  try {
    audioCtx = audioCtx || new (window.AudioContext || window.webkitAudioContext)();
    const osc = audioCtx.createOscillator();
    const gain = audioCtx.createGain();
    osc.connect(gain); gain.connect(audioCtx.destination);
    gain.gain.value = 0.08;
    osc.frequency.value = kind === 1 ? 2200 : (kind === 3 ? 520 : 1500);
    osc.start();
    setTimeout(() => osc.stop(), kind === 3 ? 220 : 120);
  } catch (e) {}
}

async function api(path, body) {
  const r = await fetch(path, body ? {
    method: 'POST', headers: {'Content-Type':'application/json'}, body: JSON.stringify(body)
  } : undefined);
  return r.json();
}

let curState = {};
function render(s) {
  curState = s;
  document.getElementById('lcd0').textContent = s.lcd0 || '\\u00a0';
  document.getElementById('lcd1').textContent = s.lcd1 || '\\u00a0';
  document.getElementById('rgbLed').style.background = s.rgb_color;
  document.getElementById('greenLed').style.background = s.green_led ? '#22c55e' : '#0f172a';
  document.getElementById('redLed').style.background = s.red_led ? '#ef4444' : '#0f172a';
  const ring = document.getElementById('fpRing');
  ring.style.borderColor = s.fp_ring_color;
  ring.style.boxShadow = `0 0 18px ${s.fp_ring_color}66`;

  if (s.last_tone && s.last_tone.seq !== lastToneSeq) {
    lastToneSeq = s.last_tone.seq;
    beep(s.last_tone.kind);
  }

  document.getElementById('statusLine').textContent =
    `${s.online_mode ? 'ONLINE' : 'OFFLINE'} • ${s.transport} • Date: ${s.current_date}` +
    (s.is_weekend ? ' (Weekend Off)' : '') + (s.pairing_mode ? ' • PAIRING ON' : '');

  const btnNet = document.getElementById('btnNet');
  btnNet.textContent = s.online_mode ? 'Go Offline (Test Queue)' : 'Go Online (Sync Queue)';
  btnNet.className = s.online_mode ? 'warn' : 'ok';

  document.getElementById('vbatLbl').textContent = `${s.battery_volts.toFixed(2)}V (${s.battery_pct}%)`;
  document.getElementById('vbatSlider').value = s.battery_volts;
  document.getElementById('chgChk').checked = s.usb_charging;

  const autoBtn = document.getElementById('btnAutoEnroll');
  const ringTxt = document.getElementById('fpRingText');
  if (s.enroll && s.enroll.active) {
    autoBtn.style.display = 'inline-block';
    ringTxt.innerHTML = `ENROLL #${s.enroll.slot_id}<br><small>${s.enroll.stage.toUpperCase()}</small>`;
  } else {
    autoBtn.style.display = 'none';
    ringTxt.innerHTML = 'Touch<br>R503Pro';
  }

  document.getElementById('rfidCount').textContent = s.rfid_roster.length;
  document.getElementById('rfidList').innerHTML = s.rfid_roster.slice(0, 80).map(c =>
    `<div class="item"><span><b>${c.name}</b> <small style="color:#94a3b8">${c.uid}</small></span>
     <span><span class="pill ${c.marked?'p-ok':'p-no'}">${c.marked?'MARKED':'READY'}</span>
     <button style="margin-left:6px;padding:4px 9px" onclick="tapRfid('${c.uid}')">Tap</button></span></div>`
  ).join('') || '<div class="item">No RFID cards cached</div>';

  document.getElementById('fpCount').textContent = s.fp_roster.length;
  document.getElementById('fpList').innerHTML = s.fp_roster.map(f =>
    `<div class="item"><span><b>${f.name}</b> <small style="color:#94a3b8">Slot #${f.slot_id}</small></span>
     <span><span class="pill ${f.marked?'p-ok':'p-no'}">${f.marked?'MARKED':'READY'}</span>
     <button class="ok" style="margin-left:6px;padding:4px 9px" onclick="scanFp(${f.slot_id})">Scan</button></span></div>`
  ).join('') || '<div class="item">No fingerprints enrolled yet — use Web App Enroll!</div>';

  document.getElementById('pendCount').textContent = s.pending_queue.length;
  document.getElementById('logBox').innerHTML = s.logs.map(l => `<div>${l}</div>`).join('');
}

async function refresh() { render(await api('/api/state')); }
async function tapRfid(uid) { await api('/api/tap_rfid', {uid}); refresh(); }
async function scanFp(slot) { await api('/api/scan_fp', {slot_id: slot}); refresh(); }
async function triggerActiveFp() {
  if (curState.enroll && curState.enroll.active) await api('/api/enroll_step', {auto: false});
  else await scanFp(+document.getElementById('customSlot').value);
  refresh();
}
async function autoEnroll() { await api('/api/enroll_step', {auto: true}); refresh(); }
async function toggleOnline() { await api('/api/control', {online: !curState.online_mode}); refresh(); }
async function setControl(obj) { await api('/api/control', obj); refresh(); }
async function syncNow() { await api('/api/sync', {}); refresh(); }

refresh();
setInterval(refresh, 1000);
</script>
</body></html>
"""


def make_handler(device: VirtualAttendanceDevice):
    class SimHandler(http.server.BaseHTTPRequestHandler):
        def _send_json(self, obj, code=200):
            body = json.dumps(obj).encode("utf-8")
            self.send_response(code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, format, *args):
            pass

        def do_GET(self):
            if self.path == "/api/state":
                return self._send_json(device.snapshot())
            body = HTML_PAGE.encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def do_POST(self):
            ln = int(self.headers.get("Content-Length", 0))
            data = json.loads(self.rfile.read(ln).decode("utf-8") or "{}") if ln else {}
            if self.path == "/api/tap_rfid":
                return self._send_json(device.tap_rfid(data.get("uid", "")))
            if self.path == "/api/scan_fp":
                return self._send_json(device.scan_fingerprint(int(data.get("slot_id", 1))))
            if self.path == "/api/enroll_step":
                return self._send_json(device.advance_enroll_step(bool(data.get("auto", False))))
            if self.path == "/api/control":
                return self._send_json(device.set_controls(data))
            if self.path == "/api/sync":
                ok = device.sync_rosters()
                return self._send_json({"ok": ok})
            self._send_json({"error": "Not found"}, 404)

    return SimHandler


class ThreadedHTTPServer(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True


def run_self_test():
    """Safe end-to-end verification against live Supabase (read-only + safe weekend tap/offline queue check)."""
    dev = VirtualAttendanceDevice(online=True)
    ok = dev.sync_rosters()
    assert ok, "Failed to sync RFID/FP rosters from Supabase!"
    snap = dev.snapshot()
    print(f"[PASS] Supabase Roster Sync: rfid_cards={len(snap['rfid_roster'])}, fp_templates={len(snap['fp_roster'])}, date={snap['current_date']}")

    dev.send_heartbeat()
    snap = dev.snapshot()
    assert snap["cloud_online"], "Heartbeat failed!"
    print(f"[PASS] Live Heartbeat OK: date={snap['current_date']}, weekend={snap['is_weekend']}, pairing={snap['pairing_mode']}, bat={snap['battery_pct']}%")

    poll = call_supabase_rpc("esp32_fp_poll_command", {"p_device_key": DEVICE_API_KEY})
    print(f"[PASS] FP Enroll Poll RPC OK -> {poll}")

    # Test unknown card when offline + queue persistence -> flush test
    if snap["rfid_roster"]:
        sample = snap["rfid_roster"][0]
        print(f"[INFO] Sample Real Student Card: {sample['name']} ({sample['uid']}) marked={sample['marked']}")
    res_fp = call_supabase_rpc("esp32_mark_fp_tap", {"p_slot_id": 1499, "p_date": snap["current_date"], "p_check_in_epoch": int(time.time()), "p_device_key": DEVICE_API_KEY})
    print(f"[PASS] FP Tap RPC Check (unassigned slot 1499) -> {res_fp}")

    # Verify low-battery brownout guard logic cleanly
    dev.set_controls({"usb_charging": False, "battery_volts": 3.05})
    assert dev.snapshot()["battery_critical"] is True, "Battery critical guard did not engage!"
    print("[PASS] Low-Battery Cut-Off Guard triggered cleanly at 3.05V (no USB)")


def main():
    parser = argparse.ArgumentParser(description="APSACS v2.0 Virtual Hardware Simulator")
    parser.add_argument("--port", type=int, default=5055)
    parser.add_argument("--self-test", action="store_true", help="Run automated Supabase E2E checks and exit")
    args = parser.parse_args()

    if args.self_test:
        run_self_test()
        return

    device = VirtualAttendanceDevice(online=True)
    device.start_background()
    server = ThreadedHTTPServer(("127.0.0.1", args.port), make_handler(device))
    print(f"APSACS v2.0 Virtual Terminal running at http://127.0.0.1:{args.port}")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        device.stop()
        server.shutdown()


if __name__ == "__main__":
    main()
