#!/usr/bin/env python3
"""usblinkd - always-on USBLink daemon (systemd user service).

Plug the phone in -> the daemon sees it over adb, opens the USBLink app (or resumes the last
session), waits for the user to pick a mode on the phone or on the PC (`usblink start game`),
prepares the Hyprland virtual screen / Waydroid, and runs usblink-host on the connected socket.
Everything is retried: phone unplug, app closed, stuck Android boot, lost virtual screen.
"""
import configparser
import json
import os
import re
import select
import signal
import socket
import struct
import subprocess
import sys
import threading
import time

BASE = os.path.dirname(os.path.abspath(__file__))
HOST_BIN = os.path.join(BASE, "host", "usblink-host")
APK = os.path.join(BASE, "android", "usblink-client.apk")
WD_LAUNCH = os.path.join(BASE, "wd_launch.py")
APK_VERSION = 5
PKG = "com.usblink.client"
ACTIVITY = PKG + "/.MainActivity"
RUN_DIR = os.environ.get("XDG_RUNTIME_DIR", f"/run/user/{os.getuid()}")
CTL_SOCK = os.path.join(RUN_DIR, "usblink.sock")
HOST_LOG = os.path.join(RUN_DIR, "usblink-host.log")
CFG_PATH = os.path.expanduser("~/.config/usblink/usblink.conf")
OWNED_FLAG = os.path.join(RUN_DIR, "usblink-waydroid-owned")  # Waydroid was started by usblink
PORT = 27183
TOUCH_DEV = "usblink-virtual-touchscreen"

MODES = {"menu": 0, "game": 1, "android": 2, "desktop": 3}
MODE_NAMES = {v: k for k, v in MODES.items()}
MODE_LABEL = {1: "Liên Quân", 2: "Android", 3: "Màn hình PC"}

MSG_MODE = 0x05
MSG_STATUS, MSG_HELLO, MSG_TOUCH, MSG_ACK, MSG_PONG, MSG_START, MSG_IDR = 0x04, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15

DEFAULT_CFG = """# USBLink - sua xong thi chay: systemctl --user restart usblinkd
[usblink]
# Khi cam dien thoai: menu | game | android | desktop | none
on_plug = menu
# Neu rut cap giua chung va cam lai trong N phut thi tu vao lai che do cu
resume_minutes = 10
# Tu tat Waydroid (do usblink bat) sau N phut khong dung; 0 = khong tat
waydroid_idle_stop_minutes = 15
# Do phan giai man ao Waydroid (chieu cao, chieu rong tinh theo ty le man dien thoai)
height = 576
fps = 90
bitrate_mbps = 12
codec = hevc
# Che do Man hinh PC: thu nho ve chieu cao nay
desktop_height = 720
desktop_fps = 60
desktop_bitrate_mbps = 16
game_package = com.garena.game.kgvn
"""


def log(*a):
    print(time.strftime("%H:%M:%S"), *a, flush=True)


def load_cfg():
    if not os.path.exists(CFG_PATH):
        os.makedirs(os.path.dirname(CFG_PATH), exist_ok=True)
        with open(CFG_PATH, "w") as f:
            f.write(DEFAULT_CFG)
    cp = configparser.ConfigParser(inline_comment_prefixes=("#",))
    cp.read_string(DEFAULT_CFG)
    cp.read(CFG_PATH)
    return cp["usblink"]


def run(cmd, timeout=10, check_out=True):
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
        return p.returncode, (p.stdout + p.stderr).strip()
    except subprocess.TimeoutExpired:
        return 124, "timeout"
    except FileNotFoundError as e:
        return 127, str(e)


def spawn_detached(cmd, logfile):
    with open(logfile, "ab") as lf:
        subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=lf, stderr=lf, start_new_session=True)


class PrepError(Exception):
    pass


class Cancelled(Exception):
    pass


# ----------------------------------------------------------------------------- Hyprland

def hypr_env():
    """Hyprland restarts change the instance signature; always pick the live one."""
    base = os.path.join(RUN_DIR, "hypr")
    try:
        cands = [d for d in os.listdir(base) if os.path.exists(os.path.join(base, d, ".socket.sock"))]
        cands.sort(key=lambda d: os.path.getmtime(os.path.join(base, d)), reverse=True)
        if cands:
            os.environ["HYPRLAND_INSTANCE_SIGNATURE"] = cands[0]
    except FileNotFoundError:
        pass


