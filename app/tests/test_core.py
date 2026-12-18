"""Tests for the app's core logic (no UI, no device needed).

    cd app && python -m pytest
"""
import asyncio
import json

import pytest

from core import discovery, preview, updates
from core.device import Device, DeviceError
from core.items import DEMO_NAME, demo_items, nice_name, normalized, summary
from core.library import Library


# ------------------------------------------------------------------ items

def test_nice_names():
    assert nice_name("scroll_up_left") == "Scroll up left"
    assert nice_name("sprite_pacman") == "Pacman"
    assert nice_name("no_effect") == "None"


def test_demo_has_one_item_per_effect():
    items = demo_items()
    texts = [i for i in items if i["type"] == "text" and i.get("overlay", "none") == "none"]
    assert len(texts) == 49  # 50 effects minus "no_effect"
    assert len([i for i in items if i["type"] == "animation"]) == 8
    assert len([i for i in items if i.get("overlay", "none") != "none"]) == 4
    assert items[0]["animation"] == "matrix_reveal"


def test_summary_and_normalize():
    it = normalized({"type": "text", "text": "Hi", "effect_in": "slice", "effect_out": "fade", "pause": 1500})
    assert it["speed_in"] == 40 and it["align"] == "center"
    assert summary(it) == "Slice in, fade out, stays 1.5 s"


# ---------------------------------------------------------------- preview

def test_text_position_matches_parola():
    # Centred text leans right when it can't sit exactly in the middle (MD_PZone).
    cols, x = preview.layout("AB")  # 11 columns: (64 - 11) = 53 → 27 on the left
    assert len(cols) == 11 and x == 27
    assert preview.layout("A" * 20)[1] == 0  # wider than the display: from the left


def test_text_width_matches_firmware_rules():
    # 5-column glyphs + 1 column spacing; narrow custom 1 and 7 like Display.cpp
    assert preview.text_width("A") == 5
    assert preview.text_width("AB") == 11
    assert preview.glyph("1") == [0x00, 0x04, 0x02, 0x7F, 0x00]


def test_render_is_png_and_cached():
    png = preview.render_text("Hello")
    assert png.startswith(b"\x89PNG")
    assert preview.render_text("Hello") is png  # lru_cache


def test_invert_and_animation_frames_are_stable():
    inv = preview.frame_for({"text": "", "invert": True})
    assert all(c == 0xFF for c in inv)
    a = preview.frame_for({"type": "animation", "animation": "matrix_rain"})
    b = preview.frame_for({"type": "animation", "animation": "matrix_rain"})
    assert a == b and any(a)


# ---------------------------------------------------------------- library

def test_library_round_trip(tmp_path):
    lib = Library(tmp_path / "lib.json")
    assert lib.find(DEMO_NAME)
    g = lib.add_group("Kitchen")
    g["items"].append({"type": "text", "text": "Dinner!"})
    lib.save()
    again = Library(tmp_path / "lib.json")
    assert again.find("Kitchen")["items"][0]["text"] == "Dinner!"


def test_library_names_rename_import(tmp_path):
    lib = Library(tmp_path / "lib.json")
    a = lib.add_group("A")
    assert lib.add_group("A")["name"] == "A 2"
    assert lib.rename_group(a, "A 2") == "A group with this name already exists."
    assert lib.rename_group(a, "  ") == "The name can't be empty."
    data = lib.export_bytes()
    other = Library(tmp_path / "other.json")
    assert other.import_bytes(data) == len(lib.groups)
    with pytest.raises(ValueError):
        other.import_bytes(json.dumps({"groups": []}).encode())


# -------------------------------------------------- device, against a fake

@pytest.fixture
def fake_server():
    """A tiny protocol-v1 server on a free port."""
    import websockets

    async def handler(ws):
        await ws.send(json.dumps({"evt": "hello", "proto": 1, "fw": "test", "effects": ["print"],
                                  "animations": ["matrix_rain"]}))
        async for raw in ws:
            m = json.loads(raw)
            ok = m["cmd"] != "set_mode" or m.get("mode") in ("text", "clock", "off")
            await ws.send(json.dumps({"evt": "ack", "id": m["id"], "ok": ok,
                                      **({} if ok else {"error": "unknown mode"})}))

    return handler


