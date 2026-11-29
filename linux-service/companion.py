#!/usr/bin/env python3
"""Focus Wheel v2.1 Linux companion. ESP32-WROOM-32 / FW2 protocol."""

import argparse
import json
import re
import subprocess
import threading
import time
from datetime import datetime, timedelta
from collections import deque
from urllib.parse import quote, unquote, urlparse

import serial

try:
    import websocket  # provided by the websocket-client package
except ImportError:
    websocket = None

BAUD_RATE = 115200
UPDATE_INTERVAL = 0.3          # sensor/UI update cadence
HISTORY_INTERVAL = 1.0         # one graph sample per second
HISTORY_SECONDS = 60
MAX_VOLUME = 100
MAX_MESSAGE = 512
FIELD_SEPARATOR = b"\x1c"
MESSAGE_END = b"\x1d"

# Radio 7 (Moscow) live metadata and non-music muting.
RADIO7_STREAM_HOST = "hls-01-regions.emgsound.ru"
RADIO7_STREAM_PATH = "/13_msk/"
RADIO7_WS_URL = "wss://meta.hostingradio.ru/emg/ws?format=native"
RADIO7_SILENCE_DELAY_SECONDS = 4

# During advertisements, use 20% of the normal volume.
# 100 = no reduction, 20 = very quiet, 0 = silence.
RADIO7_DUCK_LEVEL_PERCENT = 50

RADIO7_WS_STALE_SECONDS = 15
RADIO7_RECONNECT_SECONDS = 5




def command(args, timeout=2.0):
    try:
        result = subprocess.run(args, capture_output=True, text=True, timeout=timeout)
        return result.stdout.strip() if result.returncode == 0 else None
    except (subprocess.TimeoutExpired, FileNotFoundError, OSError):
        return None


def get_volume():
    result = command(["wpctl", "get-volume", "@DEFAULT_AUDIO_SINK@"])
    match = re.search(r"Volume:\s*([0-9.]+)", result or "")
    return max(0, min(100, round(float(match.group(1)) * 100))) if match else None


def set_volume(change, radio7_ducking=None):
    # During ducking, modify the remembered normal volume,
    # not the temporarily reduced system volume.
    if radio7_ducking and radio7_ducking.ducked:
        radio7_ducking.adjust(change)
        return

    current = get_volume()
    if current is None:
        print("[VOLUME] Cannot read PipeWire volume")
        return

    target = max(0, min(MAX_VOLUME, current + change))

    if command([
        "wpctl", "set-volume", "@DEFAULT_AUDIO_SINK@",
        f"{target / 100:.2f}"
    ]) is None:
        print("[VOLUME] PipeWire command failed")
        return

    print(f"[VOLUME] {current}% -> {get_volume()}%")


def get_players():
    result = command(["playerctl", "-l"])
    return result.splitlines() if result else []


def get_player_info():
    players = get_players()
    for wanted in ("Playing", "Paused"):
        for player in players:
            status = command(["playerctl", "--player", player, "status"])
            if status != wanted:
                continue

            artist = command(["playerctl", "--player", player, "metadata", "artist"]) or ""
            title = command(["playerctl", "--player", player, "metadata", "title"]) or ""

            # mpv can expose the playlist/stream filename as xesam:title when
            # the radio stream supplies no ICY StreamTitle metadata. Never
            # present "playlist.m3u8" as though it were the song title.
            if player.split(".", 1)[0] == "mpv" and is_generic_stream_title(title):
                stream_url = command(["playerctl", "--player", player, "metadata", "xesam:url"]) or ""
                host = urlparse(stream_url).hostname if stream_url else None
                title = f"Live stream: {host}" if host else "Live stream"
                artist = ""

            stream_url = command(["playerctl", "--player", player, "metadata", "xesam:url"]) or ""
            return player, wanted.upper(), artist, title, stream_url
    return None, "STOPPED", "", "", ""


def is_generic_stream_title(title):
    """Return true for transport/playlist names, not real track metadata."""
    value = (title or "").strip()
    if not value:
        return True
    path = urlparse(value).path if "://" in value else value
    basename = path.rsplit("/", 1)[-1].lower()
    return basename in {"playlist.m3u8", "playlist.m3u", "stream.m3u8", "stream", "index.m3u8"}


