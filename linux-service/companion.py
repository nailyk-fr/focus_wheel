#!/usr/bin/env python3
"""Focus Wheel v2.3.2 Linux companion. ESP32-WROOM-32 / FW2 protocol.

FW2 framing and STATE/COMMAND fields remain compatible. New STATE fields
(normalvolume, secondaryvol, manualduck) and the "duck" command are additive.

Printable metadata is sent as UTF-8. Only percent signs and control bytes are
percent-escaped, so the existing ESP32 decodeValue() remains compatible.
Outgoing STATE frames are kept within the ESP32's 768-byte receive limit by
trimming artist/title metadata at UTF-8 character boundaries when necessary.
"""

import argparse
import json
import math
import re
import subprocess
import threading
import time
from datetime import datetime, timedelta, timezone
from zoneinfo import ZoneInfo
from collections import deque
from urllib.parse import unquote, urlparse

import serial

try:
    import websocket  # provided by the websocket-client package
except ImportError:
    websocket = None

BAUD_RATE = 115200
UPDATE_INTERVAL = 0.3
HISTORY_INTERVAL = 1.0
HISTORY_SECONDS = 60
MAX_VOLUME = 100
# The ESP32 firmware declares MAX_MESSAGE=768. This limit includes the FW2
# prefix and final MESSAGE_END byte, leaving at most 767 buffered payload bytes.
MAX_MESSAGE = 768
FIELD_SEPARATOR = b"\x1c"
MESSAGE_END = b"\x1d"
SERIAL_RECONNECT_SECONDS = 3.0

# Radio 7 (Moscow) live metadata and non-music muting.
RADIO7_STREAM_HOST = "hls-01-regions.emgsound.ru"
RADIO7_STREAM_PATH = "/13_msk/"
RADIO7_WS_URL = "wss://meta.hostingradio.ru/emg/ws?format=native"
RADIO7_SILENCE_DELAY_SECONDS = 4
RADIO7_DUCK_LEVEL_PERCENT = 50
# Smooth duck transitions. These are fade durations, not pre-duck delays.
DUCK_FADE_DOWN_SECONDS = 1.0
DUCK_FADE_UP_SECONDS = 1.6
DUCK_FADE_UPDATE_SECONDS = 0.05
RADIO7_WS_STALE_SECONDS = 15
RADIO7_RECONNECT_SECONDS = 5

# Schedule/audio offset is an initial estimate from listening observations,
# not a verified station constant. Tune with --radio7-offset.
RADIO7_AUDIO_OFFSET_SECONDS = 78.0
RADIO7_DUCK_LEAD_SECONDS = 5.0
RADIO7_MAX_DUCK_SECONDS = 120.0

# The second display bar shows the first non-default output device that has
# at least one uncorked (actively playing) PulseAudio/PipeWire playback stream.
SECONDARY_DEVICE_POLL_INTERVAL = 1.0

DEBUG_FLAGS = set()


def debug_enabled(category):
    return "all" in DEBUG_FLAGS or category in DEBUG_FLAGS


def debug_log(category, message):
    if debug_enabled(category):
        stamp = datetime.now().astimezone().isoformat(timespec="seconds")
        print(f"[{stamp}] [DEBUG:{category.upper()}] {message}", flush=True)


def radio7_debug(message):
    debug_log("radio7", message)


def command(args, timeout=2.0):
    try:
        result = subprocess.run(args, capture_output=True, text=True, timeout=timeout)
        return result.stdout.strip() if result.returncode == 0 else None
    except (subprocess.TimeoutExpired, FileNotFoundError, OSError):
        return None


def volume_from_wpctl(target):
    result = command(["wpctl", "get-volume", str(target)])
    match = re.search(r"Volume:\s*([0-9.]+)", result or "")
    if not match:
        return None
    return max(0, min(100, round(float(match.group(1)) * 100)))


def get_volume():
    return volume_from_wpctl("@DEFAULT_AUDIO_SINK@")


def set_volume(change, radio7_ducking=None):
    # During ducking, adjust the remembered normal volume, not the temporarily
    # reduced PipeWire volume.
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
    debug_log("audio", f"Manual volume change delta={change:+d}")


def get_players():
    result = command(["playerctl", "-l"])
    return result.splitlines() if result else []


def is_generic_stream_title(title):
    """Return true for transport/playlist names, not real track metadata."""
    value = (title or "").strip()
    if not value:
        return True
    path = urlparse(value).path if "://" in value else value
    basename = path.rsplit("/", 1)[-1].lower()
    return basename in {"playlist.m3u8", "playlist.m3u", "stream.m3u8", "stream", "index.m3u8"}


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
            # the radio stream supplies no ICY StreamTitle metadata.
            if player.split(".", 1)[0] == "mpv" and is_generic_stream_title(title):
                stream_url = command(["playerctl", "--player", player, "metadata", "xesam:url"]) or ""
                host = urlparse(stream_url).hostname if stream_url else None
                title = f"Live stream: {host}" if host else "Live stream"
                artist = ""

            stream_url = command(["playerctl", "--player", player, "metadata", "xesam:url"]) or ""
            return player, wanted.upper(), artist, title, stream_url
    return None, "STOPPED", "", "", ""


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
    if debug_enabled("radio7"):
        print(f"[{stamp}] [RADIO7] {message}", flush=True)