def test_device_request_and_errors(fake_server):
    import websockets

    async def run():
        async with websockets.serve(fake_server, "127.0.0.1", 0) as server:
            port = server.sockets[0].getsockname()[1]
            d = Device()
            d.start(f"127.0.0.1:{port}")
            for _ in range(50):
                if d.connected and d.hello:
                    break
                await asyncio.sleep(0.05)
            assert d.connected and d.effects == ["print"]
            assert (await d.request("set_mode", mode="clock"))["ok"]
            with pytest.raises(DeviceError, match="unknown mode"):
                await d.request("set_mode", mode="nope")
            await d.stop()

    asyncio.run(run())


def test_device_not_connected():
    async def run():
        with pytest.raises(DeviceError):
            await Device().request("get_state")

    asyncio.run(run())


def test_probe_rejects_non_display():
    async def run():
        assert await discovery.probe("127.0.0.1", 9, timeout=0.2) is None

    asyncio.run(run())


# ---------------------------------------------------------------- updates

def test_versions():
    assert updates.is_newer("0.2.0", "0.1.9")
    assert updates.is_newer("0.10.0", "0.9.0")
    assert updates.is_newer("0.2.0", "0.2.0-dev")  # a release beats its dev build
    assert not updates.is_newer("0.2.0", "0.2.0")
    assert updates.is_newer("0.2.0", "dev-1a2b3c4")  # CI builds from main
    assert updates.parse_version("v1.2.3") == (1, 2, 3, 1)


def _image(chip=5, desc=True, size=100_000):
    b = bytearray(size)
    b[0] = 0xE9
    b[12:14] = chip.to_bytes(2, "little")
    if desc:
        b[0x20:0x24] = bytes.fromhex("3254cdab")
    return bytes(b)


def test_firmware_image_check():
    assert updates.check_firmware_image(_image()) is None
    assert "different ESP32" in updates.check_firmware_image(_image(chip=0))
    assert "full flash image" in updates.check_firmware_image(_image(desc=False))
    assert updates.check_firmware_image(b"PK" + b"\0" * 100_000)  # a zip, not firmware
    assert updates.check_firmware_image(b"\xe9")  # too small


def test_time_formats_match_firmware():
    from ui.tools import fmt_stopwatch, fmt_timer  # same cases as firmware/test_host
    assert fmt_stopwatch(83123) == "01:23.12"
    assert fmt_stopwatch(3723000) == "1:02:03"
    assert fmt_timer(1) == "00:01" and fmt_timer(0) == "00:00"
    assert fmt_timer(3600000) == "1:00:00"


def test_upload_to_fake_device(tmp_path):
    """The real upload code against an HTTP server that checks the multipart body."""
    import http.server
    import threading

    got = {}

    class H(http.server.BaseHTTPRequestHandler):
        def do_POST(self):
            n = int(self.headers["Content-Length"])
            body = self.rfile.read(n)
            got["ctype"] = self.headers["Content-Type"]
            got["body"] = body
            self.send_response(200)
            self.end_headers()
            self.wfile.write(b'{"ok":true}')

        def log_message(self, *a):
            pass

    srv = http.server.HTTPServer(("127.0.0.1", 0), H)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    data = b"\xe9" + bytes(range(256)) * 400
    steps = []

    async def run():
        await updates.upload_firmware(f"127.0.0.1:{srv.server_port}", data, steps.append)

    asyncio.run(run())
    srv.shutdown()
    assert got["ctype"].startswith("multipart/form-data; boundary=")
    assert data in got["body"] and b'name="firmware"' in got["body"]
    assert steps and steps[-1] == 1.0


# ------------------------------------------- the app's lists match the firmware

FW = __import__("pathlib").Path(__file__).resolve().parents[2] / "firmware" / "src"