def toggle_playback():
    player, status, _, _, _ = get_player_info()
    if not player:
        print("[MEDIA] No active media player")
        return
    command(["playerctl", "--player", player, "play-pause"])
    print(f"[MEDIA] Play/pause: {player}")





def radio7_log(message):
    """Timestamp Radio 7 diagnostic output in the user's local timezone."""
    stamp = datetime.now().astimezone().isoformat(timespec="seconds")
    print(f"[{stamp}] [RADIO7] {message}", flush=True)

def is_radio7_url(stream_url):
    """Only apply the Radio 7 filter to the known Moscow HLS stream."""
    parsed = urlparse(stream_url or "")
    return (parsed.hostname or "").lower() == RADIO7_STREAM_HOST and RADIO7_STREAM_PATH in (parsed.path or "")


def sink_is_muted():
    result = command(["wpctl", "get-volume", "@DEFAULT_AUDIO_SINK@"])
    if result is None:
        return None
    return "MUTED" in result.upper()


def set_sink_muted(muted):
    result = command(["wpctl", "set-mute", "@DEFAULT_AUDIO_SINK@", "1" if muted else "0"])
    if result is None:
        print(f"[RADIO7] Could not {'mute' if muted else 'unmute'} PipeWire sink")
        return False
    return True


def radio7_track_debug(track):
    """Format schedule fields from a Radio 7 track object for diagnostics."""
    if not isinstance(track, dict):
        return "—"
    artist = str(track.get("artist") or "").strip()
    title = str(track.get("title") or "").strip()
    name = " — ".join(x for x in (artist, title) if x) or "?"
    start_raw = track.get("startTime")
    runtime_ms = track.get("runtime")
    parts = [name]
    if start_raw:
        parts.append(f"start={start_raw}")
        try:
            start_dt = datetime.fromisoformat(str(start_raw).replace("Z", "+00:00"))
            if runtime_ms is not None:
                end_dt = start_dt + timedelta(milliseconds=float(runtime_ms))
                parts.append(f"scheduled-end={end_dt.isoformat(timespec='seconds')}")
        except (ValueError, TypeError, OverflowError):
            pass
    if runtime_ms is not None:
        try:
            seconds = float(runtime_ms) / 1000.0
            mins, secs = divmod(int(seconds), 60)
            parts.append(f"runtime={runtime_ms}ms ({mins}:{secs:02d})")
        except (ValueError, TypeError, OverflowError):
            parts.append(f"runtime={runtime_ms}")
    return " | ".join(parts)


