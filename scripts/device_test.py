#!/usr/bin/env python3
"""
実機をUSBでつないだPCで、書き込みから停止までの短いシナリオを流す。testing.mdの層5。

    ./scripts/device_test.sh /dev/cu.usbmodem101

手順:
  1. PC上でTLS付きのmosquittoを起動する。証明書とパスワードは実行のたびに作り、一時フォルダに置く
  2. 接続先をこのmosquittoにしたテスト用ビルドを書き込む。main.inoのONEALARM_TEST_BUILDを参照
  3. MQTTとシリアルログを見ながらシナリオを流す
     接続 → 片付け → add → 予定時刻の鳴動 → pause中の静止と再開 → stop → 鳴り直さない → 再起動後もNVSに残る → delete
  4. 結果にかかわらず、鳴動を止め、テスト用のアラームを消し、通常のビルドを書き戻す

時刻の早送りはしない。予定時刻は登録の30秒から90秒後で、1回の実行は約4分半かかる。
機器とPCは同じネットワークにつなぐ。必要なもの: mosquitto、openssl、arduino-cli、pyserial。
ログは .build/device-test-logs/<日時>/ に残す。
"""

import argparse
import datetime as dt
import glob
import json
import os
import platform
import queue
import secrets
import shutil
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path
from zoneinfo import ZoneInfo

try:
    import serial
except ImportError:
    sys.exit("pyserialがありません。python3 -m pip install pyserial で入れてください")

ROOT = Path(__file__).resolve().parent.parent
FQBN = "m5stack:esp32:m5stack_sticks3"
MQTT_PORT = 18883
MQTT_USER = "onealarm"
# main.inoのTEST_DEVICE_IDと合わせる
DEVICE_ID = "onealarm-test"
PREFIX = f"eager-alarm/{DEVICE_ID}"
# 機器はJST-9で固定している
JST = ZoneInfo("Asia/Tokyo")
DAY_NAMES = ["Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"]


class TestFailed(Exception):
    pass


def log(msg):
    print(f"[{dt.datetime.now().strftime('%H:%M:%S')}] {msg}", flush=True)


# ---------- 道具を探す ----------
def find_tool(name, extra=()):
    found = shutil.which(name)
    if found:
        return found
    for pattern in extra:
        hits = sorted(glob.glob(os.path.expanduser(pattern)))
        if hits:
            return hits[-1]
    return None


def require_tools():
    tools = {
        "mosquitto": find_tool("mosquitto", ["/opt/homebrew/sbin/mosquitto", "/usr/local/sbin/mosquitto", "/usr/sbin/mosquitto"]),
        "mosquitto_pub": find_tool("mosquitto_pub"),
        "mosquitto_sub": find_tool("mosquitto_sub"),
        "mosquitto_passwd": find_tool("mosquitto_passwd"),
        "openssl": find_tool("openssl"),
        "arduino-cli": os.environ.get("ARDUINO_CLI")
        or find_tool("arduino-cli", ["/Applications/Arduino IDE.app/Contents/Resources/app/lib/backend/resources/arduino-cli"]),
        "esptool": find_tool("esptool", ["~/Library/Arduino15/packages/m5stack/tools/esptool_py/*/esptool", "~/.arduino15/packages/m5stack/tools/esptool_py/*/esptool"]),
    }
    missing = [k for k, v in tools.items() if not v]
    if missing:
        hint = "brew install mosquitto" if platform.system() == "Darwin" else "sudo apt install mosquitto mosquitto-clients"
        sys.exit(f"次の道具がありません: {', '.join(missing)}\nmosquittoは {hint} で入れてください")
    return tools


def lan_address():
    if platform.system() == "Darwin":
        for iface in ("en0", "en1"):
            r = subprocess.run(["ipconfig", "getifaddr", iface], capture_output=True, text=True)
            if r.returncode == 0 and r.stdout.strip():
                return r.stdout.strip()
    else:
        r = subprocess.run(["hostname", "-I"], capture_output=True, text=True)
        if r.stdout.split():
            return r.stdout.split()[0]
    sys.exit("PCのIPアドレスが分かりません。--host で指定してください")