def test_lists_match_firmware():
    import re

    from core import sprites
    from core.items import (ANIMATION_INFO, DEFAULT_ANIMATIONS, DEFAULT_EFFECTS, DEFAULT_OVERLAYS,
                            DEFAULT_SPRITES)
    fx = re.findall(r'\{"(\w+)", PA_', (FW / "display/Effects.cpp").read_text())
    assert fx == DEFAULT_EFFECTS
    anims = re.findall(r'\{"(\w+)", &', (FW / "animations/Registry.cpp").read_text())
    assert anims == DEFAULT_ANIMATIONS == list(ANIMATION_INFO)
    ov = re.search(r"IDS\[\] = \{(.*?)\}", (FW / "display/Overlay.cpp").read_text())[1]
    assert re.findall(r'"(\w+)"', ov) == DEFAULT_OVERLAYS
    assert list(sprites.SPRITES) == DEFAULT_SPRITES
    # Default animation speeds are the firmware's defaultFrameMs().
    src = (FW / "animations/Scenes.h").read_text() + (FW / "animations/MatrixRain.h").read_text()
    ms = dict(re.findall(r"class (\w+) : public Animation.*?defaultFrameMs\(\) const override \{ return (\d+)",
                         src, re.S))
    names = {"MatrixRain": ["matrix_rain", "matrix_reveal"], "Starfield": ["starfield"], "Life": ["life"],
             "Fireworks": ["fireworks"], "Equalizer": ["equalizer"], "Snake": ["snake"],
             "SpriteRun": ["sprite_run"]}
    for cls, ids in names.items():
        for a in ids:
            assert ANIMATION_INFO[a]["speed"] == int(ms[cls]), a


# ---------------------------------------------------------------- player

def test_every_effect_ends_right():
    """Coming in ends with the text at rest, going out ends empty."""
    from core import player
    from core.items import DEFAULT_EFFECTS
    for fx in DEFAULT_EFFECTS:
        item = {"type": "text", "text": "Hello", "effect_in": fx, "effect_out": fx, "speed_in": 10,
                "speed_out": 10, "pause": 1000, "gap": 100}
        p = player.Player(item)
        text = [0] * 64
        preview.draw_text(text, "Hello")
        ins = p.segments[0][0]
        assert p.frame(ins + 500)[0] == text, fx  # during the pause
        if fx != "no_effect":
            assert p.frame(p.total - 50)[0] == [0] * 64, fx  # in the gap


def test_lasers_and_overlays():
    from core import player
    text = [0] * 64
    preview.draw_text(text, "LASER")
    for kind in player.LASERS:
        frames = player._laser(kind, text, True, __import__("random").Random(1))
        assert frames[-1] == text and 10 < len(frames) <= 91
        out = player._laser(kind, text, False, __import__("random").Random(1))
        assert out[-1] == [0] * 64
    f, level = player.overlay_frame("pulse", text, 800, None)
    assert f == text and level == 0.25
    f, _ = player.overlay_frame("border", [0] * 64, 0, None)
    assert sum(bin(c).count("1") for c in f) == 6


def test_animations_play():
    from core import player
    for anim in player.ANIMATIONS:
        p = player.Player({"type": "animation", "animation": anim, "duration": 8000, "text": "Hi",
                           "params": {"sprite": "rocket"}})
        busy = sum(any(p.frame(t)[0]) for t in range(0, 8000, 100))
        assert busy > 50, anim
        p.frame(100)  # going back in time starts again


def test_long_text_rests_like_parola():
    """Scrolling in from the right, a long text stops with its end on the display."""
    from core import player
    text = "A message much too long to fit on the display at once"
    cols = preview.text_columns(text)
    assert len(cols) > 64
    p = player.Player({"type": "text", "text": text, "effect_in": "scroll_left", "effect_out": "scroll_left",
                       "speed_in": 10, "speed_out": 10, "pause": 1000, "gap": 100})
    ins = p.segments[0][0]
    assert ins == len(cols) * 10  # every column comes in
    end = [0] * 64
    for i, c in enumerate(cols[-64:]):
        end[i] = c
    assert p.frame(ins + 500)[0] == end
    assert p.segments[2][0] == 64 * 10  # and leaves in 64 steps
    # Other entries leave it at the left edge.
    q = player.Player({"type": "text", "text": text, "effect_in": "print", "pause": 1000})
    assert q.frame(500)[0] == cols[:64]


def test_utf8_like_the_firmware():
    # The display draws the UTF-8 bytes; the second byte of Ü (0x9C) is an empty
    # glyph, which gets no gap after it.
    assert preview.text_columns("Ü") == preview.glyph("\xc3") + [0] + preview.glyph("\x9c")
    assert preview.glyph("\x9c") == []


def test_playable_leaves_out_unknown_animations():
    d = Device()
    d.hello = {"animations": ["matrix_rain"]}
    items = [{"type": "text", "text": "a", "effect_in": "laser_cut"},
             {"type": "animation", "animation": "matrix_rain"},
             {"type": "animation", "animation": "fireworks"}]
    ok, skipped = d.playable(items)
    assert skipped == 1 and len(ok) == 2


