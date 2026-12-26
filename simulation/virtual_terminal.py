#!/usr/bin/env python3
"""
APSACS Connect v2.2 - Virtual Attendance Hardware Terminal Simulator
Mirrors firmware/smart_attendance_esp32.cpp v2.2 state machine and communicates
LIVE with Supabase RPCs (RFID, R503Pro Fingerprint Attendance & Enrollment,
Short-Leave Check-OUT, Heartbeat, Offline Flash Queue, Battery Telemetry,
Line-1 Marquee 16x2 LCD + RGB + Buzzer UI).
Zero third-party Python dependencies required.
"""

import argparse
import datetime
import http.server
import json
import os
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
PKT_OFFSET = datetime.timedelta(hours=5)
MONTH_NAMES = ["Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"]
BAT_LOW_WARN_PCT = 15
BAT_CRITICAL_PCT = 6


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


def evaluate_tap_transition(state_today: int, short_leave: int, is_after_10am: bool):
    """
    Exact Python mirror of firmware evaluateTapTransition():
      1 = Checked IN
      2 = Checked OUT (>= 10:00 AM with approved Short Leave)
      3 = Already Marked (< 10:00 AM or already checked OUT)
      4 = Checkout Denied (>= 10:00 AM without Short Leave)
    Returns: (decision_code, new_state, new_short_leave)
    """
    if state_today == 0:
        return 1, 1, short_leave
    if state_today >= 2:
        return 3, state_today, short_leave
    if not is_after_10am:
        return 3, state_today, short_leave
    if short_leave:
        return 2, 2, 0
    return 4, state_today, short_leave


def fit_lcd16(text: str) -> str:
    """Fit text into 16 LCD columns; append '...' only when > 16 chars."""
    if len(text) <= 16:
        return text
    return f"{text[:13].rstrip()}..."


def compute_battery_pct(volts: float) -> int:
    pct = int(round((volts - 3.30) / (4.20 - 3.30) * 100.0))
    return max(0, min(100, pct))


def most_recent_weekday_iso() -> str:
    pkt_today = (datetime.datetime.now(datetime.timezone.utc) + PKT_OFFSET).date()
    while pkt_today.weekday() in (5, 6):
        pkt_today -= datetime.timedelta(days=1)
    return pkt_today.isoformat()