def is_radio7_url(stream_url):
    """Only apply the Radio 7 filter to the known Moscow HLS stream."""
    parsed = urlparse(stream_url or "")
    return (parsed.hostname or "").lower() == RADIO7_STREAM_HOST and RADIO7_STREAM_PATH in (parsed.path or "")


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
            return self.current, self.next_track, age, self.connected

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
                        next_obj = {
                            "artist": str(n.get("artist") or "").strip(),
                            "title": str(n.get("title") or "").strip(),
                            "startTime": n.get("startTime"),
                            "runtime": n.get("runtime"),
                        }
                        next_track = radio7_track_debug(n)
                    else:
                        next_track = None
                        next_obj = None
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
                        self.next_track = next_obj
                        self.generated_time = generated
                        self.last_payload = time.monotonic()
                        self.last_frame_wall = datetime.now().astimezone()
                    current_text = radio7_track_debug(current) if current else "EMPTY"
                    radio7_log(f"WS RX | current={current_text} | next={next_track or '—'} | generated={generated or '—'} | local-generated offset={generated_offset}")
            except Exception as exc:
                with self.lock:
                    self.connected = False
                radio7_log(f"WebSocket error/disconnected: {type(exc).__name__}: {exc}; retrying in {RADIO7_RECONNECT_SECONDS}s")
                time.sleep(RADIO7_RECONNECT_SECONDS)
            finally:
                if ws is not None:
                    try:
                        ws.close()
                    except Exception:
                        pass