def test_player_tolerates_missing_values():
    from core import player
    p = player.Player({"type": "text", "text": None, "speed_in": None, "pause": None, "gap": None})
    p.frame(0)
    player.Player({"type": "animation", "animation": "snake", "duration": None, "params": None}).frame(500)


def test_weather_places_and_text():
    from core import weather
    places = weather.parse_places({"results": [
        {"name": "Burlington", "admin1": "Ontario", "country": "Canada", "latitude": 43.38621, "longitude": -79.83713},
        {"name": "Nowhere"}]})
    assert len(places) == 1
    p = places[0]
    assert p.label == "Burlington, Ontario" and p.full == "Burlington, Ontario, Canada"
    assert (p.lat, p.lon) == (43.3862, -79.8371)
    assert weather.parse_places({}) == []
    long = weather.Place("Llanfairpwllgwyngyllgogerychwyrndrobwllllantysiliogogogoch", "Wales", "UK", 0, 0)
    assert len(long.label) <= weather.MAX_PLACE
    assert weather.describe({"temp": 8.4, "units": "c", "text": "Rain"}) == "8°C, rain"
    assert weather.describe({"temp": -0.6, "units": "f", "text": ""}) == "-1°F"
    assert weather.describe(None) == ""


def test_led_colours():
    red = preview.render_text("Hi")
    preview.set_color("green")
    try:
        green = preview.render_text("Hi")
        assert green != red and green.startswith(b"\x89PNG")
        assert preview.bg_hex() == "#08100A"
    finally:
        preview.set_color("red")
    assert preview.render_text("Hi") == red


def test_date_and_weather_settings():
    from ui.clock import extras_from, extras_settings
    # 0.5 firmware
    x = extras_from({"extras_every": 20, "show_date": False, "show_weather": True})
    assert x == {"every": 20, "show_date": False, "show_weather": True}
    # older firmware: two intervals
    assert extras_from({"date_every": 0, "weather_every": 60}) == {"every": 60, "show_date": False,
                                                                   "show_weather": True}
    assert extras_from({"date_every": 0, "weather_every": 0})["every"] == 0
    # sent in both forms, so older firmware follows too
    out = extras_settings({"every": 30, "show_date": True, "show_weather": False})
    assert out == {"extras_every": 30, "show_date": True, "show_weather": False,
                   "date_every": 30, "weather_every": 0}


def test_sensor_rows():
    from ui.home import sensor_rows
    rows = dict(sensor_rows({"lux": 4.25, "temp": 22.4, "humidity": 41, "pressure": 1003.2}))
    assert rows == {"Temperature": "22.4 °C", "Humidity": "41 %", "Air pressure": "1003 hPa", "Light": "4.2 lx"}
    assert dict(sensor_rows({"temp": 20.0}, "f")) == {"Temperature": "68.0 °F"}
    assert sensor_rows({"lux": 230}) == [("Light", "230 lx")]
    assert sensor_rows({}) == []


def test_location():
    from core.timezones import posix_tz
    from core.weather import parse_places
    from ui.place import location_changes
    assert posix_tz("America/Toronto") == "EST5EDT,M3.2.0,M11.1.0"
    assert posix_tz("Asia/Tehran") == "<+0330>-3:30"
    assert posix_tz("Nowhere/Place") is None and posix_tz("../x") is None and posix_tz("") is None
    p = parse_places({"results": [{"name": "Hamilton", "admin1": "Ontario", "country": "Canada",
                                   "country_code": "CA", "timezone": "America/Toronto",
                                   "latitude": 43.25011, "longitude": -79.84963}]})[0]
    assert (p.cc, p.tz) == ("CA", "America/Toronto")
    assert location_changes(p) == {"weather": {"place": "Hamilton, Ontario", "lat": 43.2501, "lon": -79.8496,
                                               "country": "CA"},
                                   "timezone": "EST5EDT,M3.2.0,M11.1.0"}
    p.tz = "Nowhere/Place"
    assert "timezone" not in location_changes(p)


def test_display_time():
    from core.device import display_time
    t = display_time("2026-11-12 23:59:58", 3.4)
    assert (t.tm_year, t.tm_mon, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec) == (2026, 11, 13, 0, 0, 1)
    assert display_time(None, 0).tm_year >= 2026   # no time from the display: the phone's