class Radio7Metadata:
    """Reconnectable reader for Radio 7's now-playing WebSocket feed."""
    def __init__(self):
        self.lock = threading.Lock()
        self.current = None
        self.last_payload = 0.0
        self.connected = False
        self.started = False
        self.thread = None
        self.last_frame_wall = None
        self.last_timeout_log = 0.0
        self.generated_time = None
        self.next_track = None

    def start(self):
        if self.started:
            return websocket is not None
        self.started = True
        if websocket is None:
            radio7_log("websocket-client missing; install with: python3 -m pip install websocket-client")
            return False
        self.thread = threading.Thread(target=self._run, name="radio7-metadata", daemon=True)
        self.thread.start()
        return True

    def snapshot(self):
        with self.lock:
            age = time.monotonic() - self.last_payload if self.last_payload else None
            return self.current, age, self.connected

    def _run(self):
        while True:
            ws = None
            try:
                ws = websocket.create_connection(
                    RADIO7_WS_URL,
                    timeout=5,
                    origin="https://radio7.ru",
                    header=[
                        "User-Agent: Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 Chrome/156.0.0.0 Safari/537.36"
                    ],
                    enable_multithread=True,
                )
                ws.settimeout(2)
                ws.send(json.dumps({
                    "subscribe": {"full": ["radio7"]},
                    "fetch": {"full": ["radio7"]}
                }))
                radio7_log("Subscribed to radio7 metadata")
                with self.lock:
                    self.connected = True
                radio7_log("WebSocket connected; waiting for metadata frames")
                while True:
                    try:
                        raw = ws.recv()
                    except websocket.WebSocketTimeoutException:
                        # Report timeouts without flooding the console (socket timeout is 2s).
                        mono = time.monotonic()
                        if mono - self.last_timeout_log >= 10:
                            with self.lock:
                                last_age = mono - self.last_payload if self.last_payload else None
                            age_text = f"last frame {last_age:.1f}s ago" if last_age is not None else "no frame received yet"
                            radio7_log(f"WS TIMEOUT; connection still open; {age_text}")
                            self.last_timeout_log = mono
                        continue
                    if not raw:
                        continue
                    payload = json.loads(raw)
                    radio = payload.get("radio7") if isinstance(payload, dict) else None
                    if not isinstance(radio, dict):
                        continue
                    current = radio.get("current")
                    if not isinstance(current, dict) or not current.get("title"):
                        current = None
                    else:
                        current = {
                            "artist": str(current.get("artist") or "").strip(),
                            "title": str(current.get("title") or "").strip(),
                            "id": current.get("id"),
                            "startTime": current.get("startTime"),
                            "runtime": current.get("runtime"),
                        }
                    next_raw = radio.get("next")
                    if isinstance(next_raw, list) and next_raw:
                        n = next_raw[0] if isinstance(next_raw[0], dict) else {}
                        next_track = radio7_track_debug(n)
                    else:
                        next_track = None
                    generated = radio.get("generatedTime")
                    generated_offset = "unknown"
                    if generated:
                        try:
                            generated_dt = datetime.fromisoformat(str(generated).replace("Z", "+00:00"))
                            generated_offset = f"{(datetime.now().astimezone() - generated_dt.astimezone()).total_seconds():+.0f}s"
                        except (ValueError, TypeError):
                            generated_offset = "unparseable"
                    with self.lock:
                        self.current = current
                        self.next_track = next_track
                        self.generated_time = generated
                        self.last_payload = time.monotonic()
                        self.last_frame_wall = datetime.now().astimezone()
                    current_text = radio7_track_debug(current) if current else "EMPTY"
                    radio7_log(f"WS RX | current={current_text} | next={next_track or '—'} | generated={generated or '—'} | local-generated offset={generated_offset}")
            except Exception as exc:
                with self.lock:
                    self.connected = False
                # Avoid noisy logs for routine timeout/reconnect cycles.
                radio7_log(f"WebSocket error/disconnected: {type(exc).__name__}: {exc}; retrying in {RADIO7_RECONNECT_SECONDS}s")
                time.sleep(RADIO7_RECONNECT_SECONDS)
            finally:
                if ws is not None:
                    try:
                        ws.close()
                    except Exception:
                        pass