class Radio7SilenceController:
    """Radio 7 schedule ducking plus a persistent manual duck override.

    Volume changes are interpolated by the main loop, rather than jumping
    directly to the ducked/restored level. normal_volume remains populated
    for the entire fade-down and fade-up, allowing the ESP32 LED ring to show
    the user's intended level instead of following the temporary duck level.

    With enabled=False the schedule is still evaluated and logged, but no
    PipeWire volume changes are made. This is the intended diagnostic dry-run.
    """

    def __init__(self, audio_offset=RADIO7_AUDIO_OFFSET_SECONDS,
                 duck_lead=RADIO7_DUCK_LEAD_SECONDS, enabled=True,
                 fade_down=DUCK_FADE_DOWN_SECONDS,
                 fade_up=DUCK_FADE_UP_SECONDS):
        self.enabled = enabled
        self.ducked = False
        self.normal_volume = None
        self.manual_override = False
        self._diag_state = None
        self._dry_run_state = None
        self.audio_offset = audio_offset
        self.duck_lead = duck_lead
        self.fade_down = max(0.0, float(fade_down))
        self.fade_up = max(0.0, float(fade_up))
        self.current_volume = None
        self.transition_from = None
        self.transition_to = None
        self.transition_started = 0.0
        self.transition_duration = 0.0
        self.transition_last_write = 0.0
        self.transition_active = False
        self.transition_target = None
        self.transition_restoring = False
        self.auto_duck_until = None
        self.last_prediction = None
        self.stale_since = None
        self.last_wait_log = 0.0
        self.last_countdown_second = None
        self.pending_start = None
        self.pending_track = None
        self.pending_prediction = None
        self.completed_start = None

    def _diag(self, state, detail):
        if state != self._diag_state:
            radio7_debug(f"DUCK STATE | {state} | {detail}")
            self._diag_state = state

    def _apply_volume(self, value):
        value = max(0.0, min(float(MAX_VOLUME), float(value)))
        result = command([
            "wpctl", "set-volume", "@DEFAULT_AUDIO_SINK@",
            f"{value / 100.0:.3f}"
        ])
        if result is None:
            print("[RADIO7] Could not change PipeWire volume")
            return False
        return True

    @staticmethod
    def _ease_in_out(progress):
        """Smoothstep interpolation (zero velocity at both ends)."""
        progress = max(0.0, min(1.0, progress))
        return progress * progress * (3.0 - 2.0 * progress)

    def _estimated_current_volume(self, now=None):
        if not self.transition_active:
            return self.current_volume
        now = time.monotonic() if now is None else now
        if self.transition_duration <= 0:
            return self.transition_to
        progress = (now - self.transition_started) / self.transition_duration
        eased = self._ease_in_out(progress)
        return self.transition_from + (self.transition_to - self.transition_from) * eased

    def _finish_restore(self, reason):
        restored_to = self.normal_volume
        self.transition_active = False
        self.transition_restoring = False
        self.transition_target = None
        self.ducked = False
        self.normal_volume = None
        if restored_to is not None:
            self.current_volume = float(restored_to)
            print(f"[RADIO7] Music restored: volume back to {restored_to}% ({reason})")

    def _start_transition(self, target, duration, restoring=False):
        target = max(0.0, min(float(MAX_VOLUME), float(target)))
        now = time.monotonic()
        current = self._estimated_current_volume(now)
        if current is None:
            current = get_volume()
        if current is None:
            print("[RADIO7] Cannot determine current volume; transition not started")
            return False

        current = max(0.0, min(float(MAX_VOLUME), float(current)))
        self.current_volume = current
        self.transition_target = target
        self.transition_restoring = restoring

        if abs(target - current) < 0.05:
            self.current_volume = target
            self.transition_from = target
            self.transition_to = target
            self.transition_active = False
            if restoring and not self._duck_requested():
                self._finish_restore("volume already at target")
            return True

        self.transition_from = current
        self.transition_to = target
        self.transition_started = now
        self.transition_duration = max(0.0, float(duration))
        self.transition_last_write = now
        self.transition_active = True
        direction = "up" if restoring else "down"
        radio7_debug(
            f"FADE | {direction} | {current:.1f}% -> {target:.1f}% "
            f"over {self.transition_duration:.2f}s"
        )

        if self.transition_duration == 0:
            self._service_transition(force=True)
        return True

    def _service_transition(self, force=False):
        if not self.transition_active:
            return

        now = time.monotonic()
        if (not force and now - self.transition_last_write < DUCK_FADE_UPDATE_SECONDS
                and now - self.transition_started < self.transition_duration):
            return

        if self.transition_duration <= 0:
            progress = 1.0
        else:
            progress = min(1.0, (now - self.transition_started) / self.transition_duration)
        eased = self._ease_in_out(progress)
        value = self.transition_from + (self.transition_to - self.transition_from) * eased

        if not self._apply_volume(value):
            self.transition_last_write = now
            return

        self.current_volume = value
        self.transition_last_write = now

        if progress >= 1.0:
            self.current_volume = self.transition_to
            self.transition_active = False
            if self.transition_restoring and not self._duck_requested():
                self._finish_restore("fade-up complete")

    def _begin_duck(self, reason):
        current = get_volume()
        if current is None:
            print("[RADIO7] Cannot read volume; skipping ducking")
            return

        self.current_volume = float(current)
        self.normal_volume = int(round(current))
        self.ducked = True
        reduced = self.normal_volume * RADIO7_DUCK_LEVEL_PERCENT / 100.0
        print(
            f"[RADIO7] Duck fade: {self.normal_volume}% -> "
            f"{reduced:.1f}% over {self.fade_down:.2f}s ({reason})"
        )
        self._start_transition(reduced, self.fade_down, restoring=False)

    def adjust(self, change):
        """Adjust the remembered normal volume while ducking/fading."""
        if not self.ducked or self.normal_volume is None:
            return

        self.normal_volume = max(0, min(MAX_VOLUME, self.normal_volume + change))
        requested = self._duck_requested()
        if requested:
            target = self.normal_volume * RADIO7_DUCK_LEVEL_PERCENT / 100.0
            self._start_transition(target, self.fade_down, restoring=False)
        else:
            self._start_transition(self.normal_volume, self.fade_up, restoring=True)

        shown = self.normal_volume * RADIO7_DUCK_LEVEL_PERCENT / 100.0 if requested else self.normal_volume
        print(f"[RADIO7] Volume target: {shown:.1f}% | remembered normal volume: {self.normal_volume}%")

    def _begin_restore(self, reason):
        if not self.ducked or self.normal_volume is None:
            return
        target = float(self.normal_volume)
        if (self.transition_active
                and self.transition_target is not None
                and abs(self.transition_target - target) < 0.05
                and self.transition_restoring):
            return
        current = self._estimated_current_volume()
        if current is None:
            current = get_volume()
        if current is None:
            print("[RADIO7] Cannot read current volume; cannot restore yet")
            return
        print(f"[RADIO7] Restore fade: {current:.1f}% -> {target:.1f}% over {self.fade_up:.2f}s ({reason})")
        self._start_transition(target, self.fade_up, restoring=True)

    def _duck_requested(self, now=None):
        now = now or datetime.now(timezone.utc)
        auto_active = self.auto_duck_until is not None and now < self.auto_duck_until
        return self.manual_override or auto_active

    def _sync_duck(self, reason="state update", now=None):
        requested = self._duck_requested(now)

        if not self.enabled:
            if self.ducked:
                self._begin_restore("ducking disabled / dry-run")
            state = "WOULD DUCK" if requested else "WOULD RESTORE / NORMAL"
            if state != self._dry_run_state:
                radio7_log(
                    f"DRY RUN | {state} | manual={self.manual_override} "
                    f"| auto_until={self.auto_duck_until.isoformat(timespec='seconds') if self.auto_duck_until else '—'}"
                )
                self._dry_run_state = state
            self._service_transition()
            return

        self._dry_run_state = None
        if requested:
            if not self.ducked:
                self._begin_duck("manual override" if self.manual_override else reason)
            elif self.normal_volume is not None:
                target = self.normal_volume * RADIO7_DUCK_LEVEL_PERCENT / 100.0
                if (self.transition_target is None
                        or abs(self.transition_target - target) >= 0.05
                        or self.transition_restoring):
                    self._start_transition(target, self.fade_down, restoring=False)
        elif self.ducked:
            self._begin_restore(reason)

        self._service_transition()

    def toggle_manual(self):
        self.manual_override = not self.manual_override
        state = "ON" if self.manual_override else "OFF"
        print(f"[RADIO7] Manual duck override: {state}")
        radio7_debug(f"MANUAL DUCK | {state}")
        self._sync_duck("manual override changed")

    @staticmethod
    def _parse_start(track):
        if not isinstance(track, dict) or not track.get("startTime"):
            return None
        try:
            raw = str(track["startTime"]).replace("Z", "+00:00")
            dt = datetime.fromisoformat(raw)
            if dt.tzinfo is None:
                dt = dt.replace(tzinfo=ZoneInfo("Europe/Moscow"))
            return dt.astimezone(timezone.utc)
        except (ValueError, TypeError, OverflowError):
            return None

    def _clear_pending(self):
        self.pending_start = None
        self.pending_track = None
        self.pending_prediction = None

    def update(self, active, metadata, now=None):
        current, next_track, age, connected = metadata
        wall_now = now or datetime.now(timezone.utc)

        if not active:
            self._diag("INACTIVE", "Radio 7 is not active")
            self.auto_duck_until = None
            self._clear_pending()
            self.stale_since = None
            self._sync_duck("Radio 7 inactive", wall_now)
            return

        fresh = connected and age is not None and age <= RADIO7_WS_STALE_SECONDS
        if not fresh:
            self._diag("STALE/NO FEED", f"connected={connected}; age={age if age is not None else 'unknown'}; retaining schedule while feed is stale")
            if self.auto_duck_until is not None:
                self.stale_since = self.stale_since or time.monotonic()
                if time.monotonic() - self.stale_since >= RADIO7_MAX_DUCK_SECONDS:
                    self.auto_duck_until = None
                    self._clear_pending()
                    radio7_log("Automatic duck schedule cleared by stale-feed safety timeout")
            self._sync_duck("stale-feed safety timeout", wall_now)
            return

        self.stale_since = None

        if self.auto_duck_until is not None and wall_now >= self.auto_duck_until:
            finished = self.pending_start
            self.auto_duck_until = None
            self.completed_start = finished
            self._clear_pending()
            self._diag("TRACK WINDOW ENDED", f"restore at {wall_now.isoformat(timespec='seconds')}")
            self._sync_duck("estimated audible track start", wall_now)
            return

        if current:
            track = f"{current.get('artist', '')} — {current.get('title', '')}"
            self._diag("TRACK", f"metadata track={track}; duck state={'active' if self.ducked else 'off'}; manual={self.manual_override}")
            if self.pending_start is None:
                self._sync_duck("track metadata update", wall_now)
                return
        else:
            start = self._parse_start(next_track)
            if start is not None and start != self.completed_start:
                if start != self.pending_start:
                    estimated_audio = start + timedelta(seconds=self.audio_offset)
                    duck_at = estimated_audio - timedelta(seconds=self.duck_lead)
                    restore_at = estimated_audio + timedelta(seconds=5)
                    prediction = (
                        start.isoformat(timespec="seconds"),
                        duck_at.isoformat(timespec="seconds"),
                        restore_at.isoformat(timespec="seconds"),
                    )
                    self.pending_start = start
                    self.pending_track = next_track
                    self.pending_prediction = (duck_at, restore_at, prediction)
                    self.last_wait_log = 0.0
                    self.last_countdown_second = None

        if self.pending_prediction is None:
            self._diag("EMPTY/NO SCHEDULE", "no armed next-track schedule available")
            self._sync_duck("no automatic schedule", wall_now)
            return

        duck_at, restore_at, prediction = self.pending_prediction
        track_info = self.pending_track or next_track or {}
        if prediction != self.last_prediction:
            radio7_debug(
                f"SCHEDULE | next={track_info.get('artist', '')} — {track_info.get('title', '')} "
                f"| scheduled={prediction[0]} | predicted-duck={prediction[1]} "
                f"| predicted-restore={prediction[2]} | offset={self.audio_offset:.1f}s "
                f"lead={self.duck_lead:.1f}s | mode={'LIVE' if self.enabled else 'DRY RUN'}"
            )
            self.last_prediction = prediction

        if self.auto_duck_until is None and wall_now >= duck_at:
            self.auto_duck_until = restore_at
            scheduled = self.pending_start.isoformat(timespec="seconds") if self.pending_start else "unknown"
            audible = (self.pending_start + timedelta(seconds=self.audio_offset)).isoformat(timespec="seconds") if self.pending_start else "unknown"
            radio7_log(f"Schedule trigger: estimated jingle/transition window; scheduled={scheduled} predicted audio={audible}")
            self._sync_duck("scheduled transition", wall_now)
        elif self.auto_duck_until is None:
            remaining = max(0, int((duck_at - wall_now).total_seconds()))
            mono = time.monotonic()
            if remaining <= 5:
                if remaining != self.last_countdown_second:
                    radio7_debug(f"WAIT | predicted duck in {remaining}s")
                    self.last_countdown_second = remaining
            elif mono - self.last_wait_log >= 10:
                radio7_debug(f"WAIT | predicted duck in {remaining}s")
                self.last_wait_log = mono
                self.last_countdown_second = None

        self._sync_duck("scheduled transition", wall_now)

    def shutdown(self):
        self.manual_override = False
        self.auto_duck_until = None
        if not self.ducked or self.normal_volume is None:
            return

        self._begin_restore("companion shutdown")
        deadline = time.monotonic() + self.fade_up + 2.0
        while self.ducked and time.monotonic() < deadline:
            self._service_transition()
            time.sleep(min(DUCK_FADE_UPDATE_SECONDS, 0.02))

        if self.ducked and self.normal_volume is not None:
            target = self.normal_volume
            if self._apply_volume(target):
                self.current_volume = float(target)
                self._finish_restore("shutdown safety restore")


