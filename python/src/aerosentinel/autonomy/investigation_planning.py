"""C5 (advanced): multi-target prioritisation and battery-aware dynamic replanning.

``InvestigationController`` verifies one target at a time. When a patrol raises several candidates,
the drone cannot always visit all of them. These helpers decide *which* to visit and in what order,
re-deciding after each visit from the live battery level, and trim the remaining patrol route when
the battery no longer covers it.
"""
from __future__ import annotations

import math
from collections.abc import Callable, Sequence
from dataclasses import dataclass

from aerosentinel_schemas import DroneError, GeoPoint, HazardType, VerifiedAnomaly
from aerosentinel_schemas.geo import haversine_m

from aerosentinel.autonomy.investigation import InvestigationController


@dataclass(frozen=True)
class Candidate:
    anomaly_id: str
    target: GeoPoint
    zone_id: str
    hazard: HazardType
    confidence: float
    risk: float = 0.0                 # zone risk 0..1, from D4
    severity_weight: float = 1.0      # e.g. fire/flood above landslide/crack if the operator wants it

    def __post_init__(self) -> None:
        if not self.anomaly_id or not self.zone_id:
            raise ValueError("candidate IDs must be non-empty")
        if (
            not math.isfinite(self.confidence)
            or not 0 <= self.confidence <= 1
            or not math.isfinite(self.risk)
            or not 0 <= self.risk <= 1
            or not math.isfinite(self.severity_weight)
            or self.severity_weight <= 0
        ):
            raise ValueError("confidence and risk must be in [0, 1]; severity weight must be positive")

    def value(self) -> float:
        return self.severity_weight * self.confidence * (1.0 + self.risk)


@dataclass(frozen=True)
class Costing:
    drain_pct_per_km: float = 4.0
    reserve_pct: float = 20.0
    orbit_radius_m: float = 30.0

    def __post_init__(self) -> None:
        if (
            not math.isfinite(self.drain_pct_per_km)
            or self.drain_pct_per_km < 0
            or not math.isfinite(self.reserve_pct)
            or not 0 <= self.reserve_pct <= 100
            or not math.isfinite(self.orbit_radius_m)
            or self.orbit_radius_m <= 0
        ):
            raise ValueError("drain, reserve or orbit radius is outside its valid range")

    def visit_pct(self, here: GeoPoint, target: GeoPoint) -> float:
        """Battery to fly here -> target and complete one orbit (4 legs of the orbit square)."""
        orbit_m = 4 * self.orbit_radius_m * 1.4142
        return (haversine_m(here, target) + orbit_m) / 1000 * self.drain_pct_per_km

    def return_pct(self, here: GeoPoint, dock: GeoPoint) -> float:
        return haversine_m(here, dock) / 1000 * self.drain_pct_per_km


def next_target(candidates: Sequence[Candidate], here: GeoPoint, dock: GeoPoint, battery_pct: float,
                costing: Costing = Costing()) -> Candidate | None:
    """Best affordable candidate: highest value per battery spent, among those that leave enough
    battery to visit it *and* fly home above the reserve."""
    if not math.isfinite(battery_pct) or not 0 <= battery_pct <= 100:
        raise ValueError("battery_pct must be finite and between 0 and 100")
    best, best_score = None, -1.0
    for c in candidates:
        visit = costing.visit_pct(here, c.target)
        if battery_pct - visit - costing.return_pct(c.target, dock) < costing.reserve_pct:
            continue
        score = c.value() / max(visit, 1e-6)
        if score > best_score:
            best, best_score = c, score
    return best


def prioritize(candidates: Sequence[Candidate], here: GeoPoint, dock: GeoPoint, battery_pct: float,
               costing: Costing = Costing()) -> tuple[list[Candidate], list[Candidate]]:
    """Static plan: (visit order, deferred). Useful for previews and tests; ``investigate_many``
    re-plans from the real battery after each visit."""
    remaining, order = list(candidates), []
    pos, battery = here, battery_pct
    while remaining:
        c = next_target(remaining, pos, dock, battery, costing)
        if c is None:
            break
        battery -= costing.visit_pct(pos, c.target)
        pos = c.target
        order.append(c)
        remaining.remove(c)
    return order, remaining


def investigate_many(controller: InvestigationController, candidates: Sequence[Candidate], region_id: str,
                     dock: GeoPoint, *, costing: Costing | None = None,
                     on_result: Callable[[Candidate, VerifiedAnomaly], None] | None = None,
                     ) -> tuple[list[VerifiedAnomaly], list[Candidate]]:
    """Investigate as many candidates as the battery allows, highest value-per-cost first.

    Returns (results, deferred). Deferred candidates were not affordable and should be re-queued
    for the next patrol rather than dropped.
    """
    costing = costing or Costing(controller.estimated_drain_pct_per_km, controller.minimum_battery_pct,
                                 controller.r)
    remaining, results = list(candidates), []
    while remaining:
        state = controller.drone.get_state()
        c = next_target(remaining, state.position, dock, state.battery_pct, costing)
        if c is None:
            break
        remaining.remove(c)
        try:
            result = controller.investigate(c.anomaly_id, c.target, region_id, c.zone_id)
        except DroneError:
            remaining.insert(0, c)
            break
        results.append(result)
        if on_result:
            on_result(c, result)
    return results, remaining


def replan_remaining(remaining: Sequence[GeoPoint], here: GeoPoint, dock: GeoPoint, battery_pct: float, *,
                     drain_pct_per_km: float = 4.0, reserve_pct: float = 20.0) -> tuple[list[GeoPoint], list[GeoPoint]]:
    """Trim a partly flown route so the drone can still get home above the reserve.

    Returns (waypoints to keep, waypoints dropped). Waypoints are kept in order until the next
    one would leave too little battery to fly from it to the dock.
    """
    if not math.isfinite(battery_pct) or not 0 <= battery_pct <= 100:
        raise ValueError("battery_pct must be finite and between 0 and 100")
    if not math.isfinite(drain_pct_per_km) or drain_pct_per_km < 0:
        raise ValueError("drain_pct_per_km must be finite and non-negative")
    if not math.isfinite(reserve_pct) or not 0 <= reserve_pct <= 100:
        raise ValueError("reserve_pct must be finite and between 0 and 100")
    kept: list[GeoPoint] = []
    pos, battery = here, battery_pct
    for wp in remaining:
        leg = haversine_m(pos, wp) / 1000 * drain_pct_per_km
        home = haversine_m(wp, dock) / 1000 * drain_pct_per_km
        if battery - leg - home < reserve_pct:
            break
        battery -= leg
        pos = wp
        kept.append(wp)
    return kept, list(remaining[len(kept):])