class Radio7SilenceController:
    """Temporarily reduce volume during Radio 7 non-music intervals."""

    def __init__(self):
        self.empty_since = None
        self.ducked = False
        self.normal_volume = None
        self._diag_state = None

    def _diag(self, state, detail):
        if state != self._diag_state:
            radio7_log(f"DUCK STATE | {state} | {detail}")
            self._diag_state = state

    def _apply_volume(self, value):
        value = max(0, min(MAX_VOLUME, value))

        result = command([
            "wpctl",
            "set-volume",
            "@DEFAULT_AUDIO_SINK@",
            f"{value / 100:.2f}"
        ])

        if result is None:
            radio7_log("Could not change PipeWire volume")
            return False

        return True

    def _duck(self):
        if self.ducked:
            return

        current = get_volume()

        if current is None:
            radio7_log("Cannot read volume; skipping ducking")
            return

        # Remember the actual normal volume.
        self.normal_volume = current

        reduced = round(
            self.normal_volume * RADIO7_DUCK_LEVEL_PERCENT / 100
        )

        if self._apply_volume(reduced):
            self.ducked = True
            radio7_log(f"Volume ducked: {self.normal_volume}% -> {reduced}%")

    def adjust(self, change):
        """Adjust remembered normal volume while ducking is active."""

        if not self.ducked or self.normal_volume is None:
            return

        self.normal_volume = max(
            0, min(MAX_VOLUME, self.normal_volume + change)
        )

        reduced = round(
            self.normal_volume * RADIO7_DUCK_LEVEL_PERCENT / 100
        )

        self._apply_volume(reduced)

        radio7_log(f"Temporary volume: {reduced}% | remembered normal volume: {self.normal_volume}%")

    def _restore(self):
        if not self.ducked:
            return

        if self._apply_volume(self.normal_volume):
            radio7_log(f"Music restored: volume back to {self.normal_volume}%")

            self.ducked = False
            self.normal_volume = None

    def update(self, active, metadata, now=None):
        now = time.monotonic() if now is None else now
        current, age, connected = metadata

        # Radio 7 is no longer the active playing source.
        if not active:
            self._diag("INACTIVE", "Radio 7 is not the active playing source")
            self._restore()
            self.empty_since = None
            return

        # Never make decisions using stale metadata.
        if not connected or age is None or age > RADIO7_WS_STALE_SECONDS:
            age_text = f"age={age:.1f}s" if age is not None else "age=unknown"
            self._diag("STALE/NO FEED", f"connected={connected}; {age_text}; ducking suppressed")
            self._restore()
            self.empty_since = None
            return

        # Music or track metadata is available.
        if current:
            track = f"{current.get('artist','')} — {current.get('title','')}"
            self._diag("TRACK", f"metadata says music: {track}; age={age:.1f}s")
            self.empty_since = None
            self._restore()
            return

        # No current track: potentially an advertisement or news.
        if self.empty_since is None:
            self.empty_since = now
            self._diag("EMPTY CURRENT", f"fresh feed has no current track; hold {RADIO7_SILENCE_DELAY_SECONDS}s before ducking")

        elapsed = now - self.empty_since
        if not self.ducked and elapsed >= RADIO7_SILENCE_DELAY_SECONDS:
            radio7_log(f"DUCK DECISION | empty-current duration={elapsed:.1f}s exceeds delay; attempting duck")
            self._duck()
        elif not self.ducked:
            self._diag("EMPTY CURRENT", f"waiting {max(0, RADIO7_SILENCE_DELAY_SECONDS - elapsed):.1f}s more before duck")


def cpu_percent(state):
    try:
        with open("/proc/stat", "r", encoding="ascii") as f:
            fields = f.readline().split()
        values = [int(x) for x in fields[1:]]
        # guest/guest_nice are already included in user/nice; count the
        # first eight Linux CPU counters only to avoid double-counting.
        counters = values[:8]
        idle = counters[3] + counters[4]
        total = sum(counters)
        previous = state.get("cpu")
        state["cpu"] = (total, idle)
        if previous is None:
            return 0
        dt, di = total - previous[0], idle - previous[1]
        return max(0, min(100, round(100 * (dt - di) / dt))) if dt > 0 else 0
    except (OSError, ValueError, IndexError):
        return None


def memory_percent():
    values = {}
    try:
        with open("/proc/meminfo", "r", encoding="ascii") as f:
            for line in f:
                key, value = line.split(":", 1)
                if key in ("MemTotal", "MemAvailable"):
                    values[key] = int(value.strip().split()[0])
        total, available = values["MemTotal"], values["MemAvailable"]
        return max(0, min(100, round(100 * (total - available) / total))) if total else None
    except (OSError, ValueError, KeyError, IndexError):
        return None


def cpu_temperature():
    """Use a clearly named package/Tctl sensor; never guess from the first sensor."""
    raw = command(["sensors", "-j"], timeout=2.5)
    if not raw:
        return None
    try:
        data = json.loads(raw)
    except json.JSONDecodeError:
        return None
    preferred = ("tctl", "tdie", "package id 0", "cpu package")
    for chip, entries in data.items():
        if not isinstance(entries, dict):
            continue
        for label in preferred:
            for sensor_name, sensor in entries.items():
                if not isinstance(sensor, dict):
                    continue
                if label in sensor_name.lower():
                    for key, value in sensor.items():
                        if key.endswith("_input") and isinstance(value, (int, float)):
                            return round(value)
    return None


def gpu_metrics():
    raw = command([
        "nvidia-smi",
        "--query-gpu=utilization.gpu,temperature.gpu,memory.used,memory.total",
        "--format=csv,noheader,nounits",
    ], timeout=2.5)
    if not raw:
        return None, None, None, None
    try:
        util, temp, used, total = [int(x.strip()) for x in raw.splitlines()[0].split(",")]
        return max(0, min(100, util)), temp, used, total
    except (ValueError, IndexError):
        return None, None, None, None