def cpu_percent(state):
    try:
        with open("/proc/stat", "r", encoding="ascii") as f:
            fields = f.readline().split()
        values = [int(x) for x in fields[1:]]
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


def pactl_default_sink_name():
    """Return the default sink's PulseAudio-compatible name."""
    name = command(["pactl", "get-default-sink"])
    if name:
        return name.strip()

    # Compatibility fallback for pactl versions without get-default-sink.
    info = command(["pactl", "info"])
    match = re.search(r"^Default Sink:\s*(\S+)\s*$", info or "", re.MULTILINE)
    return match.group(1) if match else None


def pactl_sink_table():
    """Return {sink_index: sink_name} from pactl's machine-readable listing."""
    raw = command(["pactl", "list", "short", "sinks"])
    if not raw:
        return None

    sinks = {}
    for line in raw.splitlines():
        fields = line.split()
        if len(fields) >= 2 and fields[0].isdigit():
            sinks[int(fields[0])] = fields[1]
    return sinks


def pactl_active_sink_inputs():
    """Return {sink_index: set(application_names)} for actively playing streams.

    In pactl's sink-input listing, ``Sink:`` is the actual destination sink
    index. ``Corked: no`` excludes paused streams, which may otherwise remain
    present in PipeWire's graph in the RUNNING state.
    """
    raw = command(["pactl", "list", "sink-inputs"], timeout=2.5)
    if raw is None:
        return None

    active = {}
    blocks = re.split(r"(?m)(?=^Sink Input #\d+\s*$)", raw)
    for block in blocks:
        if not re.search(r"(?m)^Sink Input #\d+\s*$", block):
            continue

        sink_match = re.search(r"(?m)^\s*Sink:\s*(\d+)\s*$", block)
        corked_match = re.search(r"(?m)^\s*Corked:\s*(yes|no)\s*$", block, re.IGNORECASE)
        if not sink_match or not corked_match or corked_match.group(1).lower() != "no":
            continue

        properties = block.split("Properties:", 1)[1] if "Properties:" in block else block
        app_match = re.search(
            r'(?m)^\s*application\.name\s*=\s*"([^"\n]*)"', properties
        )
        node_match = re.search(
            r'(?m)^\s*node\.name\s*=\s*"([^"\n]*)"', properties
        )
        media_match = re.search(
            r'(?m)^\s*media\.name\s*=\s*"([^"\n]*)"', properties
        )
        app_name = (
            (app_match.group(1) if app_match else None)
            or (node_match.group(1) if node_match else None)
            or (media_match.group(1) if media_match else None)
            or "unknown application"
        )
        sink_id = int(sink_match.group(1))
        active.setdefault(sink_id, set()).add(app_name)

    return active