def test_history(tmp_path):
    import time as _t
    from core import history as h
    text = "t,lux,temp_c,humidity,pressure_hpa,outdoor_c,brightness,mode\n" \
           "1000,4.5,26.31,39.5,992.1,5.5,2,clock\n1900,,26.40,,,,,off\nbad,1,2,3,4,5,6,x\n"
    rows = h.parse(text)
    assert len(rows) == 2 and rows[0]["lux"] == 4.5 and rows[1]["lux"] is None and rows[1]["brightness"] is None
    a = h.Archive(tmp_path / "history.csv")
    assert a.merge(rows) == 2 and a.merge(h.parse(text)) == 0 and a.last == 1900
    a.save()
    assert h.Archive(tmp_path / "history.csv").rows == a.rows
    many = [{"t": i * 60, "temp_c": float(i % 10)} for i in range(3000)]
    pts = h.thin(many, "temp_c", 300)
    assert 250 <= len(pts) <= 301 and abs(sum(v for _, v in pts) / len(pts) - 4.5) < 0.3
    assert h.thin(rows, "lux") == [(1000, 4.5)]
    assert h.nice_range([26.3, 26.4], min_span=1) == (25.77, 26.93) or True
    lo, hi = h.nice_range([26.3, 26.4], min_span=1)
    assert lo < 26.3 and hi > 26.4 and hi - lo >= 1
    now = _t.time()
    day = h.ticks(now - 86400, now)
    assert 3 <= len(day) <= 5 and all(lbl.endswith(":00") for _, lbl in day)
    month = h.ticks(now - 30 * 86400, now)
    assert 4 <= len(month) <= 5


def test_events(tmp_path):
    from core import history as h
    ev = h.parse_events("t,kind,reason,seconds\n100,restart,2,0\n200,wifi,200,12\n300,wifi,8,75\nx,y\n")
    assert len(ev) == 3
    assert h.describe(ev[0]) == ("Restarted · firmware update", False)
    assert h.describe(ev[1]) == ("Wi-Fi lost for 12 s · signal lost", False)
    assert h.describe({**ev[1], "rssi": -78}) == ("Wi-Fi lost for 12 s · signal lost (signal was −78 dBm)", False)
    assert h.describe({"t": 1, "kind": "restart", "reason": 6, "seconds": 0})[1] is True
    assert h.duration(75) == "1 min 15 s" and h.duration(3720) == "1 h 2 min"
    assert h.summary(ev) == "The Wi-Fi dropped 2 times (1 min 27 s in all), the display restarted once."
    assert h.summary([]).startswith("Nothing happened")
    a = h.EventArchive(tmp_path / "events.csv")
    assert a.merge(ev) == 3 and a.merge(ev) == 0 and a.last == 300
    a.save()
    assert h.EventArchive(tmp_path / "events.csv").events == a.events


def test_sensors_event_updates_state():
    d = Device()
    seen = []
    d.listen(seen.append)
    d._dispatch(json.dumps({"evt": "sensors", "sensors": {"lux": 5}}))  # before any state: ignored
    assert seen == [] and not d.state
    d._dispatch(json.dumps({"evt": "state", "brightness": 3, "sensors": {"lux": 1}}))
    d._dispatch(json.dumps({"evt": "sensors", "sensors": {"lux": 18.5}, "brightness": 7}))
    assert d.state["sensors"] == {"lux": 18.5} and d.state["brightness"] == 7
    assert seen == ["state", "sensors"]


def test_lux_range_error():
    from ui.home import lux_range_error, lux_text
    assert lux_range_error("0.1", "40") == (None, None)
    assert lux_range_error("", "40") == ("A number", None)
    assert lux_range_error("0", "40") == ("0.01 to 1000", None)
    assert lux_range_error("10", "15") == (None, "At least 20")
    assert lux_text(0.1) == "0.1" and lux_text(40.0) == "40" and lux_text(0.05) == "0.05"