def encode_field(key, value):
    return f"{key}={quote(str(value), safe='-_.~')}".encode("ascii")


def build_message(fields):
    parts = [b"FW2"]
    for key, value in fields:
        parts.extend((FIELD_SEPARATOR, encode_field(key, value)))
    parts.append(MESSAGE_END)
    message = b"".join(parts)
    if len(message) > MAX_MESSAGE:
        raise ValueError(f"Outgoing message too large ({len(message)} bytes)")
    return message


def history_hex(history):
    # Exactly two hexadecimal digits per sample (0..100); fixed 60-sample window.
    return "".join(f"{max(0, min(100, int(v))):02X}" for v in history)


def compact_text(value, max_encoded=48):
    """Keep UTF-8/percent-encoded metadata within the fixed serial frame budget."""
    value = str(value or "")
    while value and len(quote(value, safe="-_.~")) > max_encoded:
        value = value[:-1]
    return value


def send_state(ser, volume, media, telemetry, history_cpu, history_gpu):
    fields = [("type", "STATE")]
    player, status, artist, title, stream_url = media
    if volume is not None:
        fields.append(("volume", volume))
    fields.extend([
        ("status", status), ("artist", compact_text(artist)), ("title", compact_text(title)),
        ("cpu", telemetry["cpu"] if telemetry["cpu"] is not None else -1),
        ("cputemp", telemetry["cputemp"] if telemetry["cputemp"] is not None else -1),
        ("gpu", telemetry["gpu"] if telemetry["gpu"] is not None else -1),
        ("gputemp", telemetry["gputemp"] if telemetry["gputemp"] is not None else -1),
        ("memory", telemetry["memory"] if telemetry["memory"] is not None else -1),
        ("gpumem", telemetry["gpumem"] if telemetry["gpumem"] is not None else -1),
        ("gpumemtotal", telemetry["gpumemtotal"] if telemetry["gpumemtotal"] is not None else -1),
        ("cpuhist", history_hex(history_cpu)),
        ("gpuhist", history_hex(history_gpu)),
    ])
    ser.write(build_message(fields))
    return volume, status, artist, title


def decode_message(message):
    try:
        text = message.decode("ascii")
    except UnicodeDecodeError:
        return None
    if not text.startswith("FW2\x1c"):
        return None
    fields = {}
    for field in text[4:].split("\x1c"):
        if "=" in field:
            key, value = field.split("=", 1)
            fields[key] = unquote(value)
    return fields


def handle_message(message, radio7_ducking=None):
    fields = decode_message(message)
    if not fields or fields.get("type") != "COMMAND":
        return
    action = fields.get("action")
    if action == "volume":
        try:
            delta = int(fields.get("delta", ""))
            if delta in (-2, 2):
                set_volume(delta, radio7_ducking)
        except ValueError:
            print("[ERROR] Invalid volume command")
    elif action == "playpause":
        toggle_playback()


def read_serial(ser, buffer, radio7_ducking=None):
    for byte in ser.read(max(1, ser.in_waiting)):
        if byte == MESSAGE_END[0]:
            if not buffer["overflow"] and buffer["data"]:
                handle_message(bytes(buffer["data"]), radio7_ducking)
            buffer["data"].clear()
            buffer["overflow"] = False
        elif byte not in (10, 13) and not buffer["overflow"]:
            if len(buffer["data"]) < MAX_MESSAGE:
                buffer["data"].append(byte)
            else:
                buffer["data"].clear()
                buffer["overflow"] = True