def pactl_sink_volume(sink_name):
    """Read a sink's master volume via pactl and average its channel levels."""
    result = command(["pactl", "get-sink-volume", str(sink_name)])
    if not result:
        return None

    # Typical output: front-left: 65536 / 100% / 0.00 dB, ...
    values = re.findall(r"/\s*([0-9]+(?:\.[0-9]+)?)%", result)
    if not values:
        return None

    try:
        levels = [float(value) for value in values]
    except ValueError:
        return None
    return max(0, min(100, round(sum(levels) / len(levels))))


def get_secondary_device_volume():
    """Return the volume of a non-default sink with active playback.

    The stream's actual destination is taken from ``pactl list sink-inputs``
    (the ``Sink:`` field), not PipeWire's ``node.driver-id``. The latter is a
    graph scheduling/driver relationship and is not a reliable routing target.
    Paused/corked streams are ignored. If multiple non-default devices are
    playing, choose the lowest sink index for deterministic behaviour.
    """
    default_sink_name = pactl_default_sink_name()
    if not default_sink_name:
        debug_log("audio", "Cannot resolve the default output sink with pactl; secondary volume unavailable")
        return None

    sinks = pactl_sink_table()
    if sinks is None:
        debug_log("audio", "Cannot read pactl sink list; secondary volume unavailable")
        return None

    default_sink_ids = {sink_id for sink_id, name in sinks.items() if name == default_sink_name}
    if not default_sink_ids:
        debug_log(
            "audio",
            f"Default sink {default_sink_name!r} is absent from pactl sink list; secondary volume unavailable",
        )
        return None

    active_sink_inputs = pactl_active_sink_inputs()
    if active_sink_inputs is None:
        debug_log("audio", "Cannot read pactl sink-input list; secondary volume unavailable")
        return None

    active_sinks = {
        sink_id: app_names
        for sink_id, app_names in active_sink_inputs.items()
        if sink_id in sinks and sink_id not in default_sink_ids
    }
    if not active_sinks:
        debug_log(
            "audio",
            f"No actively playing non-default output sink found (default={default_sink_name})",
        )
        return None

    # There is only one secondary bar. With multiple non-default devices in
    # use, consistently display the lowest pactl sink index.
    secondary_sink_id = min(active_sinks)
    secondary_sink_name = sinks[secondary_sink_id]
    volume = pactl_sink_volume(secondary_sink_name)
    app_names = ", ".join(sorted(active_sinks[secondary_sink_id]))
    debug_log(
        "audio",
        f"Active non-default output sinks={len(active_sinks)}; "
        f"default={default_sink_name!r}; secondary sink id={secondary_sink_id} "
        f"name={secondary_sink_name!r} apps={app_names!r} volume={volume}",
    )
    return volume