# ---------- mosquitto ----------
class Broker:
    """TLS付きのmosquittoを起動し、機器のトピックを購読する"""

    def __init__(self, tools, host, workdir, logdir):
        self.tools = tools
        self.host = host
        self.password = "p" + secrets.token_hex(12)
        self.cert = workdir / "cert.pem"
        key = workdir / "key.pem"
        pwfile = workdir / "passwd"
        conf = workdir / "mosquitto.conf"

        subprocess.run(
            [tools["openssl"], "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
             "-subj", "/CN=onealarm-test", "-addext", f"subjectAltName=IP:{host}",
             "-keyout", str(key), "-out", str(self.cert)],
            check=True, capture_output=True)
        # mosquittoは他人が読めるパスワードファイルを警告する
        pwfile.touch(mode=0o600)
        subprocess.run([tools["mosquitto_passwd"], "-b", str(pwfile), MQTT_USER, self.password], check=True)
        conf.write_text(
            f"listener {MQTT_PORT} 0.0.0.0\n"
            f"certfile {self.cert}\nkeyfile {key}\n"
            f"allow_anonymous false\npassword_file {pwfile}\n"
            "persistence false\n")
        self.proc = subprocess.Popen([tools["mosquitto"], "-c", str(conf), "-v"],
                                     stdout=open(logdir / "mosquitto.log", "w"), stderr=subprocess.STDOUT)
        time.sleep(1)
        if self.proc.poll() is not None:
            raise TestFailed(f"mosquittoが起動しない。{logdir / 'mosquitto.log'} を見る")

        self.messages = queue.Queue()
        self.mqtt_log = open(logdir / "mqtt.log", "w")
        self.sub = subprocess.Popen(
            [tools["mosquitto_sub"], *self.client_args(), "-t", f"{PREFIX}/#", "-v"],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, bufsize=1)
        threading.Thread(target=self._read_sub, daemon=True).start()
        time.sleep(1)

    def client_args(self):
        return ["-h", self.host, "-p", str(MQTT_PORT), "--cafile", str(self.cert), "--insecure",
                "-u", MQTT_USER, "-P", self.password]

    def _read_sub(self):
        for line in self.sub.stdout:
            line = line.rstrip("\n")
            self.mqtt_log.write(f"{time.time():.3f} {line}\n")
            self.mqtt_log.flush()
            topic, _, payload = line.partition(" ")
            if not topic.startswith(PREFIX + "/") or topic.endswith("/command"):
                continue
            try:
                body = json.loads(payload)
            except json.JSONDecodeError:
                body = payload
            self.messages.put((time.time(), topic[len(PREFIX) + 1:], body))

    def send(self, command):
        payload = json.dumps(command)
        subprocess.run([self.tools["mosquitto_pub"], *self.client_args(), "-t", f"{PREFIX}/command",
                        "-q", "1", "-m", payload], check=True, capture_output=True)

    def drain(self):
        """受信済みの電文を捨てる"""
        while not self.messages.empty():
            self.messages.get_nowait()

    def collect(self, seconds):
        """seconds秒の間に届いた電文を返す"""
        end = time.time() + seconds
        got = []
        while (left := end - time.time()) > 0:
            try:
                got.append(self.messages.get(timeout=left))
            except queue.Empty:
                break
        return got

    def wait_for(self, topic, seconds, pred=lambda body: True):
        end = time.time() + seconds
        while (left := end - time.time()) > 0:
            try:
                t, top, body = self.messages.get(timeout=left)
            except queue.Empty:
                break
            if top == topic and pred(body):
                return t, body
        return None

    def request(self, command, topic, seconds=5):
        """返事のあるコマンドを送り、返事を返す"""
        self.drain()
        self.send(command)
        hit = self.wait_for(topic, seconds)
        if hit is None:
            raise TestFailed(f"{command} に {seconds} 秒以内の返事がない")
        return hit[1]

    def close(self):
        for p in (self.sub, self.proc):
            if p and p.poll() is None:
                p.terminate()
                try:
                    p.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    p.kill()
        self.mqtt_log.close()