def main():
    parser = argparse.ArgumentParser(description="Focus Wheel v2.1 Linux companion")
    parser.add_argument("--port", required=True)
    args = parser.parse_args()

    print("\n====================================")
    print(" FOCUS WHEEL - LINUX SERVICE V2.1")
    print("====================================")
    print(f"Serial: {args.port} | 115200 baud | FW2 protocol")
    print(f"Telemetry interval: {UPDATE_INTERVAL:.1f}s | Graph window: {HISTORY_SECONDS}s")
    print("Sources: PipeWire, MPRIS, Radio 7 WebSocket, /proc/stat, /proc/meminfo, lm-sensors, nvidia-smi")
    print(f"Radio 7 non-music mute delay: {RADIO7_SILENCE_DELAY_SECONDS}s\n")

    ser = serial.Serial()
    ser.port = args.port
    ser.baudrate = BAUD_RATE
    ser.timeout = 0.03
    ser.write_timeout = 1
    ser.dtr = False
    ser.rts = False
    try:
        ser.open()
        with ser:
            time.sleep(2)
            ser.reset_input_buffer()
            print("[OK] Serial connected; FW2 v2.1 active")
            rx = {"data": bytearray(), "overflow": False}
            state = {}
            history_cpu = deque([0] * HISTORY_SECONDS, maxlen=HISTORY_SECONDS)
            history_gpu = deque([0] * HISTORY_SECONDS, maxlen=HISTORY_SECONDS)
            last_history = 0.0
            last_gpu_poll = 0.0
            last_temp_poll = 0.0
            last_send = 0.0
            last_cpu_poll = 0.0
            last_media_poll = 0.0
            cached_volume = None
            cached_media = (None, "STOPPED", "", "", "")
            radio7 = Radio7Metadata()
            radio7_ducking = Radio7SilenceController()
            telemetry = {"cpu": None, "cputemp": None, "gpu": None, "gputemp": None,
                         "memory": None, "gpumem": None, "gpumemtotal": None}
            while True:
                read_serial(ser, rx, radio7_ducking)
                now = time.monotonic()
                if now - last_cpu_poll >= UPDATE_INTERVAL:
                    telemetry["cpu"] = cpu_percent(state)
                    telemetry["memory"] = memory_percent()
                    cached_volume = get_volume()
                    last_cpu_poll = now
                if now - last_media_poll >= 1.0:
                    cached_media = get_player_info()
                    last_media_poll = now
                player, media_status, artist, title, stream_url = cached_media
                radio7_active = media_status == "PLAYING" and is_radio7_url(stream_url)
                if radio7_active:
                    radio7.start()
                
                    metadata = radio7.snapshot()
                    current, age, connected = metadata
                
                    # Never display generic HLS stream information for Radio 7.
                    cached_media = (player, media_status, "", "", stream_url)
                
                    if connected and age is not None:
                        if current:
                            cached_media = (
                                player,
                                media_status,
                                current["artist"],
                                current["title"],
                                stream_url
                            )
                
                    radio7_ducking.update(True, metadata)
                else:
                    radio7_ducking.update(False, radio7.snapshot())
                # nvidia-smi and sensors are comparatively expensive; poll at 1 Hz,
                # while the main telemetry/serial cadence remains 300 ms.
                if now - last_gpu_poll >= 1.0:
                    gpu, gtemp, used, total = gpu_metrics()
                    telemetry.update(gpu=gpu, gputemp=gtemp, gpumem=used, gpumemtotal=total)
                    last_gpu_poll = now
                if now - last_temp_poll >= 2.0:
                    telemetry["cputemp"] = cpu_temperature()
                    last_temp_poll = now
                if now - last_history >= HISTORY_INTERVAL:
                    if telemetry["cpu"] is not None:
                        history_cpu.append(telemetry["cpu"])
                    if telemetry["gpu"] is not None:
                        history_gpu.append(telemetry["gpu"])
                    last_history = now
                if now - last_send >= UPDATE_INTERVAL:
                    volume, status, artist, title = send_state(
                        ser, cached_volume, cached_media, telemetry, history_cpu, history_gpu
                    )
                    #print(f"[STATUS] {volume if volume is not None else '--'}% | {status} | "
                    #      f"CPU {telemetry['cpu'] if telemetry['cpu'] is not None else '--'}% | "
                    #      f"GPU {telemetry['gpu'] if telemetry['gpu'] is not None else '--'}%")
                    last_send = now
                time.sleep(0.01)
    except serial.SerialException as exc:
        print(f"[SERIAL ERROR] {exc}")
    except KeyboardInterrupt:
        print("\nFocus Wheel stopped.")


if __name__ == "__main__":
    main()