def encode_value(value):
    """Encode a value as UTF-8, escaping only percent and control bytes.

    The ESP32's existing decodeValue() copies ordinary bytes unchanged and
    decodes %HH sequences. Escaping percent itself avoids accidentally
    interpreting a literal text sequence such as "%20" as a space.
    """
    result = bytearray()
    for byte in str(value).encode("utf-8"):
        if byte == 0x25 or byte < 0x20 or byte == 0x7F:
            result.extend(f"%{byte:02X}".encode("ascii"))
        else:
            result.append(byte)
    return bytes(result)


def encode_field(key, value):
    return key.encode("ascii") + b"=" + encode_value(value)


def truncate_encoded(value, max_wire_bytes):
    """Truncate text without splitting UTF-8 characters or %HH escapes."""
    kept = []
    used = 0
    for character in str(value or ""):
        encoded = encode_value(character)
        if used + len(encoded) > max_wire_bytes:
            break
        kept.append(character)
        used += len(encoded)
    return "".join(kept)


def _assemble_message(fields):
    parts = [b"FW2"]
    for key, value in fields:
        parts.extend((FIELD_SEPARATOR, encode_field(key, value)))
    parts.append(MESSAGE_END)
    return b"".join(parts)


def build_message(fields):
    """Build a frame, trimming artist then title if the frame is too large.

    Trimming is performed against the actual encoded wire length and only at
    Unicode character boundaries. All other fields (especially the two fixed
    60-sample graph histories) are preserved.
    """
    fitted = [(str(key), str(value)) for key, value in fields]
    message = _assemble_message(fitted)
    if len(message) <= MAX_MESSAGE:
        return message

    original_lengths = {}
    for key in ("artist", "title"):
        for index, (field_key, value) in enumerate(fitted):
            if field_key == key:
                original_lengths[key] = len(encode_value(value))
                break

    # Artist is the lower-priority display field; preserve as much of the
    # title as possible. Each pass removes only the minimum required wire bytes.
    for key in ("artist", "title"):
        if len(message) <= MAX_MESSAGE:
            break
        for index, (field_key, value) in enumerate(fitted):
            if field_key != key:
                continue
            current_wire_length = len(encode_value(value))
            excess = len(message) - MAX_MESSAGE
            allowed = max(0, current_wire_length - excess)
            fitted[index] = (field_key, truncate_encoded(value, allowed))
            message = _assemble_message(fitted)
            break

    if len(message) > MAX_MESSAGE:
        # Last-resort metadata omission. This should only be needed if other
        # fields are changed in a future version; don't sacrifice telemetry.
        for key in ("artist", "title"):
            fitted = [
                (field_key, "" if field_key == key else value)
                for field_key, value in fitted
            ]
        message = _assemble_message(fitted)

    if len(message) > MAX_MESSAGE:
        # The fixed protocol fields themselves should comfortably fit. Keep a
        # bounded failure mode for future schema changes and report it to main.
        raise ValueError(
            f"Fixed STATE fields exceed receiver limit ({len(message)} > {MAX_MESSAGE} bytes)"
        )

    # Log exact metadata lengths without printing full track names.
    for key, old_length in original_lengths.items():
        new_value = next((value for field_key, value in fitted if field_key == key), "")
        new_length = len(encode_value(new_value))
        if new_length < old_length:
            debug_log("serial", f"STATE {key} trimmed to fit frame: {old_length} -> {new_length} wire bytes")
    debug_log("serial", f"STATE frame trimmed to {len(message)}/{MAX_MESSAGE} bytes")
    return message


