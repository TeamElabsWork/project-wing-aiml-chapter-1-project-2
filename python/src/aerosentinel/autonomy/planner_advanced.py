"""C4 (advanced): obstacle-, wind- and risk-aware coverage planning.

Extends ``planner.plan_patrol`` without changing it:

* **No-fly zones** (circles): waypoints inside are dropped and legs that cut through one get a
  detour waypoint. If no single detour clears the zone a ``ValueError`` is raised rather than
  silently returning an unsafe route.
* **Wind**: each leg's duration and battery cost scale with ground speed (airspeed minus the
  headwind component), so an upwind leg costs more than a downwind one. Energy is modelled as
  proportional to flight time, which is a reasonable first-order approximation for a multirotor.
* **Risk weighting**: sample spacing shrinks in zones with higher risk, so those zones get denser
  sensing while the sweep pattern still covers the whole region.
"""
from __future__ import annotations

import math
from collections.abc import Mapping, Sequence
from dataclasses import dataclass

from aerosentinel_schemas import BoundingBox, GeoPoint, Route
from aerosentinel_schemas.geo import haversine_m, offset, to_local_m

from aerosentinel.geosim.world import GridZones


@dataclass(frozen=True)
class NoFlightZone:
    center: GeoPoint
    radius_m: float
    name: str = ""

    def __post_init__(self) -> None:
        if not math.isfinite(self.radius_m) or self.radius_m <= 0:
            raise ValueError("radius_m must be finite and positive")


@dataclass(frozen=True)
class Wind:
    """Wind speed and the compass bearing it blows *from* (0 = from north, 90 = from east)."""
    speed_mps: float = 0.0
    from_bearing_deg: float = 0.0

    def __post_init__(self) -> None:
        if (
            not math.isfinite(self.speed_mps)
            or not math.isfinite(self.from_bearing_deg)
            or self.speed_mps < 0
        ):
            raise ValueError("wind speed and bearing must be finite; speed must be non-negative")

    def headwind_mps(self, a: GeoPoint, b: GeoPoint) -> float:
        """Component of the wind opposing travel from a to b (negative = tailwind)."""
        east, north = to_local_m(a, b)
        dist = math.hypot(east, north)
        if dist == 0 or self.speed_mps == 0:
            return 0.0
        # Wind vector points *to* from_bearing + 180.
        to = math.radians(self.from_bearing_deg + 180.0)
        w_east, w_north = self.speed_mps * math.sin(to), self.speed_mps * math.cos(to)
        return -(w_east * east + w_north * north) / dist   # opposing component


def leg_cost(a: GeoPoint, b: GeoPoint, *, speed_mps: float, drain_pct_per_km: float,
             wind: Wind) -> tuple[float, float]:
    """(seconds, battery_pct) for one leg. Raises if the drone cannot make headway."""
    if not math.isfinite(speed_mps) or speed_mps <= 0:
        raise ValueError("speed_mps must be finite and positive")
    if not math.isfinite(drain_pct_per_km) or drain_pct_per_km < 0:
        raise ValueError("drain_pct_per_km must be finite and non-negative")
    dist = haversine_m(a, b)
    if dist == 0:
        return 0.0, 0.0
    ground = speed_mps - wind.headwind_mps(a, b)
    if ground <= 0.5:
        raise ValueError("wind is too strong to make headway on this leg")
    seconds = dist / ground
    nominal_seconds = dist / speed_mps
    pct = dist / 1000 * drain_pct_per_km * (seconds / nominal_seconds)
    return seconds, pct


def _inside(p: GeoPoint, z: NoFlightZone, margin_m: float = 0.0) -> bool:
    return haversine_m(p, z.center) < z.radius_m + margin_m


def _segment_distance_m(a: GeoPoint, b: GeoPoint, c: GeoPoint) -> float:
    """Shortest distance from point c to segment a-b (local planar approximation)."""
    bx, by = to_local_m(a, b)
    cx, cy = to_local_m(a, c)
    seg2 = bx * bx + by * by
    t = 0.0 if seg2 == 0 else max(0.0, min(1.0, (cx * bx + cy * by) / seg2))
    return math.hypot(cx - t * bx, cy - t * by)


def _crosses(a: GeoPoint, b: GeoPoint, z: NoFlightZone, margin_m: float) -> bool:
    return _segment_distance_m(a, b, z.center) < z.radius_m + margin_m


def _detour(a: GeoPoint, b: GeoPoint, z: NoFlightZone, margin_m: float) -> list[GeoPoint]:
    """Entry and exit waypoints beside the zone, on the side the straight line already passes."""
    bx, by = to_local_m(a, b)
    length = math.hypot(bx, by) or 1.0
    ux, uy = bx / length, by / length                        # unit direction of travel (east, north)
    nx, ny = -uy, ux                                         # left-hand unit normal
    cx, cy = to_local_m(a, z.center)
    cross = bx * cy - by * cx                                # >0: centre is left of the line
    side = -1.0 if cross > 0 else 1.0                        # pass on the side away from the centre
    reach = z.radius_m + margin_m * 2.0
    return [
        offset(z.center, north_m=side * ny * reach + k * uy * reach, east_m=side * nx * reach + k * ux * reach,
               alt_m=a.alt_m)
        for k in (-1.0, 1.0)
    ]