def hypr_json(what):
    hypr_env()
    rc, out = run(["hyprctl", *what.split(), "-j"], timeout=5)
    if rc != 0:
        return []
    try:
        return json.loads(out)
    except json.JSONDecodeError:
        return []


def hypr_eval(lua):
    hypr_env()
    rc, out = run(["hyprctl", "eval", lua], timeout=5)
    if rc != 0 or out.startswith("error"):
        log("hyprctl eval failed:", lua, "->", out)
        return False
    return True


def monitors():
    return hypr_json("monitors all")


def primary_monitor():
    ms = [m for m in monitors() if not m["name"].startswith("HEADLESS") and not m.get("disabled")]
    focused = [m for m in ms if m.get("focused")]
    return (focused or ms or [None])[0]


def waydroid_windows():
    return [c for c in hypr_json("clients")
            if "waydroid" in (c.get("class", "") + c.get("initialClass", "")).lower()]


# ----------------------------------------------------------------------------- adb

def adb(serial, *args, timeout=15):
    return run(["adb", "-s", serial, *args], timeout=timeout)


def usb_devices():
    """[(serial, state)] for USB-attached adb devices only (ignores Waydroid's own adbd)."""
    rc, out = run(["adb", "devices", "-l"], timeout=8)
    devs = []
    if rc != 0:
        return devs
    for line in out.splitlines()[1:]:
        parts = line.split()
        if len(parts) >= 2 and ("usb:" in line or parts[1] in ("unauthorized", "no permissions")) and ":" not in parts[0]:
            devs.append((parts[0], parts[1]))
    return devs


def usb_has_adb_interface():
    """True if any plugged USB device exposes an ADB interface (class ff / subclass 42 / proto 01)."""
    base = "/sys/bus/usb/devices"
    try:
        for d in os.listdir(base):
            p = os.path.join(base, d)
            try:
                with open(os.path.join(p, "bInterfaceClass")) as f1, \
                        open(os.path.join(p, "bInterfaceSubClass")) as f2, \
                        open(os.path.join(p, "bInterfaceProtocol")) as f3:
                    if (f1.read().strip(), f2.read().strip(), f3.read().strip()) == ("ff", "42", "01"):
                        return True
            except OSError:
                continue
    except OSError:
        pass
    return False


# ----------------------------------------------------------------------------- socket helpers

def recv_exact(sock, n, timeout):
    sock.settimeout(timeout)
    buf = b""
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise ConnectionError("closed")
        buf += chunk
    return buf


def send_status(sock, text):
    data = text.encode("utf-8")[:1000]
    try:
        sock.settimeout(2)
        sock.sendall(struct.pack("<BH", MSG_STATUS, len(data)) + data)
    except OSError:
        pass


def read_phone_msg(sock):
    """Read one phone->PC message while not streaming. Returns ('start', mode) / ('other', None).
    Raises ConnectionError when the phone side closed."""
    t = recv_exact(sock, 1, 2)[0]
    if t == MSG_START:
        return "start", recv_exact(sock, 1, 2)[0]
    if t == MSG_IDR:
        return "other", None
    if t == MSG_PONG:
        recv_exact(sock, 8, 2)
        return "other", None
    if t == MSG_ACK:
        recv_exact(sock, 12, 2)
        return "other", None
    if t == MSG_TOUCH:
        n = recv_exact(sock, 1, 2)[0]
        if n:
            recv_exact(sock, n * 9, 2)
        return "other", None
    if t == MSG_HELLO:
        recv_exact(sock, 8, 2)
        return "other", None
    raise ConnectionError(f"unknown message 0x{t:02x}")


# ----------------------------------------------------------------------------- daemon