class VirtualAttendanceDevice:
    """Thread-safe digital twin of APSACS v2.2 ESP32 + PN532 + R503Pro + W5500 + LCD."""

    def __init__(self, online: bool = True):
        self.lock = threading.RLock()
        self.online_mode = online
        self.transport = "Wi-Fi (Simulated)"
        self.cloud_online = False
        self.cloud_date_verified = False
        self.date_override = ""  # Optional YYYY-MM-DD override for weekend testing
        self.time_override = ""  # Optional HH:MM override for <10AM / >=10AM testing
        self.current_date = ""
        self.is_weekend = False
        self.pairing_mode = False
        self.roster_hash = ""
        self.server_epoch = int(time.time())
        self.server_epoch_synced_at = time.time()

        # Hardware & battery state mirrors
        self.battery_volts = 4.12
        self.usb_charging = True
        self.powered_off = False
        self.shutdown_started_at = None
        self.last_countdown_sec = -1
        self.battery_critical = False

        # 16x2 LCD + Marquee & indicators
        self.lcd0_full = "Scan Card or Finger"
        self.lcd1 = "Booting..."
        self.marquee_seq = 0
        self.rgb_color = "#0040ff"
        self.fp_ring_color = "#0077ff"
        self.green_led = False
        self.red_led = False
        self.last_tone = {"kind": 0, "seq": 0}
        self.feedback_until = 0.0

        # Cached rosters (from Supabase)
        self.rfid_roster = []  # [{uid, name, state, marked, short_leave}]
        self.fp_roster = []    # [{slot_id, name, state, marked, short_leave}]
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
        return compute_battery_pct(self.battery_volts)

    def effective_pkt_datetime(self) -> datetime.datetime:
        utc_now = datetime.datetime.now(datetime.timezone.utc).replace(tzinfo=None)
        if self.cloud_date_verified and self.server_epoch > 1700000000:
            est_utc = self.server_epoch + int(time.time() - self.server_epoch_synced_at)
            utc_now = datetime.datetime.fromtimestamp(est_utc, tz=datetime.timezone.utc).replace(tzinfo=None)
        pkt_dt = utc_now + PKT_OFFSET
        if self.date_override:
            try:
                d = datetime.date.fromisoformat(self.date_override)
                pkt_dt = pkt_dt.replace(year=d.year, month=d.month, day=d.day)
            except ValueError:
                pass
        if self.time_override:
            try:
                parts = self.time_override.split(":")
                hh = int(parts[0])
                mm = int(parts[1]) if len(parts) > 1 else 0
                if 0 <= hh <= 23 and 0 <= mm <= 59:
                    pkt_dt = pkt_dt.replace(hour=hh, minute=mm, second=0, microsecond=0)
            except Exception:
                pass
        return pkt_dt

    def effective_epoch(self) -> int:
        pkt_dt = self.effective_pkt_datetime()
        utc_dt = pkt_dt - PKT_OFFSET
        return int(utc_dt.replace(tzinfo=datetime.timezone.utc).timestamp())

    def format_idle_datetime(self) -> str:
        pkt_dt = self.effective_pkt_datetime()
        hr12 = pkt_dt.hour % 12 or 12
        ap = "PM" if pkt_dt.hour >= 12 else "AM"
        mon = MONTH_NAMES[(pkt_dt.month - 1) % 12]
        return f"{pkt_dt.day:02d} {mon}| {hr12:02d}:{pkt_dt.minute:02d} {ap}"

    def format_time_12h(self) -> str:
        pkt_dt = self.effective_pkt_datetime()
        hr12 = pkt_dt.hour % 12 or 12
        ap = "PM" if pkt_dt.hour >= 12 else "AM"
        return f"{hr12:02d}:{pkt_dt.minute:02d} {ap}"

    def is_after_10am(self) -> bool:
        return self.effective_pkt_datetime().hour >= 10

    def effective_date(self) -> str:
        if self.date_override:
            return self.date_override
        if self.current_date:
            return self.current_date
        return self.effective_pkt_datetime().strftime("%Y-%m-%d")

    def effective_weekend(self) -> bool:
        if self.date_override:
            try:
                d = datetime.date.fromisoformat(self.date_override)
                return d.weekday() in (5, 6)
            except ValueError:
                pass
        return self.is_weekend

    def _set_lcd_text(self, l0: str, l1: str):
        f0 = fit_lcd16(l0)
        f1 = fit_lcd16(l1)
        if f0 != self.lcd0_full or f1 != self.lcd1:
            self.lcd0_full = f0
            self.lcd1 = f1
            self.marquee_seq += 1

    def _set_feedback(self, l0: str, l1: str, green: bool, red: bool, rgb: str, fp_rgb: str, tone_kind: int, hold: float = 2.6):
        self._set_lcd_text(l0, l1)
        self.green_led = green
        self.red_led = red
        self.rgb_color = rgb
        self.fp_ring_color = fp_rgb
        self.last_tone = {"kind": tone_kind, "seq": self.last_tone["seq"] + 1}
        self.feedback_until = time.time() + hold

    def _process_battery_lifecycle(self):
        pct = self.battery_pct()
        if self.powered_off:
            self._set_lcd_text("", "")
            self.green_led = False
            self.red_led = False
            self.rgb_color = "#000000"
            self.fp_ring_color = "#0f172a"
            self.battery_critical = True
            return

        if not self.usb_charging and pct <= BAT_CRITICAL_PCT:
            self.battery_critical = True
            if self.shutdown_started_at is None:
                self.shutdown_started_at = time.time()
                self.last_countdown_sec = -1
                self.log("PWR", f"Battery critical ({pct}%) -> Starting 5s shutdown countdown!")
            elapsed = time.time() - self.shutdown_started_at
            if elapsed >= 5.0:
                self._power_off_device()
                return
            rem = max(1, 5 - int(elapsed))
            self._set_lcd_text("Battery is Dead", f"Power Off in {rem}s")
            self.green_led = False
            self.red_led = True
            self.rgb_color = "#dc0000"
            if rem != self.last_countdown_sec:
                self.last_countdown_sec = rem
                self.last_tone = {"kind": 3, "seq": self.last_tone["seq"] + 1}
            return

        self.battery_critical = False
        if self.shutdown_started_at is not None:
            self.shutdown_started_at = None
            self.last_countdown_sec = -1

    def _power_off_device(self):
        self.powered_off = True
        self.cloud_online = False
        self._save_flash_queue()
        self._set_lcd_text("", "")
        self.green_led = False
        self.red_led = False
        self.rgb_color = "#000000"
        self.fp_ring_color = "#0f172a"
        self.log("PWR", "Battery <= 6% countdown finished -> Saved queue & Deep Sleep!")

    def _refresh_idle_lcd(self):
        self._process_battery_lifecycle()
        if self.powered_off or self.shutdown_started_at is not None:
            return
        if time.time() < self.feedback_until:
            return

        if self.enroll["active"]:
            st = self.enroll["stage"]
            if st == "lift":
                self._set_lcd_text("Lift Finger...", self.enroll["name"])
            elif st == "step_2":
                self._set_lcd_text("Place Again...", f"Slot #{self.enroll['slot_id']}")
            else:
                self._set_lcd_text(f"Enroll #{self.enroll['slot_id']}", self.enroll["name"])
            self.rgb_color = "#00b4dc"
            self.fp_ring_color = "#00e5ff"
            return

        pct = self.battery_pct()
        if (not self.usb_charging) and (pct <= BAT_LOW_WARN_PCT):
            self._set_lcd_text("Battery is Dead", f"Percentage: {pct}%")
            self.green_led = self.cloud_online
            self.red_led = True
            self.rgb_color = "#c83c00"
            self.fp_ring_color = "#0077ff"
            return

        if self.pairing_mode:
            self._set_lcd_text("PAIRING MODE ON", "Tap New Card...")
            self.green_led = True
            self.red_led = False
            self.rgb_color = "#00b4dc"
            self.fp_ring_color = "#0077ff"
            return

        if (not self.online_mode) or (not self.cloud_online):
            self._set_lcd_text("Wifi Not Connected", "But You can Scan")
            self.green_led = False
            self.red_led = True
            self.rgb_color = "#a04600"
            self.fp_ring_color = "#0077ff"
            return

        dt_line = self.format_idle_datetime()
        if not self.cloud_date_verified:
            self._set_lcd_text("Connecting WiFi", dt_line)
            self.green_led = False
            self.red_led = True
            self.rgb_color = "#0050c8"
            self.fp_ring_color = "#0077ff"
            return

        if self.effective_weekend():
            self._set_lcd_text("Weekend Off", dt_line)
            self.green_led = False
            self.red_led = False
            self.rgb_color = "#a06400"
            self.fp_ring_color = "#0077ff"
            return

        self._set_lcd_text("Scan Card/Finger", dt_line)
        self.green_led = True
        self.red_led = False
        self.rgb_color = "#0046b4"
        self.fp_ring_color = "#0077ff"

    def sync_rosters(self) -> bool:
        if not self.online_mode or self.powered_off:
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
                    self.server_epoch_synced_at = time.time()
                    self.roster_hash = parts[5]
            elif ln.startswith("CARD:"):
                parts = ln.split(":", 4)
                if len(parts) == 5:
                    st = int(parts[2])
                    sl = 1 if parts[3] == "1" else 0
                    cards.append({
                        "uid": parts[1].upper(),
                        "state": st,
                        "marked": st >= 1,
                        "short_leave": sl,
                        "name": parts[4][:40],
                    })
                else:
                    parts4 = ln.split(":", 3)
                    if len(parts4) == 4:
                        st = int(parts4[2])
                        cards.append({
                            "uid": parts4[1].upper(),
                            "state": st,
                            "marked": st >= 1,
                            "short_leave": 0,
                            "name": parts4[3][:40],
                        })
        self.rfid_roster = cards

    def _parse_fp_roster(self, text: str):
        lines = [ln.strip() for ln in text.replace("\\n", "\n").splitlines() if ln.strip()]
        fps = []
        for ln in lines:
            if ln.startswith("FP:"):
                parts = ln.split(":", 4)
                if len(parts) == 5:
                    st = int(parts[2])
                    sl = 1 if parts[3] == "1" else 0
                    fps.append({
                        "slot_id": int(parts[1]),
                        "state": st,
                        "marked": st >= 1,
                        "short_leave": sl,
                        "name": parts[4][:40],
                    })
                else:
                    parts4 = ln.split(":", 3)
                    if len(parts4) == 4:
                        st = int(parts4[2])
                        fps.append({
                            "slot_id": int(parts4[1]),
                            "state": st,
                            "marked": st >= 1,
                            "short_leave": 0,
                            "name": parts4[3][:40],
                        })
        self.fp_roster = fps

    def send_heartbeat(self):
        if not self.online_mode or self.powered_off:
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
                        self.server_epoch_synced_at = time.time()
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
        if not self.online_mode or self.powered_off:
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
        if not self.online_mode or self.powered_off:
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
                if res.startswith(("OK:", "OUT:", "DUP:", "NO_LEAVE:")):
                    self.sync_rosters()
            except Exception as exc:
                self.log("ERR", f"Queue flush stopped: {exc}")
                return

    def _show_tap_outcome(self, decision: int, name: str, tap_time_str: str):
        if decision == -1:
            self._set_feedback("Weekend Off", "School Closed", False, True, "#cc7700", "#aa00ff", 2)
        elif decision == 1:
            self._set_feedback(name, f"IN: {tap_time_str}", True, False, "#00b428", "#0077ff", 1)
        elif decision == 2:
            self._set_feedback(name, f"OUT: {tap_time_str}", True, False, "#00b428", "#0077ff", 1)
        elif decision == 3:
            self._set_feedback(name, "Already Marked!!", False, False, "#c88200", "#aa00ff", 2)
        elif decision == 4:
            self._set_feedback(name, "No Short Leave!", False, True, "#c80000", "#ff0000", 3)
        else:
            self._set_feedback("Unknown User!", "Contact Admin", False, True, "#c80000", "#ff0000", 3)

    def tap_rfid(self, raw_uid: str):
        uid = raw_uid.strip().upper()
        if not uid:
            return {"ok": False, "msg": "Empty UID"}
        with self.lock:
            if self.powered_off or self.shutdown_started_at is not None:
                return {"ok": False, "msg": "Device powered off / critical battery shutdown"}
            if self.online_mode and not self.cloud_date_verified and not self.rfid_roster:
                self._set_feedback("Wifi Not Connected", "But You can Scan", False, True, "#cc0000", "#ff0000", 3)
                return {"ok": False, "msg": "Date not verified"}

            tap_date = self.effective_date()
            tap_epoch = self.effective_epoch()
            tap_time_str = self.format_time_12h()

            if self.pairing_mode:
                self._set_feedback("Card Paired!", uid, True, False, "#00b4dc", "#0077ff", 1)
                self.pending_queue.append({"kind": "RFID", "uid": uid, "date": tap_date, "epoch": tap_epoch})
                self._save_flash_queue()
                self.log("PAIR", f"Sent Pairing Card {uid}")
                threading.Thread(target=self.flush_pending_queue, daemon=True).start()
                return {"ok": True, "result": f"SCAN:{uid}"}

            if self.effective_weekend():
                self._show_tap_outcome(-1, "", tap_time_str)
                self.log("RFID", f"{uid} -> OFF:Weekend Off")
                return {"ok": True, "result": "OFF:Weekend Off"}

            match = next((c for c in self.rfid_roster if c["uid"] == uid), None)
            after_10am = self.is_after_10am()
            if match:
                dec, new_state, new_sl = evaluate_tap_transition(match["state"], match["short_leave"], after_10am)
                match["state"] = new_state
                match["marked"] = new_state >= 1
                match["short_leave"] = new_sl
                self._show_tap_outcome(dec, match["name"], tap_time_str)
                if dec in (1, 2):
                    self.pending_queue.append({"kind": "RFID", "uid": uid, "date": tap_date, "epoch": tap_epoch})
                    self._save_flash_queue()
                elif dec == 4 and self.online_mode:
                    self.pending_queue.append({"kind": "RFID", "uid": uid, "date": tap_date, "epoch": tap_epoch})
                code_map = {1: f"OK:{tap_time_str}:{match['name']}", 2: f"OUT:{tap_time_str}:{match['name']}", 3: f"DUP:{match['name']}", 4: f"NO_LEAVE:{match['name']}"}
                res = code_map[dec]
            else:
                self._show_tap_outcome(0, "", tap_time_str)
                if self.online_mode:
                    self.pending_queue.append({"kind": "RFID", "uid": uid, "date": tap_date, "epoch": tap_epoch})
                res = f"NEW:{uid}"

            self.log("RFID", f"Tap {uid} @ {tap_date} {tap_time_str} -> {res}")
            if self.online_mode:
                threading.Thread(target=self.flush_pending_queue, daemon=True).start()
            return {"ok": True, "result": res}

    def scan_fingerprint(self, slot_id: int):
        with self.lock:
            if self.powered_off or self.shutdown_started_at is not None:
                return {"ok": False, "msg": "Device powered off / critical battery shutdown"}
            if self.enroll["active"]:
                return self.advance_enroll_step()
            if self.online_mode and not self.cloud_date_verified and not self.fp_roster:
                self._set_feedback("Wifi Not Connected", "But You can Scan", False, True, "#cc0000", "#ff0000", 3)
                return {"ok": False, "msg": "Date not verified"}

            tap_date = self.effective_date()
            tap_epoch = self.effective_epoch()
            tap_time_str = self.format_time_12h()

            if self.effective_weekend():
                self._show_tap_outcome(-1, "", tap_time_str)
                self.log("FP", f"Slot #{slot_id} -> OFF:Weekend Off")
                return {"ok": True, "result": "OFF:Weekend Off"}

            match = next((f for f in self.fp_roster if f["slot_id"] == slot_id), None)
            after_10am = self.is_after_10am()
            if match:
                dec, new_state, new_sl = evaluate_tap_transition(match["state"], match["short_leave"], after_10am)
                match["state"] = new_state
                match["marked"] = new_state >= 1
                match["short_leave"] = new_sl
                self._show_tap_outcome(dec, match["name"], tap_time_str)
                if dec in (1, 2):
                    self.pending_queue.append({"kind": "FP", "slot_id": slot_id, "date": tap_date, "epoch": tap_epoch})
                    self._save_flash_queue()
                elif dec == 4 and self.online_mode:
                    self.pending_queue.append({"kind": "FP", "slot_id": slot_id, "date": tap_date, "epoch": tap_epoch})
                code_map = {1: f"OK:{tap_time_str}:{match['name']}", 2: f"OUT:{tap_time_str}:{match['name']}", 3: f"DUP:{match['name']}", 4: f"NO_LEAVE:{match['name']}"}
                res = code_map[dec]
            else:
                self._show_tap_outcome(0, "", tap_time_str)
                if self.online_mode:
                    self.pending_queue.append({"kind": "FP", "slot_id": slot_id, "date": tap_date, "epoch": tap_epoch})
                res = f"NEW:{slot_id}"

            self.log("FP", f"Scan Slot #{slot_id} @ {tap_date} {tap_time_str} -> {res}")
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
        need_online_sync = False
        with self.lock:
            if "online" in data:
                self.online_mode = bool(data["online"])
                self.log("NET", f"Network switched to {'ONLINE' if self.online_mode else 'OFFLINE'}")
                if not self.online_mode:
                    self.cloud_online = False
                elif not self.powered_off:
                    need_online_sync = True
            if "transport" in data:
                self.transport = str(data["transport"])
            if "battery_pct" in data:
                target_pct = max(0, min(100, int(data["battery_pct"])))
                self.battery_volts = round(3.30 + (target_pct / 100.0) * 0.90, 3)
            if "battery_volts" in data:
                self.battery_volts = float(data["battery_volts"])

            if "usb_charging" in data:
                new_chg = bool(data["usb_charging"])
                if new_chg != self.usb_charging:
                    self.usb_charging = new_chg
                    if new_chg and (self.powered_off or self.shutdown_started_at is not None):
                        self.powered_off = False
                        self.shutdown_started_at = None
                        self.last_countdown_sec = -1
                        self.log("PWR", "USB plugged in -> Waking device from shutdown!")
                        if self.online_mode:
                            need_online_sync = True
                    pct = self.battery_pct()
                    msg0 = "Charging!!!" if new_chg else "Discharged!!!"
                    msg1 = f"Percentage: {pct}%"
                    self.log("PWR", f"{msg0} ({msg1})")
                    self._set_feedback(
                        msg0, msg1,
                        green=new_chg,
                        red=(not new_chg and pct <= BAT_LOW_WARN_PCT),
                        rgb="#00b428" if new_chg else "#c83c00",
                        fp_rgb="#0077ff",
                        tone_kind=4,
                        hold=3.0,
                    )

            if data.get("wake_usb"):
                self.powered_off = False
                self.usb_charging = True
                if self.battery_volts < 3.45:
                    self.battery_volts = 3.55
                self.shutdown_started_at = None
                self.last_countdown_sec = -1
                need_online_sync = self.online_mode
                self._set_feedback("Charging!!!", f"Percentage: {self.battery_pct()}%", True, False, "#00b428", "#0077ff", 4, hold=3.0)

            if "date_override" in data:
                self.date_override = str(data["date_override"]).strip()
                need_online_sync = self.online_mode and not self.powered_off
            if "time_override" in data:
                self.time_override = str(data["time_override"]).strip()
            self._refresh_idle_lcd()

        if need_online_sync:
            threading.Thread(target=self._online_resume, daemon=True).start()
        return self.snapshot()

    def _online_resume(self):
        self.flush_pending_queue()
        self.sync_rosters()
        self.send_heartbeat()

    def snapshot(self) -> dict:
        with self.lock:
            self._refresh_idle_lcd()
            pkt_dt = self.effective_pkt_datetime()
            future_warn = self.effective_epoch() > (int(time.time()) + 240)
            return {
                "online_mode": self.online_mode,
                "transport": self.transport,
                "cloud_online": self.cloud_online,
                "cloud_date_verified": self.cloud_date_verified,
                "current_date": self.effective_date(),
                "current_time_12h": self.format_time_12h(),
                "date_override": self.date_override,
                "time_override": self.time_override,
                "is_after_10am": pkt_dt.hour >= 10,
                "future_clock_warning": future_warn,
                "recent_weekday": most_recent_weekday_iso(),
                "is_weekend": self.effective_weekend(),
                "pairing_mode": self.pairing_mode,
                "battery_volts": round(self.battery_volts, 2),
                "battery_pct": self.battery_pct(),
                "usb_charging": self.usb_charging,
                "battery_critical": self.battery_critical,
                "powered_off": self.powered_off,
                "shutdown_active": self.shutdown_started_at is not None,
                "lcd0": self.lcd0_full[:16],
                "lcd0_full": self.lcd0_full,
                "lcd1": self.lcd1,
                "marquee_seq": self.marquee_seq,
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
                with self.lock:
                    self._process_battery_lifecycle()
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
<title>APSACS v2.2 Virtual Attendance Terminal</title>
<style>
  * { box-sizing: border-box; font-family: system-ui, -apple-system, sans-serif; }
  body { margin: 0; background: #0b1120; color: #e2e8f0; padding: 18px; }
  h1 { margin: 0 0 4px; font-size: 20px; color: #38bdf8; }
  .sub { color: #94a3b8; font-size: 13px; margin-bottom: 14px; }
  .grid { display: grid; grid-template-columns: 400px 1fr; gap: 16px; max-width: 1320px; margin: auto; }
  .card { background: #1e293b; border: 1px solid #334155; border-radius: 14px; padding: 16px; }
  .lcd { background: linear-gradient(180deg, #3f842d 0%, #346f24 100%); border: 5px solid #0f172a;
         border-radius: 10px; padding: 12px 14px; display: flex; flex-direction: column;
         justify-content: center; align-items: center; gap: 6px;
         box-shadow: inset 0 0 18px rgba(0,0,0,0.45); transition: background .25s; }
  .lcd-row { font-family: 'Cascadia Mono', ui-monospace, SFMono-Regular, Menlo, Consolas, monospace !important;
             color: #e4ff9c; font-size: 25px; line-height: 1.2; letter-spacing: 2px;
             white-space: pre; overflow: hidden; max-width: 100%;
             text-shadow: 0 0 6px rgba(228, 255, 156, 0.25); }
  .lcd.off { background: #090d14; border-color: #1e293b; box-shadow: none; }
  .lcd.off .lcd-row { color: #1e293b; text-shadow: none; }
  .leds { display: flex; gap: 14px; align-items: center; margin: 12px 0; }
  .led-dot { width: 22px; height: 22px; border-radius: 50%; border: 2px solid #475569; }
  .fp-ring { width: 108px; height: 108px; border-radius: 50%; margin: 10px auto; display: flex;
             align-items: center; justify-content: center; border: 7px solid #0077ff;
             background: #0f172a; cursor: pointer; font-weight: 700; text-align: center;
             transition: transform .12s, box-shadow .2s; }
  .fp-ring:active { transform: scale(0.95); }
  .row { display: flex; gap: 8px; flex-wrap: wrap; margin-top: 8px; align-items: center; }
  button { background: #2563eb; color: #fff; border: 0; border-radius: 8px; padding: 7px 11px;
           font-weight: 600; cursor: pointer; font-size: 12px; }
  button.sec { background: #334155; }
  button.ok { background: #059669; }
  button.warn { background: #d97706; }
  button.err { background: #dc2626; }
  input, select { background: #0f172a; color: #f8fafc; border: 1px solid #475569;
                  border-radius: 8px; padding: 6px 9px; font-size: 12px; }
  .list { max-height: 205px; overflow-y: auto; border: 1px solid #334155; border-radius: 10px; padding: 6px; margin-top: 8px; }
  .item { display: flex; justify-content: space-between; align-items: center; padding: 6px 8px; border-bottom: 1px solid #263244; font-size: 13px; }
  .pill { font-size: 10px; padding: 2px 7px; border-radius: 99px; font-weight: 700; margin-left: 4px; }
  .p-ok { background: #064e3b; color: #6ee7b7; }
  .p-out { background: #1e3a8a; color: #93c5fd; }
  .p-sl { background: #78350f; color: #fcd34d; }
  .p-no { background: #334155; color: #cbd5e1; }
  .logs { background: #020617; font-family: ui-monospace, monospace; font-size: 12px; height: 190px;
          overflow-y: auto; padding: 10px; border-radius: 10px; color: #a5f3fc; margin-top: 8px; }
  .warn-banner { background: #451a03; border: 1px solid #d97706; color: #fde68a; border-radius: 8px; padding: 6px 10px; font-size: 11px; margin-top: 8px; display:none; }
  @media (max-width: 960px) { .grid { grid-template-columns: 1fr; } }
</style>
</head>
<body>
<div class="grid">
  <div class="card">
    <h1>APSACS v2.2 Virtual Terminal</h1>
    <div class="sub" id="statusLine">Loading live Supabase state...</div>

    <div class="lcd" id="lcdBox">
      <div class="lcd-row" id="lcd0">                </div>
      <div class="lcd-row" id="lcd1">                </div>
    </div>

    <div class="leds">
      <div><div class="led-dot" id="rgbLed"></div><small>WS2812B</small></div>
      <div><div class="led-dot" id="greenLed"></div><small>GREEN</small></div>
      <div><div class="led-dot" id="redLed"></div><small>RED</small></div>
      <label style="margin-left:auto;font-size:12px"><input type="checkbox" id="muteAudio"> Mute Buzzer</label>
    </div>

    <div class="row" id="wakeRow" style="display:none;margin-bottom:8px">
      <button class="ok" style="width:100%;padding:10px" onclick="setControl({wake_usb:true})">Plug USB 5V &amp; Power On Device</button>
    </div>

    <hr style="border-color:#334155">
    <h3 style="margin:8px 0 4px;font-size:14px">R503Pro Fingerprint Touch Pad</h3>
    <div class="fp-ring" id="fpRing" onclick="triggerActiveFp()">
      <span id="fpRingText">Touch<br>R503Pro</span>
    </div>
    <div class="row" style="justify-content:center">
      <input id="customSlot" type="number" min="1" max="1500" value="1" style="width:82px">
      <button class="ok" onclick="scanFp(+document.getElementById('customSlot').value)">Scan Slot</button>
      <button class="sec" onclick="scanFp(1499)">Unknown FP</button>
      <button class="warn" id="btnAutoEnroll" style="display:none" onclick="autoEnroll()">Auto-Complete Enroll</button>
    </div>

    <hr style="border-color:#334155;margin:12px 0">
    <h3 style="margin:0 0 6px;font-size:14px">Network, Battery &amp; RTC Clock Simulation</h3>
    <div class="row">
      <button id="btnNet" onclick="toggleOnline()">Toggle Online</button>
      <select id="transportSel" onchange="setControl({transport:this.value})">
        <option>Wi-Fi (Simulated)</option>
        <option>W5500 Ethernet</option>
      </select>
      <button class="sec" onclick="syncNow()">Force Sync</button>
    </div>
    <div class="row" style="margin-top:10px">
      <label style="font-size:12px">VBAT: <b id="vbatLbl">4.12V (91%)</b></label>
      <input id="vbatSlider" type="range" min="3.20" max="4.20" step="0.01" value="4.12" style="flex:1" onchange="setControl({battery_volts:parseFloat(this.value)})">
      <label style="font-size:12px"><input id="chgChk" type="checkbox" checked onchange="setControl({usb_charging:this.checked})"> USB 5V</label>
    </div>
    <div class="row">
      <button class="ok" onclick="setControl({battery_pct:100})">100%</button>
      <button class="warn" onclick="setControl({usb_charging:false,battery_pct:15})">15% Dead</button>
      <button class="err" onclick="setControl({usb_charging:false,battery_pct:6})">6% PowerOff</button>
    </div>
    <div class="row" style="margin-top:10px">
      <label style="font-size:12px">Date:</label>
      <input id="dateInput" type="date" onchange="setControl({date_override:this.value})">
      <label style="font-size:12px">PKT Time:</label>
      <input id="timeInput" type="time" onchange="setControl({time_override:this.value})">
    </div>
    <div class="row">
      <button class="sec" onclick="applyPreset(curState.recent_weekday,'07:55')">07:55 AM (IN)</button>
      <button class="sec" onclick="applyPreset(curState.recent_weekday,'13:30')">01:30 PM (OUT)</button>
      <button class="sec" onclick="applyPreset('','')">Live Clock</button>
    </div>
    <div class="warn-banner" id="futureWarn">Selected PKT time is in the future: Supabase RPC uses server now() when epoch &gt; now()+5m. Use yesterday/last weekday for past-time RPC tests.</div>
  </div>

  <div style="display:flex;flex-direction:column;gap:14px">
    <div class="card">
      <div style="display:flex;justify-content:space-between;align-items:center;flex-wrap:wrap;gap:8px">
        <h3 style="margin:0;font-size:15px">PN532 RFID Reader — Real DB Student Cards (<span id="rfidCount">0</span>)</h3>
        <div class="row" style="margin:0">
          <input id="customUid" placeholder="Custom UID e.g. DEADC0DE" style="width:195px">
          <button onclick="tapRfid(document.getElementById('customUid').value)">Tap UID</button>
          <button class="sec" onclick="tapRfid(Math.random().toString(16).slice(2,10).toUpperCase())">Random Unknown</button>
        </div>
      </div>
      <div class="list" id="rfidList"></div>
    </div>

    <div class="card">
      <h3 style="margin:0;font-size:15px">R503Pro Fingerprint Roster — Real DB Teachers &amp; Staff (<span id="fpCount">0</span>)</h3>
      <div class="list" id="fpList"></div>
    </div>

    <div class="card">
      <div style="display:flex;justify-content:space-between;align-items:center">
        <h3 style="margin:0;font-size:15px">Offline SPIFFS Flash Queue (<span id="pendCount">0</span>) &amp; Live Supabase Logs</h3>
      </div>
      <div class="logs" id="logBox"></div>
    </div>
  </div>
</div>

<script>
let lastToneSeq = 0;
let audioCtx = null;
let curState = {};

function pad16(s) {
  const str = (s || "").slice(0, 16);
  return str + " ".repeat(Math.max(0, 16 - str.length));
}

function drawLcd(s) {
  const box = document.getElementById('lcdBox');
  if (s.powered_off) {
    box.classList.add('off');
    document.getElementById('lcd0').textContent = pad16("");
    document.getElementById('lcd1').textContent = pad16("");
    return;
  }
  box.classList.remove('off');
  document.getElementById('lcd0').textContent = pad16(s.lcd0 || s.lcd0_full || "");
  document.getElementById('lcd1').textContent = pad16(s.lcd1 || "");
}

function beep(kind) {
  if (document.getElementById('muteAudio').checked || !kind) return;
  try {
    audioCtx = audioCtx || new (window.AudioContext || window.webkitAudioContext)();
    const osc = audioCtx.createOscillator();
    const gain = audioCtx.createGain();
    osc.connect(gain); gain.connect(audioCtx.destination);
    gain.gain.value = 0.08;
    osc.frequency.value = kind === 1 ? 2200 : (kind === 3 ? 520 : (kind === 4 ? 1900 : 1500));
    osc.start();
    setTimeout(() => osc.stop(), kind === 3 ? 220 : 110);
  } catch (e) {}
}

async function api(path, body) {
  const r = await fetch(path, body ? {
    method: 'POST', headers: {'Content-Type':'application/json'}, body: JSON.stringify(body)
  } : undefined);
  return r.json();
}

function statePill(state, shortLeave) {
  if (state >= 2) return '<span class="pill p-out">OUT</span>';
  if (state === 1) {
    return '<span class="pill p-ok">IN</span>' + (shortLeave ? '<span class="pill p-sl">SHORT LEAVE OK</span>' : '');
  }
  return '<span class="pill p-no">READY</span>';
}

function render(s) {
  curState = s;
  drawLcd(s);

  document.getElementById('rgbLed').style.background = s.rgb_color;
  document.getElementById('greenLed').style.background = s.green_led ? '#22c55e' : '#0f172a';
  document.getElementById('redLed').style.background = s.red_led ? '#ef4444' : '#0f172a';
  document.getElementById('wakeRow').style.display = s.powered_off ? 'flex' : 'none';
  const ring = document.getElementById('fpRing');
  ring.style.borderColor = s.fp_ring_color;
  ring.style.boxShadow = s.powered_off ? 'none' : `0 0 18px ${s.fp_ring_color}66`;

  if (s.last_tone && s.last_tone.seq !== lastToneSeq) {
    lastToneSeq = s.last_tone.seq;
    beep(s.last_tone.kind);
  }

  document.getElementById('statusLine').textContent =
    (s.powered_off ? 'DEEP SLEEP (OFF)' : (s.online_mode ? 'ONLINE' : 'OFFLINE')) +
    ` • ${s.transport} • ${s.current_date} ${s.current_time_12h}` +
    (s.is_after_10am ? ' (Checkout Window >=10AM)' : ' (Check-IN Window <10AM)') +
    (s.is_weekend ? ' • Weekend Off' : '') + (s.pairing_mode ? ' • PAIRING ON' : '');

  const btnNet = document.getElementById('btnNet');
  btnNet.textContent = s.online_mode ? 'Go Offline (Test Queue)' : 'Go Online (Sync Queue)';
  btnNet.className = s.online_mode ? 'warn' : 'ok';

  document.getElementById('vbatLbl').textContent = `${s.battery_volts.toFixed(2)}V (${s.battery_pct}%)`;
  document.getElementById('vbatSlider').value = s.battery_volts;
  document.getElementById('chgChk').checked = s.usb_charging;
  document.getElementById('futureWarn').style.display = s.future_clock_warning ? 'block' : 'none';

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
     <span>${statePill(c.state, c.short_leave)}
     <button style="margin-left:6px;padding:4px 9px" onclick="tapRfid('${c.uid}')">Tap</button></span></div>`
  ).join('') || '<div class="item">No RFID cards cached</div>';

  document.getElementById('fpCount').textContent = s.fp_roster.length;
  document.getElementById('fpList').innerHTML = s.fp_roster.map(f =>
    `<div class="item"><span><b>${f.name}</b> <small style="color:#94a3b8">Slot #${f.slot_id}</small></span>
     <span>${statePill(f.state, f.short_leave)}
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
async function applyPreset(d, t) {
  document.getElementById('dateInput').value = d || '';
  document.getElementById('timeInput').value = t || '';
  await setControl({date_override: d || '', time_override: t || ''});
}
async function syncNow() { await api('/api/sync', {}); refresh(); }

refresh();
setInterval(refresh, 400);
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
    """End-to-end verification: live read-only Supabase RPC checks + offline state machine tests."""
    # 1. Fixed 16x2 LCD fit check ("..." ONLY when > 16 chars)
    assert fit_lcd16("Scan Card/Finger") == "Scan Card/Finger"
    assert fit_lcd16("Arslan Haider") == "Arslan Haider"
    assert fit_lcd16("Charging!!!") == "Charging!!!"
    assert fit_lcd16("Muhammad Mateen Khan") == "Muhammad Mate..."
    assert fit_lcd16("Wifi Not Connected") == "Wifi Not Conn..."
    print("[PASS] 16-char Ellipsis Helper (no slide; '...' only when > 16 chars)")

    # 2. Local tap state transitions & LCD outcomes
    d1, s1, sl1 = evaluate_tap_transition(0, 0, False)
    assert (d1, s1) == (1, 1), f"Expected Check-IN (1,1), got {(d1, s1)}"
    d2, s2, sl2 = evaluate_tap_transition(s1, sl1, False)
    assert d2 == 3, f"Expected Pre-10AM Already Marked (3), got {d2}"
    d3, s3, _ = evaluate_tap_transition(s2, 0, True)
    assert d3 == 4, f"Expected Post-10AM No Short Leave (4), got {d3}"
    d4, s4, sl4 = evaluate_tap_transition(s3, 1, True)
    assert (d4, s4, sl4) == (2, 2, 0), f"Expected Approved Short Leave OUT (2,2,0), got {(d4, s4, sl4)}"
    d5, _, _ = evaluate_tap_transition(s4, sl4, True)
    assert d5 == 3, f"Expected Post-OUT Already Marked (3), got {d5}"

    # 3. Idle online vs offline, tap text formatting, battery events, <=15% dead, <=6% shutdown + wake
    local_dev = VirtualAttendanceDevice(online=True)
    local_dev.cloud_online = True
    local_dev.cloud_date_verified = True
    local_dev.is_weekend = False
    local_dev.date_override = most_recent_weekday_iso()
    local_dev.time_override = "08:15"
    snap = local_dev.snapshot()
    assert snap["lcd0"] == "Scan Card/Finger", f"Unexpected online idle lcd0: {snap['lcd0']}"
    assert "| 08:15 AM" in snap["lcd1"], f"Unexpected online idle lcd1: {snap['lcd1']}"

    # Tap outcome without Hi, Bye, or [OK], plus >16 char ellipsis
    local_dev.rfid_roster = [{"uid": "AABBCCDD", "state": 0, "marked": False, "short_leave": 0, "name": "Muhammad Mateen Khan"}]
    local_dev.tap_rfid("AABBCCDD")
    snap = local_dev.snapshot()
    assert snap["lcd0"] == "Muhammad Mate..." and snap["lcd1"] == "IN: 08:15 AM", f"Tap outcome mismatch: {snap}"
    local_dev.feedback_until = 0.0

    # Offline idle display & scanning
    snap = local_dev.set_controls({"online": False})
    assert snap["lcd0"] == "Wifi Not Conn..." and snap["lcd1"] == "But You can Scan", f"Offline idle mismatch: {snap}"

    # Unplug USB + 15% warning
    snap = local_dev.set_controls({"usb_charging": False, "battery_pct": 15})
    assert snap["lcd0"] == "Discharged!!!" and snap["lcd1"] == "Percentage: 15%", f"Discharged popup mismatch: {snap}"
    local_dev.feedback_until = 0.0
    snap = local_dev.snapshot()
    assert snap["lcd0"] == "Battery is Dead" and snap["lcd1"] == "Percentage: 15%", f"15% idle mismatch: {snap}"

    # Plug USB back -> Charging popup
    snap = local_dev.set_controls({"usb_charging": True, "battery_pct": 15})
    assert snap["lcd0"] == "Charging!!!" and snap["lcd1"] == "Percentage: 15%", f"Charging popup mismatch: {snap}"

    # Drop to 6% & unplug -> countdown -> shutdown -> USB wake
    local_dev.set_controls({"usb_charging": False, "battery_pct": 6})
    local_dev.feedback_until = 0.0
    snap = local_dev.snapshot()
    assert snap["lcd0"] == "Battery is Dead" and "Power Off in" in snap["lcd1"], f"Countdown mismatch: {snap}"
    local_dev.shutdown_started_at = time.time() - 5.2
    snap = local_dev.snapshot()
    assert snap["powered_off"] is True and snap["lcd0"] == "", f"Deep sleep mismatch: {snap}"
    snap = local_dev.set_controls({"wake_usb": True})
    assert snap["powered_off"] is False and snap["lcd0"] == "Charging!!!", f"USB wake mismatch: {snap}"
    print("[PASS] Tap Texts, Offline Screen, Charging/Dead/Countdown -> Deep Sleep -> USB Wake")

    # 4. Live Supabase RPC checks (read-only + unassigned slot)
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

    res_fp = call_supabase_rpc("esp32_mark_fp_tap", {
        "p_slot_id": 1499,
        "p_date": most_recent_weekday_iso(),
        "p_check_in_epoch": int(time.time()),
        "p_device_key": DEVICE_API_KEY,
    })
    assert res_fp == "NEW:1499", f"Expected NEW:1499 for unassigned slot, got {res_fp}"
    print(f"[PASS] FP Tap RPC Check (unassigned slot 1499) -> {res_fp}")


def main():
    parser = argparse.ArgumentParser(description="APSACS v2.2 Virtual Hardware Simulator")
    parser.add_argument("--port", type=int, default=5055)
    parser.add_argument("--self-test", action="store_true", help="Run automated Supabase & state-machine E2E checks and exit")
    args = parser.parse_args()

    if args.self_test:
        run_self_test()
        return

    device = VirtualAttendanceDevice(online=True)
    device.start_background()
    server = ThreadedHTTPServer(("127.0.0.1", args.port), make_handler(device))
    print(f"APSACS v2.2 Virtual Terminal running at http://127.0.0.1:{args.port}")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        device.stop()
        server.shutdown()


if __name__ == "__main__":
    main()