def route_around(path: Sequence[GeoPoint], zones: Sequence[NoFlightZone], margin_m: float = 15.0) -> list[GeoPoint]:
    """Insert detours so no leg of ``path`` crosses a zone. Raises if a clear path is not found."""
    if not path:
        raise ValueError("path must contain at least one waypoint")
    if not math.isfinite(margin_m) or margin_m < 0:
        raise ValueError("margin_m must be finite and non-negative")
    out: list[GeoPoint] = [path[0]]
    for nxt in path[1:]:
        prev = out[-1]
        for z in zones:
            if _crosses(prev, nxt, z, margin_m):
                d1, d2 = _detour(prev, nxt, z, margin_m)
                legs = ((prev, d1), (d1, d2), (d2, nxt))
                if any(_inside(d, other, margin_m) for d in (d1, d2) for other in zones) or any(
                    _crosses(p, q, other, margin_m * 0.5) for p, q in legs for other in zones
                ):
                    raise ValueError(f"no clear path around no-fly zone {z.name or z.center}")
                out += [d1, d2]
                prev = d2
        out.append(nxt)
    return out


def plan_patrol_advanced(region_id: str, area: BoundingBox, dock: GeoPoint, *, altitude_m: float = 40.0,
                         swath_m: float = 60.0, sample_spacing_m: float = 100.0, speed_mps: float = 10.0,
                         drain_pct_per_km: float = 4.0, no_fly: Sequence[NoFlightZone] = (),
                         wind: Wind | None = None, zones: GridZones | None = None,
                         zone_risk: Mapping[str, float] | None = None, risk_density: float = 2.0,
                         margin_m: float = 15.0) -> Route:
    if area.south >= area.north or area.west >= area.east:
        raise ValueError("patrol area must have positive height and width")
    flight_values = (altitude_m, swath_m, sample_spacing_m, speed_mps, drain_pct_per_km, risk_density, margin_m)
    if any(not math.isfinite(value) for value in flight_values):
        raise ValueError("flight and risk parameters must be finite")
    if altitude_m < 0 or swath_m <= 0 or sample_spacing_m <= 0 or speed_mps <= 0 or drain_pct_per_km < 0:
        raise ValueError("altitude, spacing, speed, and battery drain parameters are invalid")
    if risk_density < 0 or margin_m < 0:
        raise ValueError("risk density and margin must be non-negative")
    if zone_risk and zones is None:
        raise ValueError("zone_risk requires zones to map waypoints to zone ids")
    if zone_risk and any(not math.isfinite(value) or not 0 <= value <= 1 for value in zone_risk.values()):
        raise ValueError("zone risk values must be finite and between 0 and 1")
    wind = wind or Wind()
    if any(_inside(dock, z, margin_m) for z in no_fly):
        raise ValueError("dock is inside a no-fly zone")

    sw = GeoPoint(lat=area.south, lon=area.west)
    width = haversine_m(sw, GeoPoint(lat=area.south, lon=area.east))
    height = haversine_m(sw, GeoPoint(lat=area.north, lon=area.west))
    rows = max(1, math.ceil(height / swath_m))
    wps: list[GeoPoint] = []
    for i in range(rows):
        y = min(height, swath_m / 2 + i * swath_m)
        xs, x = [], 0.0
        while True:
            xs.append(min(x, width))
            if x >= width:
                break
            p = offset(sw, north_m=y, east_m=x, alt_m=altitude_m)
            risk = max(0.0, min(1.0, (zone_risk or {}).get(zones.zone_of(p), 0.0))) if zones else 0.0
            x += sample_spacing_m / (1.0 + risk_density * risk)   # denser sampling where risk is high
        xs = xs if i % 2 == 0 else xs[::-1]
        wps += [offset(sw, north_m=y, east_m=east, alt_m=altitude_m) for east in xs]

    wps = [p for p in wps if not any(_inside(p, z, margin_m) for z in no_fly)]
    if not wps:
        raise ValueError("no-fly zones leave no flyable waypoints")
    path = route_around([dock, *wps, dock], no_fly, margin_m) if no_fly else [dock, *wps, dock]
    seconds = pct = 0.0
    for a, b in zip(path, path[1:]):
        s, c = leg_cost(a, b, speed_mps=speed_mps, drain_pct_per_km=drain_pct_per_km, wind=wind)
        seconds, pct = seconds + s, pct + c
    return Route(region_id=region_id, waypoints=path[1:-1], est_duration_s=seconds, est_battery_pct=pct)