# ---------- シリアルログ ----------
class SerialLog:
    """シリアルログをファイルに書きながら保持する。再起動でポートが消えても開き直す"""

    def __init__(self, port, path):
        self.port = port
        self.file = open(path, "a")
        self.lines = []
        self.running = True
        # esptoolが同じポートを使う間はポートを閉じる
        self.suspended = threading.Event()
        self.closed = threading.Event()
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.thread.start()

    def _run(self):
        while self.running:
            if self.suspended.is_set():
                self.closed.set()
                time.sleep(0.2)
                continue
            try:
                s = serial.Serial()
                s.port = self.port
                s.baudrate = 115200
                s.timeout = 0.5
                # 開いたときに機器がリセットされないよう、DTRとRTSを上げない
                s.dtr = False
                s.rts = False
                s.open()
                buf = b""
                while self.running and not self.suspended.is_set():
                    buf += s.read(256)
                    while b"\n" in buf:
                        raw, buf = buf.split(b"\n", 1)
                        line = raw.decode("utf-8", "replace").rstrip("\r")
                        self.lines.append((time.time(), line))
                        self.file.write(f"{dt.datetime.now().strftime('%H:%M:%S.%f')[:-3]} {line}\n")
                        self.file.flush()
                s.close()
            except (serial.SerialException, OSError):
                time.sleep(0.5)

    def suspend(self):
        self.closed.clear()
        self.suspended.set()
        self.closed.wait(timeout=3)

    def resume(self):
        self.suspended.clear()

    def resets(self):
        """機器が自分でリセットしたことや異常終了を示す行。
        書き込みとesptoolの再起動によるリセットはUSB_UART_CHIP_RESETになるため除く"""
        marks = ("Brownout", "Guru Meditation", "abort()", "assert failed", "rst:0x")
        return [line for _, line in self.lines
                if any(m in line for m in marks) and "USB_UART_CHIP_RESET" not in line]

    def has(self, text, since=0.0, wait=3.0):
        """sinceより後にtextを含む行があるか。シリアルはMQTTより遅れて届くことがあるため、wait秒まで待つ"""
        end = time.time() + wait
        while True:
            if any(t >= since and text in line for t, line in self.lines):
                return True
            if time.time() >= end:
                return False
            time.sleep(0.1)

    def stop(self):
        self.running = False
        self.thread.join(timeout=3)
        self.file.close()


# ---------- 書き込み ----------
def flash(tools, port, test_props=None):
    """test_propsを渡すとテスト用ビルド、Noneなら通常のビルドを書き込む"""
    build = ROOT / ".build" / ("device-test" if test_props else "device-prod")
    cmd = [tools["arduino-cli"], "compile", "--upload", "-p", port, "--fqbn", FQBN, "--build-path", str(build)]
    if test_props:
        cmd += ["--build-property", f"compiler.cpp.extra_flags={test_props}"]
    cmd.append(str(ROOT / "main"))
    for attempt in (1, 2):
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode == 0:
            return
        print(r.stdout[-2000:], r.stderr[-2000:], sep="\n")
        if attempt == 1 and sys.stdin.isatty():
            input("書き込みに失敗した。本体側面のリセットボタンを約2秒長押しし、緑のLEDが点滅したらEnterを押す: ")
    raise TestFailed("書き込みに失敗した")


def reboot(tools, port):
    subprocess.run([tools["esptool"], "--chip", "esp32s3", "-p", port, "--after", "hard_reset", "read_mac"],
                   check=True, capture_output=True)


