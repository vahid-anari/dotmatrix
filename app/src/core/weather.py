"""Finding a place for the weather, with Open-Meteo's free place search.

The display fetches the weather itself (firmware/src/net/Weather.cpp); the app
helps choose where and which forecast (0.11, showing what each says now), and
shows what the display last read.
"""
import asyncio
import json
import urllib.parse
import urllib.request
from dataclasses import dataclass

from .updates import _SSL

SEARCH = "https://geocoding-api.open-meteo.com/v1/search"
MAX_PLACE = 39  # the display keeps 39 characters of the name


@dataclass
class Place:
    name: str
    region: str
    country: str
    lat: float
    lon: float
    cc: str = ""   # country code, e.g. "CA"
    tz: str = ""   # IANA time zone, e.g. "America/Toronto"

    @property
    def label(self) -> str:
        """Short, for the display's settings: "Burlington, Ontario"."""
        text = f"{self.name}, {self.region}" if self.region else self.name
        return text if len(text) <= MAX_PLACE else self.name[:MAX_PLACE]

    @property
    def full(self) -> str:
        """For the list of results: "Burlington, Ontario, Canada"."""
        return ", ".join(p for p in (self.name, self.region, self.country) if p)


def parse_places(data: dict) -> list[Place]:
    return [Place(r.get("name", ""), r.get("admin1", ""), r.get("country", ""),
                  round(float(r["latitude"]), 4), round(float(r["longitude"]), 4),
                  (r.get("country_code") or "").upper()[:2], r.get("timezone") or "")
            for r in data.get("results") or [] if "latitude" in r and "longitude" in r]


async def search(name: str, count: int = 8) -> list[Place]:
    q = urllib.parse.urlencode({"name": name.strip(), "count": count, "language": "en", "format": "json"})

    def get():
        req = urllib.request.Request(f"{SEARCH}?{q}", headers={"User-Agent": "dotmatrix-app"})
        with urllib.request.urlopen(req, timeout=15, context=_SSL) as r:
            return json.loads(r.read())

    return parse_places(await asyncio.to_thread(get))


def describe(state_weather: dict | None) -> str:
    """'8°C, rain' from the display's state, or '' if it has no reading."""
    if not state_weather:
        return ""
    unit = "F" if state_weather.get("units") == "f" else "C"
    text = state_weather.get("text", "")
    t = state_weather.get("temp", 0)
    temp = int(abs(t) + 0.5) * (1 if t >= 0 else -1)  # halves away from zero, like the display
    return f"{temp}°{unit}" + (f", {text.lower()}" if text else "")


# ------------------------------------------------------------ the models (0.11)
# The forecasts the display can take, as (key in the settings, Open-Meteo's name,
# name, who makes it). "auto" in the settings means GEM in Canada, else best.
FORECAST = "https://api.open-meteo.com/v1/forecast"
MODELS = (("gem", "gem_seamless", "GEM", "Environment Canada"),
          ("best", "best_match", "Best match", "Open-Meteo's blend of models"))

# WMO weather codes, as Open-Meteo gives them (the display's Weather::describe).
WORDS = {0: "Clear", 1: "Mostly clear", 2: "Partly cloudy", 3: "Cloudy", 45: "Fog", 48: "Fog",
         51: "Drizzle", 53: "Drizzle", 55: "Drizzle", 56: "Freezing drizzle", 57: "Freezing drizzle",
         61: "Rain", 63: "Rain", 65: "Heavy rain", 66: "Freezing rain", 67: "Freezing rain",
         71: "Snow", 73: "Snow", 75: "Heavy snow", 77: "Snow grains", 80: "Showers", 81: "Showers",
         82: "Heavy showers", 85: "Snow showers", 86: "Snow showers", 95: "Thunderstorm",
         96: "Thunderstorm, hail", 99: "Thunderstorm, hail"}


def chosen_model(w: dict) -> str:
    """The model the display uses, from its weather settings: "gem" or "best"."""
    m = w.get("model", "auto")
    if m in ("gem", "best"):
        return m
    return "gem" if (w.get("country") or "").upper() == "CA" else "best"


def words(code: int, precip: float, temp_c: float) -> str:
    """As the display says it: rain or snow falling now beats a code that says only clouds."""
    if precip >= 0.1 and code < 51:
        code = 71 if temp_c <= 0.5 else 61
    return WORDS.get(code, "")


def parse_models(data: dict, fahrenheit: bool, only: str | None = None) -> dict[str, tuple[float, str]]:
    """{key: (temperature, words)} for each model in an answer asked for all of them
    (Open-Meteo names each value after its model then), or, with `only`, for the
    one model an answer was asked for."""
    cur = data.get("current") or {}
    out = {}
    for key, api, _, _ in MODELS:
        if only and key != only:
            continue
        sfx = "" if only else f"_{api}"
        t, code = cur.get(f"temperature_2m{sfx}"), cur.get(f"weather_code{sfx}")
        if t is None or code is None:
            continue
        c = (t - 32) * 5 / 9 if fahrenheit else t
        out[key] = (float(t), words(int(code), float(cur.get(f"precipitation{sfx}") or 0), c))
    return out


async def compare(lat: float, lon: float, fahrenheit: bool) -> dict[str, tuple[float, str]]:
    """What each model says right now at a place (the app asks; the display isn't
    involved): all in one request, and any model missing from it on its own."""
    def get(models: str):
        q = urllib.parse.urlencode({"latitude": lat, "longitude": lon,
                                    "current": "temperature_2m,weather_code,precipitation",
                                    "temperature_unit": "fahrenheit" if fahrenheit else "celsius",
                                    "models": models})
        req = urllib.request.Request(f"{FORECAST}?{q}", headers={"User-Agent": "dotmatrix-app"})
        with urllib.request.urlopen(req, timeout=15, context=_SSL) as r:
            return json.loads(r.read())

    out = parse_models(await asyncio.to_thread(get, ",".join(api for _, api, _, _ in MODELS)), fahrenheit)
    for key, api, _, _ in MODELS:
        if key not in out:
            out.update(parse_models(await asyncio.to_thread(get, api), fahrenheit, only=key))
    return out