def history_hex(history):
    return "".join(f"{max(0, min(100, int(v))):02X}" for v in history)


def compact_text(value, max_wire_bytes=MAX_MESSAGE):
    """Put a generous per-field bound on metadata; frame fitting is done later."""
    return truncate_encoded(str(value or ""), max_wire_bytes)


def send_state(ser, volume, media, telemetry, history_cpu, history_gpu,
               radio7_ducking=None, secondary_volume=None):
    fields = [("type", "STATE")]
    player, status, artist, title, stream_url = media
    if volume is not None:
        fields.append(("volume", volume))
    fields.extend([
        ("normalvolume", radio7_ducking.normal_volume if radio7_ducking and radio7_ducking.ducked else -1),
        ("secondaryvol", secondary_volume if secondary_volume is not None else -1),
        ("manualduck", 1 if radio7_ducking and radio7_ducking.manual_override else 0),
        ("status", status),
        ("artist", compact_text(artist)),
        ("title", compact_text(title)),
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
    packet = build_message(fields)
    ser.write(packet)
    debug_log("serial", f"TX STATE {len(packet)} bytes")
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
        debug_log("serial", f"RX ignored/non-command: {fields!r}")
        return
    debug_log("serial", f"RX command fields: {fields!r}")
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
    elif action == "duck":
        if radio7_ducking is not None:
            radio7_ducking.toggle_manual()


def read_serial(ser, buffer, radio7_ducking=None):
    waiting = ser.in_waiting
    for byte in ser.read(max(1, waiting)):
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


def open_serial_port(port):
    ser = serial.Serial()
    ser.port = port
    ser.baudrate = BAUD_RATE
    ser.timeout = 0.03
    ser.write_timeout = 1
    ser.dtr = False
    ser.rts = False
    ser.open()
    ser.reset_input_buffer()
    return ser


def close_serial_port(ser):
    if ser is not None:
        try:
            if ser.is_open:
                ser.close()
        except (serial.SerialException, OSError):
            pass


def non_negative_seconds(value):
    try:
        parsed = float(value)
    except ValueError as exc:
        raise argparse.ArgumentTypeError("must be a number of seconds") from exc
    if not math.isfinite(parsed) or parsed < 0:
        raise argparse.ArgumentTypeError("must be a finite, non-negative number of seconds")
    return parsed


def main():
    parser = argparse.ArgumentParser(description="Focus Wheel v2.3.1 Linux companion")
    parser.add_argument("--port", required=True)
    parser.add_argument("--verbose", action="store_true", help="Enable all diagnostic categories")
    parser.add_argument("--debug", action="append", choices=["radio7", "telemetry", "serial", "audio", "all"], default=[], help="Enable diagnostics for a subsystem (repeatable)")
    parser.add_argument("--radio7-ducking", action=argparse.BooleanOptionalAction, default=True, help="Enable/disable Radio 7 volume ducking (default: enabled)")
    parser.add_argument("--radio7-offset", type=float, default=RADIO7_AUDIO_OFFSET_SECONDS, help="Estimated scheduled-to-audio delay in seconds (initial estimate: 78)")
    parser.add_argument("--radio7-duck-lead", type=float, default=RADIO7_DUCK_LEAD_SECONDS, help="Duck this many seconds before predicted audible track start")
    parser.add_argument("--duck-fade-down", type=non_negative_seconds, default=DUCK_FADE_DOWN_SECONDS, help="Fade duration when ducking volume (seconds)")
    parser.add_argument("--duck-fade-up", type=non_negative_seconds, default=DUCK_FADE_UP_SECONDS, help="Fade duration when restoring normal volume (seconds)")
    args = parser.parse_args()

    global DEBUG_FLAGS
    DEBUG_FLAGS = set(args.debug)
    if args.verbose:
        DEBUG_FLAGS.add("all")

    print("\n====================================")
    print(" FOCUS WHEEL - LINUX SERVICE V2.3.3")
    print("====================================")
    print(f"Serial: {args.port} | 115200 baud | FW2 protocol")
    print(f"Telemetry interval: {UPDATE_INTERVAL:.1f}s | Graph window: {HISTORY_SECONDS}s")
    print("Sources: PipeWire, MPRIS, Radio 7 WebSocket, /proc/stat, /proc/meminfo, lm-sensors, nvidia-smi")
    mode = "ENABLED" if args.radio7_ducking else "DISABLED (diagnostic dry-run)"
    print(f"Radio 7 ducking: {mode} | offset={args.radio7_offset:.1f}s, lead={args.radio7_duck_lead:.1f}s")
    print(f"Volume fades: down={args.duck_fade_down:.2f}s, up={args.duck_fade_up:.2f}s")
    print(f"Serial reconnect: every {SERIAL_RECONNECT_SECONDS:.1f}s when unavailable\n")
    if DEBUG_FLAGS:
        print(f"Debug categories: {', '.join(sorted(DEBUG_FLAGS))}")

    ser = None
    next_serial_retry = 0.0
    serial_rx = {"data": bytearray(), "overflow": False}
    state = {}
    history_cpu = deque([0] * HISTORY_SECONDS, maxlen=HISTORY_SECONDS)
    history_gpu = deque([0] * HISTORY_SECONDS, maxlen=HISTORY_SECONDS)

    last_history = 0.0
    last_gpu_poll = 0.0
    last_temp_poll = 0.0
    last_send = 0.0
    last_cpu_poll = 0.0
    last_media_poll = 0.0
    last_secondary_poll = 0.0
    cached_volume = None
    cached_media = (None, "STOPPED", "", "", "")
    cached_secondary_volume = None

    radio7 = Radio7Metadata()
    radio7_ducking = Radio7SilenceController(
        args.radio7_offset, args.radio7_duck_lead,
        enabled=args.radio7_ducking,
        fade_down=args.duck_fade_down,
        fade_up=args.duck_fade_up,
    )
    telemetry = {
        "cpu": None, "cputemp": None, "gpu": None, "gputemp": None,
        "memory": None, "gpumem": None, "gpumemtotal": None,
    }

    try:
        while True:
            now = time.monotonic()

            # Serial is deliberately independent from the rest of the service:
            # losing /dev/ttyUSB0 must not stop Radio 7 monitoring or telemetry.
            if ser is None and now >= next_serial_retry:
                try:
                    ser = open_serial_port(args.port)
                    serial_rx["data"].clear()
                    serial_rx["overflow"] = False
                    print(f"[SERIAL] Connected to {args.port}; FW2 active")
                    debug_log("serial", "Serial connection established")
                except (serial.SerialException, OSError) as exc:
                    print(f"[SERIAL] Cannot open {args.port}: {exc}; retrying in {SERIAL_RECONNECT_SECONDS:.1f}s")
                    next_serial_retry = now + SERIAL_RECONNECT_SECONDS

            if ser is not None:
                try:
                    read_serial(ser, serial_rx, radio7_ducking)
                except (serial.SerialException, OSError) as exc:
                    print(f"[SERIAL] Disconnected from {args.port}: {exc}; reconnecting")
                    debug_log("serial", "Serial read failed; dropping current handle")
                    close_serial_port(ser)
                    ser = None
                    next_serial_retry = time.monotonic() + SERIAL_RECONNECT_SECONDS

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
                current, next_track, age, connected = metadata

                # Never display generic HLS stream information for Radio 7.
                cached_media = (player, media_status, "", "", stream_url)
                if connected and age is not None and current:
                    cached_media = (player, media_status, current["artist"], current["title"], stream_url)

                radio7_ducking.update(True, metadata)
            else:
                radio7_ducking.update(False, radio7.snapshot())

            if now - last_secondary_poll >= SECONDARY_DEVICE_POLL_INTERVAL:
                cached_secondary_volume = get_secondary_device_volume()
                last_secondary_poll = now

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
                debug_log("telemetry", f"CPU={telemetry['cpu']}% GPU={telemetry['gpu']}% memory={telemetry['memory']}% CPUtemp={telemetry['cputemp']} GPUtemp={telemetry['gputemp']} GPUmem={telemetry['gpumem']}/{telemetry['gpumemtotal']}")

            if ser is not None and now - last_send >= UPDATE_INTERVAL:
                try:
                    send_state(
                        ser, cached_volume, cached_media, telemetry,
                        history_cpu, history_gpu, radio7_ducking,
                        cached_secondary_volume,
                    )
                    last_send = now
                except ValueError as exc:
                    # build_message should normally fit by trimming metadata.
                    # This catches a future schema change that makes even the
                    # fixed fields too large; skip one frame, never kill service.
                    print(f"[SERIAL] STATE frame skipped: {exc}")
                    debug_log("serial", "STATE could not fit after metadata truncation")
                    last_send = now
                except (serial.SerialException, OSError) as exc:
                    print(f"[SERIAL] Write failed on {args.port}: {exc}; reconnecting")
                    debug_log("serial", "Serial write failed; dropping current handle")
                    close_serial_port(ser)
                    ser = None
                    next_serial_retry = time.monotonic() + SERIAL_RECONNECT_SECONDS

            time.sleep(0.01)

    except KeyboardInterrupt:
        print("\nFocus Wheel stopped.")
    finally:
        close_serial_port(ser)
        radio7_ducking.shutdown()


if __name__ == "__main__":
    main()