# ---------- シナリオ ----------
class Scenario:
    def __init__(self, broker, serial_log, tools, port):
        self.b = broker
        self.s = serial_log
        self.tools = tools
        self.port = port
        self.alarm_id = None

    def check(self, cond, msg):
        if not cond:
            raise TestFailed(msg)
        log(f"  ok: {msg}")

    def wait_online(self, seconds=150):
        log(f"機器がmosquittoにつながるのを待つ。最大{seconds}秒")
        end = time.time() + seconds
        while time.time() < end:
            self.b.drain()
            self.b.send({"type": "status"})
            if self.b.wait_for("status", 3, lambda body: body == {"online": True}):
                log("  ok: statusに返事がある")
                return
        hint = "シリアルログに [mqtt] connect failed があれば、PCのファイアウォールが18883番を塞いでいないか確かめる"
        raise TestFailed(f"{seconds}秒たっても機器がつながらない。{hint}")

    def ringing(self):
        return self.b.request({"type": "ringing_status"}, "ringing_status")

    def run(self):
        self.wait_online()

        log("片付け: テスト用の保存先に残ったアラームを消す")
        for a in self.b.request({"type": "list"}, "alarms"):
            self.b.send({"type": "delete", "id": a["id"]})
        self.check(self.b.request({"type": "list"}, "alarms") == [], "アラームが0件になった")
        self.b.send({"type": "stop"})
        self.check(self.ringing()["is_ringing"] is False, "鳴動していない")

        # 予定時刻は30秒以上先の、分の区切り。登録は接続の確認後で、時刻の同期は済んでいる
        now = dt.datetime.now(JST)
        due = (now + dt.timedelta(seconds=30)).replace(second=0, microsecond=0) + dt.timedelta(minutes=1)
        hhmm = due.strftime("%H:%M")
        day = DAY_NAMES[due.weekday()]
        log(f"add: {day} {hhmm} に鳴るアラームを登録する")
        self.b.drain()
        self.b.send({"type": "add", "time": hhmm, "days_of_week": [day], "is_enabled": True,
                     "stop_method_id": None, "is_nfc_enabled": False})
        self.check(self.b.collect(2) == [], "addに返事がない")
        alarms = self.b.request({"type": "list"}, "alarms")
        self.check(len(alarms) == 1 and alarms[0]["time"] == hhmm and alarms[0]["days_of_week"] == [day],
                   f"一覧に {day} {hhmm} の1件がある")
        self.alarm_id = alarms[0]["id"]

        log(f"予定時刻 {hhmm} まで待つ。約{int((due - now).total_seconds())}秒")
        due_ts = due.timestamp()
        started = None
        while time.time() < due_ts + 30:
            body = self.ringing()
            if body["is_ringing"]:
                started = time.time()
                break
            time.sleep(2)
        self.check(started is not None, "予定時刻から30秒以内に鳴動した")
        self.check(started >= due_ts - 2, f"予定時刻より前に鳴っていない。ずれ {started - due_ts:+.1f}秒")
        self.check(body["ringing_ids"] == [self.alarm_id], "鳴動中のIDが登録したアラーム")
        self.check(self.s.has("[ring]", due_ts - 60), "シリアルログに [ring] がある")
        self.check(self.b.wait_for("ringing_status", 3, lambda x: x["is_ringing"]) is not None,
                   "鳴動中は機器が自分から鳴動状態を送る")

        log("pause: 5秒の一時停止")
        self.b.send({"type": "pause", "duration_ms": 5000})
        sent = time.time()
        time.sleep(0.5)
        self.b.drain()
        self.check(self.b.collect(3) == [], "一時停止中は返事も鳴動状態の送信もない")
        resumed = self.b.wait_for("ringing_status", 6, lambda x: x["is_ringing"])
        self.check(resumed is not None, "一時停止の期限が来ると鳴動状態の送信が再開する")
        self.check(resumed[0] - sent >= 4.5, f"再開は5秒後。実際は {resumed[0] - sent:.1f}秒後")

        log("stop: 鳴動を止める")
        stop_at = time.time()
        self.b.send({"type": "stop"})
        time.sleep(1)
        self.check(self.ringing()["is_ringing"] is False, "stopで鳴動が止まった")
        self.check(self.s.has("[cmd] stopped", stop_at), "シリアルログに [cmd] stopped がある")
        self.b.drain()
        later = [m for m in self.b.collect(15) if m[1] == "ringing_status" and m[2].get("is_ringing")]
        self.check(later == [], "止めてから15秒、鳴り直さない")

        log("再起動: NVSに保存したアラームが残ることを確かめる")
        self.s.suspend()
        reboot(self.tools, self.port)
        self.s.resume()
        self.wait_online()
        alarms = self.b.request({"type": "list"}, "alarms")
        self.check([a["id"] for a in alarms] == [self.alarm_id], "再起動後も登録したアラームが残っている")
        self.check(self.ringing()["is_ringing"] is False, "止めたアラームは再起動後に鳴らない")

        log("delete: 登録したアラームを消す")
        self.b.send({"type": "delete", "id": self.alarm_id})
        self.check(self.b.request({"type": "list"}, "alarms") == [], "アラームが0件に戻った")
        self.alarm_id = None

    def cleanup(self):
        """途中で失敗しても、鳴動を止めてテスト用のアラームを消す"""
        try:
            self.b.send({"type": "stop"})
            if self.alarm_id:
                self.b.send({"type": "delete", "id": self.alarm_id})
        except Exception as e:  # noqa: BLE001
            log(f"片付けのコマンドを送れなかった: {e}")