class Daemon:
    def __init__(self):
        self.cfg = load_cfg()
        self.lock = threading.Lock()
        self.wake_r, self.wake_w = os.pipe()
        os.set_blocking(self.wake_r, False)
        self.running = True

        self.state = "no_phone"
        self.serial = None
        self.serial_state = None
        self.phone = None
        self.mode = 0
        self.out = None
        self.error = ""
        self.host = None
        self.forward_ok_at = 0

        self.pending_start = 0        # mode requested from the PC
        self.stop_requested = False
        self.stop_waydroid = False
        self.suppress_resume_until = 0.0  # after a PC-side stop, ignore the app's auto-reconnect
        self.auto_retry = 0           # mode to restart after a recoverable stream failure
        self.retry_count = 0

        self.last_mode = 0
        self.last_end = 0.0
        self.unplugged_mid_session = False
        self.last_activity = time.time()
        self.win_known = set()
        self.win_target = None
        self.win_want = None
        self.full_ui_at = 0.0
        self.refocus = 0
        self.adb_missing_since = 0.0
        self.adb_restart_at = 0.0

    # Survives daemon restarts (but not reboots), so idle auto-stop keeps working.
    @property
    def we_started_waydroid(self):
        return os.path.exists(OWNED_FLAG)

    @we_started_waydroid.setter
    def we_started_waydroid(self, value):
        if value:
            open(OWNED_FLAG, "w").close()
        elif os.path.exists(OWNED_FLAG):
            os.remove(OWNED_FLAG)

    # ----- plumbing
    def wake(self):
        try:
            os.write(self.wake_w, b"x")
        except OSError:
            pass

    def drain_wake(self):
        try:
            while os.read(self.wake_r, 64):
                pass
        except BlockingIOError:
            pass

    def sleep(self, sec):
        select.select([self.wake_r], [], [], sec)
        self.drain_wake()

    def status_dict(self):
        with self.lock:
            return {
                "state": self.state, "serial": self.serial, "adb_state": self.serial_state,
                "mode": MODE_NAMES.get(self.mode, "?"), "output": self.out, "phone": self.phone,
                "last_error": self.error, "waydroid_started_by_usblink": self.we_started_waydroid,
                "host_log": HOST_LOG, "config": CFG_PATH,
            }

    # ----- control socket (used by the `usblink` CLI)
    def control_server(self):
        try:
            os.unlink(CTL_SOCK)
        except FileNotFoundError:
            pass
        srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        srv.bind(CTL_SOCK)
        os.chmod(CTL_SOCK, 0o600)
        srv.listen(4)
        while self.running:
            try:
                c, _ = srv.accept()
            except OSError:
                continue
            threading.Thread(target=self.handle_ctl, args=(c,), daemon=True).start()

    def handle_ctl(self, c):
        try:
            c.settimeout(5)
            line = c.makefile().readline()
            req = json.loads(line or "{}")
            resp = self.ctl(req)
        except Exception as e:  # noqa: BLE001
            resp = {"ok": False, "msg": f"lỗi: {e}"}
        try:
            c.sendall((json.dumps(resp, ensure_ascii=False) + "\n").encode())
        except OSError:
            pass
        c.close()

    def ctl(self, req):
        cmd = req.get("cmd")
        if cmd == "status":
            return {"ok": True, "status": self.status_dict()}
        if cmd == "start":
            mode = MODES.get(req.get("mode", "game"), -1)
            if mode <= 0:
                return {"ok": False, "msg": "chế độ phải là game | android | desktop"}
            with self.lock:
                if not self.serial:
                    if self.serial_state == "unauthorized":
                        return {"ok": False, "msg": "Điện thoại chưa cho phép gỡ lỗi USB: mở khóa máy và bấm Cho phép."}
                    return {"ok": False, "msg": "Chưa thấy điện thoại qua USB (kiểm tra cáp và Gỡ lỗi USB)."}
                if self.state == "streaming" and self.mode == mode:
                    self.refocus = mode
                    self.wake()
                    return {"ok": True, "msg": f"Đã đưa {MODE_LABEL[mode]} lên màn hình điện thoại."}
                self.pending_start = mode
                if self.state in ("streaming", "preparing"):
                    self.stop_requested = True
            self.wake()
            return {"ok": True, "msg": f"Đã gửi lệnh mở {MODE_LABEL[mode]} trên điện thoại."}
        if cmd == "stop":
            with self.lock:
                self.pending_start = 0
                self.auto_retry = 0
                self.stop_requested = True
                self.last_mode = 0
                self.suppress_resume_until = time.time() + 6
                busy = self.state in ("streaming", "preparing")
                self.stop_waydroid = bool(req.get("all")) and busy
            if req.get("all") and not busy:
                threading.Thread(target=self.stop_waydroid_now, daemon=True).start()
            self.wake()
            return {"ok": True, "msg": "Đã dừng." + (" Waydroid sẽ được tắt." if req.get("all") else "")}
        return {"ok": False, "msg": "lệnh không hợp lệ"}

    # ----- phone side
    def ensure_app(self, serial):
        rc, out = adb(serial, "shell", "dumpsys", "package", PKG)
        m = re.search(r"versionCode=(\d+)", out)
        if m and int(m.group(1)) >= APK_VERSION:
            return
        log("installing USBLink app on phone", serial)
        rc, out = adb(serial, "install", "-r", APK, timeout=120)
        log("install:", out.splitlines()[-1] if out else rc)

    def ensure_forward(self, serial, force=False):
        if not force and time.time() - self.forward_ok_at < 5:
            return
        rc, out = run(["adb", "-s", serial, "forward", "--list"], timeout=5)
        if f"tcp:{PORT} localabstract:usblink_v1" not in out:
            adb(serial, "forward", f"tcp:{PORT}", "localabstract:usblink_v1", timeout=5)
        self.forward_ok_at = time.time()

    def launch_app(self, serial, mode_name=None):
        adb(serial, "shell", "input", "keyevent", "KEYCODE_WAKEUP", timeout=5)
        args = ["shell", "am", "start", "-n", ACTIVITY]
        if mode_name:
            args += ["--es", "mode", mode_name]
        rc, out = adb(serial, *args, timeout=10)
        log("launch app", mode_name or "", "->", "ok" if rc == 0 else out)

    def handshake(self):
        try:
            s = socket.create_connection(("127.0.0.1", PORT), timeout=1.5)
        except OSError:
            return None, None
        try:
            hello = recv_exact(s, 9, 1.5)
            if hello[0] != MSG_HELLO:
                raise ConnectionError("bad hello")
            _, ver, w, h, hz, mode = struct.unpack("<BBHHHB", hello)
            return s, {"version": ver, "w": w, "h": h, "hz": hz, "mode": mode}
        except (OSError, ConnectionError):
            s.close()
            return None, None

    def on_plugged(self, serial):
        log("phone plugged:", serial)
        self.ensure_app(serial)
        self.ensure_forward(serial, force=True)
        resume = (self.unplugged_mid_session and self.last_mode
                  and time.time() - self.last_end < self.cfg.getint("resume_minutes") * 60)
        if resume:
            log("resuming", MODE_NAMES[self.last_mode])
            self.launch_app(serial, MODE_NAMES[self.last_mode])
        elif self.pending_start:
            self.launch_app(serial, MODE_NAMES[self.pending_start])
            self.pending_start = 0
        elif self.cfg.get("on_plug") in MODES:
            self.launch_app(serial, self.cfg.get("on_plug"))
        self.unplugged_mid_session = False

    def heal_adb(self, devs):
        """The adb server sometimes misses a re-enumerated phone (cable wiggle). The USB ADB
        interface is there but `adb devices` is empty: restart the adb server."""
        if devs or not usb_has_adb_interface():
            self.adb_missing_since = 0.0
            return
        now = time.time()
        if not self.adb_missing_since:
            self.adb_missing_since = now
        elif now - self.adb_missing_since > 6 and now - self.adb_restart_at > 30:
            log("phone on USB but invisible to adb -> restarting adb server")
            run(["adb", "kill-server"], timeout=10)
            run(["adb", "start-server"], timeout=20)
            self.adb_restart_at = time.time()
            self.adb_missing_since = 0.0

    # ----- main loop
    def loop(self):
        while self.running:
            devs = usb_devices()
            ready = [d for d in devs if d[1] == "device"]
            if not ready:
                self.heal_adb(devs)
                with self.lock:
                    if self.serial:
                        log("phone unplugged")
                    self.serial = None
                    self.serial_state = devs[0][1] if devs else None
                    self.state = "no_phone"
                self.housekeeping()
                self.sleep(1.0)
                continue
            serial = ready[0][0]
            if serial != self.serial:
                with self.lock:
                    self.serial, self.serial_state = serial, "device"
                try:
                    self.on_plugged(serial)
                except Exception as e:  # noqa: BLE001
                    log("plug setup error:", e)
            self.ensure_forward(serial)

            sock, hello = self.handshake()
            if not sock:
                with self.lock:
                    self.state = "waiting_app"
                    pend = self.pending_start
                    self.pending_start = 0
                if pend:
                    self.launch_app(serial, MODE_NAMES[pend])
                self.housekeeping()
                self.sleep(1.0)
                continue
            try:
                self.run_connection(sock, hello)
            except Exception as e:  # noqa: BLE001
                log("connection error:", repr(e))
            finally:
                try:
                    sock.close()
                except OSError:
                    pass
            self.sleep(0.3)

    def run_connection(self, sock, hello):
        with self.lock:
            self.phone = hello
        mode = hello["mode"]
        log("phone app connected:", hello)
        with self.lock:
            if self.pending_start:
                mode, self.pending_start = self.pending_start, 0
            elif mode and time.time() < self.suppress_resume_until:
                mode = 0
                send_status(sock, "Đã dừng từ máy tính.")
        while self.running:
            if mode == 0:
                with self.lock:
                    self.state = "menu"
                    mode = self.pending_start or self.auto_retry
                    from_pc = bool(self.pending_start)
                    self.pending_start = 0
                    self.auto_retry = 0
                    self.stop_requested = False
                if mode and from_pc:
                    self.launch_app(self.serial)  # bring the app to the front
            if mode == 0:
                r, _, _ = select.select([sock, self.wake_r], [], [], 2.0)
                if self.wake_r in r:
                    self.drain_wake()
                if sock in r:
                    kind, val = read_phone_msg(sock)   # ConnectionError -> app gone
                    if kind == "start" and val in MODE_LABEL:
                        mode = val
                self.housekeeping()
                continue
            ok = self.session(sock, mode)
            if not ok:
                mode = 0          # preparation failed, socket still open: back to menu
                continue
            return                # stream ended; host closed the socket

    # ----- one streaming session
    def check_cancel(self, sock):
        if self.stop_requested:
            raise Cancelled()
        r, _, _ = select.select([sock], [], [], 0)
        while r:
            read_phone_msg(sock)  # raises ConnectionError if the user left
            r, _, _ = select.select([sock], [], [], 0)

    def session(self, sock, mode):
        with self.lock:
            self.state, self.mode, self.error = "preparing", mode, ""
            self.stop_requested = False
        self.last_activity = time.time()
        label = MODE_LABEL[mode]
        log("preparing", label)
        send_status(sock, f"Đang chuẩn bị {label} trên máy tính…")
        cfg = self.cfg
        try:
            if mode == 3:
                mon = primary_monitor()
                if not mon:
                    raise PrepError("không tìm thấy màn hình laptop")
                out = mon["name"]
                fps, max_h = cfg.getint("desktop_fps"), cfg.getint("desktop_height")
                bitrate = int(cfg.getfloat("desktop_bitrate_mbps") * 1e6)
            else:
                out = self.prepare_waydroid(sock, mode)
                fps, max_h = cfg.getint("fps"), 0
                bitrate = int(cfg.getfloat("bitrate_mbps") * 1e6)
        except Cancelled:
            log("preparation cancelled")
            send_status(sock, "!Đã hủy.")
            return False
        except PrepError as e:
            log("preparation failed:", e)
            with self.lock:
                self.error = str(e)
                self.state = "menu"
            send_status(sock, f"!Lỗi: {e}")
            return False

        with self.lock:
            self.out = out
            self.state = "streaming"
        send_status(sock, f"Đang mở {label}…")
        try:  # tell the app which mode runs, so it can resume it after a link drop
            sock.sendall(bytes([MSG_MODE, mode]))
        except OSError:
            pass
        sock.setblocking(True)
        fd = sock.fileno()
        cmd = [HOST_BIN, "--output", out, "--fd", str(fd), "--codec", cfg.get("codec"),
               "--fps", str(fps), "--bitrate", str(bitrate), "--max-height", str(max_h)]
        log("stream start:", " ".join(cmd[1:]))
        try:
            if os.path.getsize(HOST_LOG) > 2_000_000:
                os.replace(HOST_LOG, HOST_LOG + ".1")
        except OSError:
            pass
        with open(HOST_LOG, "a") as lf:
            lf.write(f"\n===== {time.strftime('%F %T')} {MODE_NAMES[mode]} on {out} =====\n")
            lf.flush()
            self.host = subprocess.Popen(cmd, pass_fds=(fd,), stdout=lf, stderr=lf, stdin=subprocess.DEVNULL)
        threading.Thread(target=self.bind_touch, args=(out,), daemon=True).start()
        started = time.time()

        tick = 0
        while self.host.poll() is None:
            self.sleep(1.0)
            tick += 1
            if self.refocus and mode != 3:
                self.refocus = 0
                try:
                    self.bring_front(None, mode)
                except Exception as e:  # noqa: BLE001
                    log("refocus:", e)
            if mode != 3 and tick % 2 == 0:
                try:
                    self.keep_waydroid_placed(out)
                except Exception as e:  # noqa: BLE001
                    log("placement watcher:", e)
            if self.stop_requested:
                log("stop requested")
                self.host.terminate()
                try:
                    self.host.wait(3)
                except subprocess.TimeoutExpired:
                    self.host.kill()
        rc = self.host.wait()
        self.host = None
        dur = time.time() - started
        log(f"stream ended rc={rc} after {dur:.0f}s")
        hypr_eval("hl.config({ input = { touchdevice = { output = '[[Auto]]' } } })")

        with self.lock:
            self.state = "menu"
            self.out = None
            self.last_end = time.time()
            self.last_activity = time.time()
            stopped = self.stop_requested
            self.last_mode = 0 if stopped else mode
            if rc == 3 and not stopped:
                # virtual screen vanished (Hyprland reload etc.): rebuild it and continue
                self.retry_count = self.retry_count + 1 if dur < 30 else 1
                if self.retry_count <= 3:
                    self.auto_retry = mode
                    log("capture lost, auto-retry", self.retry_count)
                else:
                    self.error = "Mất màn hình ảo liên tục, đã dừng thử lại"
            if self.stop_waydroid:
                self.stop_waydroid = False
                threading.Thread(target=self.stop_waydroid_now, daemon=True).start()
        # Was it an unplug (resume on replug) or did the user leave on purpose?
        time.sleep(1.5)
        if not [d for d in usb_devices() if d[0] == self.serial and d[1] == "device"]:
            self.unplugged_mid_session = not stopped
        return True

    def bind_touch(self, out):
        for _ in range(40):
            devs = hypr_json("devices")
            if any(t.get("name") == TOUCH_DEV for t in devs.get("touch", [])) if isinstance(devs, dict) else False:
                break
            time.sleep(0.15)
        else:
            log("touch device did not appear")
            return
        hypr_eval(f"hl.config({{ input = {{ touchdevice = {{ output = '{out}' }} }} }})")
        hypr_eval(f"hl.device({{ name = '{TOUCH_DEV}', output = '{out}', enabled = true }})")
        log("touch bound to", out)

    # ----- Waydroid / virtual screen
    def ensure_headless(self):
        ph = self.phone or {"w": 1612, "h": 720}
        h = self.cfg.getint("height") & ~1
        w = int(round(h * ph["w"] / max(1, ph["h"]) / 8.0)) * 8
        fps = self.cfg.getint("fps")
        ms = monitors()
        heads = [m for m in ms if m["name"].startswith("HEADLESS")]
        if not heads:
            hypr_env()
            run(["hyprctl", "output", "create", "headless"], timeout=5)
            for _ in range(20):
                time.sleep(0.2)
                ms = monitors()
                heads = [m for m in ms if m["name"].startswith("HEADLESS")]
                if heads:
                    break
        if not heads:
            raise PrepError("không tạo được màn hình ảo Hyprland")
        mon = heads[0]
        name = mon["name"]
        far_x = max((m["x"] + m["width"] for m in ms if m["name"] != name), default=1920) + 4000
        if (mon["width"], mon["height"]) != (w, h) or abs(mon["refreshRate"] - fps) > 1 \
                or mon.get("disabled") or mon["x"] < far_x - 4000:
            hypr_eval(f"hl.monitor({{ output = '{name}', mode = '{w}x{h}@{fps}', position = '{far_x}x0', scale = 1 }})")
            time.sleep(0.3)
        mon = next((m for m in monitors() if m["name"] == name), None)
        if not mon or mon["width"] != w or mon["height"] != h:
            raise PrepError(f"màn hình ảo {name} không nhận độ phân giải {w}x{h}")
        return mon

    def waydroid_booted(self):
        rc, out = run(["waydroid", "prop", "get", "sys.boot_completed"], timeout=4)
        return rc == 0 and out.strip().endswith("1")

    def waydroid_running(self):
        rc, out = run(["waydroid", "status"], timeout=8)
        return re.search(r"Session:\s*RUNNING", out) is not None

    def start_waydroid_and_wait(self, sock, timeout):
        if not self.waydroid_running():
            log("starting Waydroid session")
            spawn_detached(["waydroid", "session", "start"], os.path.join(RUN_DIR, "usblink-waydroid.log"))
            self.we_started_waydroid = True
        t0 = time.time()
        while time.time() - t0 < timeout:
            self.check_cancel(sock)
            if self.waydroid_booted():
                return True
            time.sleep(1.0)
        return False

    def stop_waydroid_now(self):
        log("stopping Waydroid session")
        run(["waydroid", "session", "stop"], timeout=60)
        self.we_started_waydroid = False

    def prepare_waydroid(self, sock, mode):
        mon = self.ensure_headless()
        out = mon["name"]
        send_status(sock, "Đang khởi động Android (Waydroid)…")
        if not self.start_waydroid_and_wait(sock, 50):
            log("Android stuck at boot -> restarting Waydroid session")
            send_status(sock, "Android bị kẹt khi khởi động, đang khởi động lại…")
            run(["waydroid", "session", "stop"], timeout=60)
            time.sleep(2)
            if not self.start_waydroid_and_wait(sock, 70):
                raise PrepError("Android (Waydroid) không khởi động được sau 2 lần thử")
        self.check_cancel(sock)

        # Waydroid keeps one main window whose content follows the foreground app:
        # "app launch" brings the game up, "show-full-ui" brings up the Android home screen.
        self.bring_front(sock, mode)
        # Move it to the virtual screen as soon as it shows up, so it never flashes on the laptop.
        want = self.win_want
        for _ in range(60):
            self.place_waydroid(mon, quiet=True)
            if any(c["class"].lower() == want for c in waydroid_windows()):
                break
            time.sleep(0.25)
        if not waydroid_windows():
            raise PrepError("không mở được cửa sổ Waydroid")
        if not self.place_waydroid(mon):
            raise PrepError("không chuyển được cửa sổ Waydroid sang màn hình ảo")
        self.check_cancel(sock)
        return out

    def bring_front(self, sock, mode):
        """Put the requested Android screen in front, always inside Waydroid's single full-UI
        window (per-app windows leave black stale windows behind and resize the game)."""
        pkg = self.cfg.get("game_package")
        self.win_known = {c["address"] for c in waydroid_windows()}
        self.win_target = None
        self.win_want = "waydroid"
        run(["waydroid", "show-full-ui"], timeout=25)
        if mode == 1:
            if sock:
                send_status(sock, "Đang mở Liên Quân…")
            rc, out = run([sys.executable, WD_LAUNCH, pkg], timeout=30)
            if rc != 0:
                log("wd_launch failed:", out[-300:])
        else:
            for _ in range(20):
                wins = [c for c in waydroid_windows() if c["class"].lower() == "waydroid"]
                if wins:  # Android Home key, so the home screen shows instead of the last app
                    hypr_eval(f"hl.dispatch(hl.dsp.send_shortcut({{ mods = '', key = 'XF86HomePage', window = 'address:{wins[-1]['address']}' }}))")
                    break
                time.sleep(0.25)

    def main_window(self, wins):
        """Waydroid opens one window per Android app. Show the app the user asked for, then follow
        whatever app gets opened afterwards (a new window); fall back to the newest window."""
        if not wins:
            return None
        addrs = [c["address"] for c in wins]
        new = [c for c in wins if c["address"] not in self.win_known]
        self.win_known.update(addrs)
        if self.win_want:
            pref = [c for c in wins if c["class"].lower() == self.win_want]
            if pref:
                self.win_target = pref[-1]["address"]
                self.win_want = None
                return pref[-1]
            return wins[-1]
        if new:
            self.win_target = new[-1]["address"]
        if self.win_target not in addrs:
            self.win_target = addrs[-1]
        return next(c for c in wins if c["address"] == self.win_target)

    def place_waydroid(self, mon, quiet=False):
        """Every Waydroid window on the virtual screen, the main one fullscreen. Returns True if OK."""
        ws = mon["activeWorkspace"]["id"]
        for attempt in range(4):
            wins = waydroid_windows()
            main = self.main_window(wins)
            moved = False
            for c in wins:
                if c["monitor"] != mon["id"]:
                    hypr_eval(f"hl.dispatch(hl.dsp.window.move({{ workspace = '{ws}', follow = false, window = 'address:{c['address']}' }}))")
                    moved = True
            if main and main.get("fullscreen", 0) != 2:
                hypr_eval(f"hl.dispatch(hl.dsp.window.fullscreen({{ mode = 'fullscreen', action = 'set', window = 'address:{main['address']}' }}))")
                moved = True
            if not moved:
                return True
            if not quiet:
                log("placed waydroid windows (attempt", attempt + 1, ")")
            time.sleep(0.4)
        wins = waydroid_windows()
        ok = all(c["monitor"] == mon["id"] for c in wins)
        if not ok and not quiet:
            log("waydroid placement failed:", [(c["monitor"], c.get("fullscreen")) for c in wins])
        return ok

    def keep_waydroid_placed(self, out):
        """While streaming: new Waydroid windows (dialogs, game relaunch) must not land on the laptop."""
        mon = next((m for m in monitors() if m["name"] == out), None)
        if not mon:
            return
        wins = waydroid_windows()
        if not wins:
            # The user pressed Android's Home inside an app window: bring up the full Android UI.
            if time.time() - self.full_ui_at > 8:
                self.full_ui_at = time.time()
                log("no Waydroid window while streaming -> show-full-ui")
                self.win_want = "waydroid"
                spawn_detached(["waydroid", "show-full-ui"], os.path.join(RUN_DIR, "usblink-waydroid.log"))
            return
        main = self.main_window(wins)
        if any(w["monitor"] != mon["id"] for w in wins) or (main and main.get("fullscreen", 0) != 2):
            self.place_waydroid(mon, quiet=True)

    # ----- idle tasks
    def housekeeping(self):
        mins = self.cfg.getint("waydroid_idle_stop_minutes")
        if (mins > 0 and self.we_started_waydroid and self.state != "streaming"
                and time.time() - self.last_activity > mins * 60):
            heads = {m["id"] for m in monitors() if m["name"].startswith("HEADLESS")}
            if not self.waydroid_running():
                self.we_started_waydroid = False
            elif all(c["monitor"] in heads for c in waydroid_windows()):
                log("Waydroid idle for", mins, "min -> stopping it")
                self.stop_waydroid_now()
            else:
                self.we_started_waydroid = False  # user is using Waydroid on the laptop; leave it

    def shutdown(self, *_):
        self.running = False
        if self.host and self.host.poll() is None:
            self.host.terminate()
            try:
                self.host.wait(2)
            except subprocess.TimeoutExpired:
                self.host.kill()
        hypr_eval("hl.config({ input = { touchdevice = { output = '[[Auto]]' } } })")
        try:
            os.unlink(CTL_SOCK)
        except FileNotFoundError:
            pass
        sys.exit(0)


def main():
    if not os.path.exists(HOST_BIN):
        log("missing", HOST_BIN, "- run: usblink install")
        sys.exit(1)
    run(["pkill", "-x", "usblink-host"], timeout=5)
    run(["adb", "start-server"], timeout=20)
    d = Daemon()
    signal.signal(signal.SIGTERM, d.shutdown)
    signal.signal(signal.SIGINT, d.shutdown)
    threading.Thread(target=d.control_server, daemon=True).start()
    log("usblinkd ready; config:", CFG_PATH)
    d.loop()


if __name__ == "__main__":
    main()