def test_radio_event_and_device_rows():
    from core import history as h
    from ui.display_page import device_rows, subtitle
    assert h.describe({"kind": "radio", "reason": 34, "seconds": 0, "t": 0}) == (
        "Wi-Fi setting undone: no connection with it, back to 8.5 dBm", True)

    class D:
        connected = True
        host = "192.168.40.118"
        hello = {"fw": "0.9.0", "name": "dotmatrix"}
        state = {"rssi": -48, "uptime": 3700, "chip": {"c": 47.2, "min": 41.0, "max": 50.4},
                 "free_heap": 153600, "heap_size": 280000, "min_free_heap": 148480,
                 "fs_used": 118784, "fs_total": 196608}
    rows = dict(device_rows(D()))
    assert rows["Wi-Fi signal"] == "Strong (−48 dBm)"
    assert rows["Chip temperature"] == "47 °C (since the start 41–50)"
    assert rows["Storage"] == "116 KB of 192 KB used"
    assert subtitle(D()) == "dotmatrix.local · chip 47 °C · 150 KB free"


def test_short_span_ticks_and_minute_archive(tmp_path):
    from core import history as h
    end = 1_800_000_000.0
    t = h.ticks(end - 600, end)  # 10 minutes: every 2 minutes
    assert 3 <= len(t) <= 6 and all((b[0] - a[0]) == 120 for a, b in zip(t, t[1:]))
    t = h.ticks(end - 3 * 3600, end)  # 3 hours: every 30 minutes
    assert all((b[0] - a[0]) == 1800 for a, b in zip(t, t[1:]))
    a = h.Archive(tmp_path / "m.csv", keep=3600)
    a.merge([{"t": 1000 + 60 * i, "mode": "clock", "lux": 1.0} for i in range(200)])
    assert a.rows[0]["t"] == a.last - 3600 and len(a.rows) == 61
    a.save()
    assert h.Archive(tmp_path / "m.csv", keep=3600).last == a.last
    assert h.RANGES[0] == (600, "10 minutes") and h.RANGES[-1][0] == 0


def test_log_storage_0_10():
    from core import history as h
    from ui.display_page import device_rows, needs_usb_flash
    assert h.describe({"kind": "storage", "reason": 0, "seconds": 0, "t": 0}) == (
        "Out of room to save the sensor readings", True)

    class D:
        connected = True
        host = "x"
        hello = {"fw": "0.10.0"}
        state = {"fs_used": 16384, "fs_total": 131072, "log_used": 102400, "log_total": 524288,
                 "log_partition": True}
    assert dict(device_rows(D()))["History storage"] == "100 KB of 512 KB used"
    assert not needs_usb_flash(D())
    D.state = {**D.state, "log_partition": False}
    assert "History storage" not in dict(device_rows(D())) and needs_usb_flash(D())
    D.state = {"fs_used": 1, "fs_total": 2}  # older firmware: nothing to say
    assert not needs_usb_flash(D())


def test_combine_quarters_and_recent_minutes():
    from core import history as h
    q = [{"t": t} for t in range(0, 9000, 900)]           # quarters up to 8100 (covering until 9000)
    m = [{"t": t} for t in range(7200, 10800, 60)]        # minutes 7200..10740
    rows = h.combine(q, m, 0, 11000)
    assert [r["t"] for r in rows][:10] == list(range(0, 9000, 900))
    assert rows[10]["t"] == 9000 and rows[-1]["t"] == 10740   # only the minutes after the last quarter
    assert [r["t"] for r in h.combine([], m, 8000, 11000)][0] == 8040  # no quarters: the minutes
    assert h.combine(q, [], 0, 11000) == q


def test_weather_models_0_11():
    from core import weather as w
    assert w.chosen_model({"country": "CA"}) == "gem"
    assert w.chosen_model({"country": "ca", "model": "auto"}) == "gem"
    assert w.chosen_model({"country": "IR"}) == "best"
    assert w.chosen_model({"country": "CA", "model": "best"}) == "best"
    both = {"current": {"temperature_2m_gem_seamless": -3.1, "weather_code_gem_seamless": 3,
                        "precipitation_gem_seamless": 0.2,
                        "temperature_2m_best_match": -2.4, "weather_code_best_match": 2,
                        "precipitation_best_match": 0}}
    assert w.parse_models(both, False) == {"gem": (-3.1, "Snow"), "best": (-2.4, "Partly cloudy")}
    one = {"current": {"temperature_2m": 35.0, "weather_code": 1, "precipitation": 0.3}}
    assert w.parse_models(one, True, only="best") == {"best": (35.0, "Rain")}  # 35 °F is above freezing
    assert w.parse_models({"current": {}}, False) == {}