def main():
    ap = argparse.ArgumentParser(description="実機で書き込みから停止までを確かめる。testing.mdの層5")
    ap.add_argument("port", help="機器のシリアルポート。例: /dev/cu.usbmodem101")
    ap.add_argument("--host", help="機器から見たこのPCのIPアドレス。省略すると自動で調べる")
    ap.add_argument("--keep-test-firmware", action="store_true", help="終了後に通常のビルドを書き戻さない")
    args = ap.parse_args()

    tools = require_tools()
    host = args.host or lan_address()
    # ビルドの作業フォルダはarduino-cliが消すことがあるため、ログは別のフォルダに置く
    logdir = ROOT / ".build" / "device-test-logs" / dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    logdir.mkdir(parents=True, exist_ok=True)
    workdir = Path(tempfile.mkdtemp(prefix="onealarm-device-test-"))
    log(f"接続先 {host}:{MQTT_PORT}、ログ {logdir}")

    broker = serial_log = scenario = None
    flashed = False
    ok = False
    try:
        broker = Broker(tools, host, workdir, logdir)
        # mosquittoのパスワードは実行ごとに作るため、毎回書き込む
        log("テスト用ビルドを書き込む。1から2分かかる")
        props = (f"-DONEALARM_TEST_BUILD -DTEST_MQTT_HOST={host} -DTEST_MQTT_PORT={MQTT_PORT} "
                 f"-DTEST_MQTT_USER={MQTT_USER} -DTEST_MQTT_PASS={broker.password}")
        flashed = True
        flash(tools, args.port, props)
        serial_log = SerialLog(args.port, logdir / "serial.log")
        scenario = Scenario(broker, serial_log, tools, args.port)
        scenario.run()
        ok = True
    except TestFailed as e:
        log(f"失敗: {e}")
    except KeyboardInterrupt:
        log("中断した")
    except Exception as e:  # noqa: BLE001
        log(f"想定外のエラー: {e!r}")
    finally:
        # 想定外のリセットは成否にかかわらず表示する。
        # シナリオの開始前に起きたリセットは結果に影響しないため、失敗にはしない
        if serial_log and serial_log.resets():
            log("注意: 機器が想定外にリセットした。シリアルログの該当行:")
            for line in serial_log.resets():
                log(f"    {line}")
        if scenario:
            scenario.cleanup()
        if serial_log:
            serial_log.stop()
        if broker:
            broker.close()
        shutil.rmtree(workdir, ignore_errors=True)
        if flashed and not args.keep_test_firmware:
            log("通常のビルドを書き戻す")
            try:
                flash(tools, args.port)
            except TestFailed as e:
                log(f"書き戻しに失敗した: {e}。Arduino IDEかarduino-cliで通常のビルドを書き込む")
                ok = False

    log("成功" if ok else f"失敗。ログは {logdir}")
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
