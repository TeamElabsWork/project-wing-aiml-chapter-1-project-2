"""C3: Deploy -> Patrol -> Return -> Recharge -> Redeploy loop with interval timing."""
from __future__ import annotations

from collections.abc import Callable, Sequence
from dataclasses import dataclass, field
from datetime import datetime, timedelta

from aerosentinel_schemas import (
    BoundingBox,
    DroneInterface,
    GeoPoint,
    Observation,
    Route,
    SensorType,
    VerifiedAnomaly,
    new_id,
)

from aerosentinel.autonomy.clock import Clock
from aerosentinel.autonomy.dock import DockSimulator
from aerosentinel.autonomy.investigation import InvestigationController, Verifier
from aerosentinel.autonomy.investigation_planning import Candidate, investigate_many, replan_remaining
from aerosentinel.autonomy.mock_drone import MockDrone
from aerosentinel.autonomy.planner import fits_battery, plan_patrol
from aerosentinel.geosim.world import GridZones
from aerosentinel.perception.detection import Detector

DEFAULT_SENSORS = (SensorType.WATER_LEVEL, SensorType.RAINFALL, SensorType.SOIL_MOISTURE)


class PatrolBatteryError(RuntimeError):
    """The planned patrol cannot be safely flown with the current battery."""


@dataclass
class PatrolResult:
    patrol_id: str
    route: Route
    observations: list[Observation]
    started: datetime
    finished: datetime
    investigations: list[VerifiedAnomaly] = field(default_factory=list)
    deferred_investigations: list[str] = field(default_factory=list)
    deferred_waypoints: list[GeoPoint] = field(default_factory=list)


class MissionScheduler:
    def __init__(self, drone: DroneInterface, clock: Clock, dock_sim: DockSimulator, zones: GridZones,
                 dock_position: GeoPoint, *, interval: timedelta = timedelta(hours=6),
                 sensors: Sequence[SensorType] = DEFAULT_SENSORS,
                 sink: Callable[[list[Observation]], None] = lambda obs: None,
                 detector: Detector | None = None, verifier: Verifier | None = None,
                 route_planner: Callable[[str, BoundingBox, GeoPoint], Route] | None = None) -> None:

        if interval <= timedelta(0):
            raise ValueError("interval must be positive")

        if not sensors:
            raise ValueError("atleast one sensor must be configured")
        
        self.drone, self.clock, self.dock_sim, self.zones = drone, clock, dock_sim, zones
        self.dock_position, self.interval, self.sensors, self.sink = dock_position, interval, sensors, sink
        self.detector, self.verifier = detector, verifier
        self.route_planner = route_planner or plan_patrol
        self._next_start = clock.now()

    @property
    def next_start(self) -> datetime:
        return self._next_start

    def defer_until(self, instant: datetime) -> None:
        if instant.tzinfo is None or instant.utcoffset() is None:
            raise ValueError("scheduled times must be timezone-aware")
        self._next_start = max(self._next_start, instant)

    def run_patrol(self) -> PatrolResult:
        # check before starting patrol
        self.clock.sleep_until(self._next_start)
        started, patrol_id = self.clock.now(), new_id("patrol")
        route = self.route_planner(self.zones.region_id, self.zones.area, self.dock_position)
        if not fits_battery(route, self.drone.battery_level()):
            raise PatrolBatteryError("battery too low for planned route; recharge first")

        collected: list[Observation] = []
        investigations: list[VerifiedAnomaly] = []
        deferred_investigations: list[str] = []
        deferred_waypoints: list[GeoPoint] = []
        remaining_waypoints = list(route.waypoints)
        while remaining_waypoints:                                   # Deploy + Patrol
            wp = remaining_waypoints.pop(0)
            self.drone.fly_to(wp)
            obs = self.drone.capture(self.sensors, region_id=self.zones.region_id,
                                     zone_id=self.zones.zone_of(wp), patrol_id=patrol_id)

            collected += obs
            self.sink(obs)

            # disaster detection logic: trigger investigation if anomaly detected
            if self.detector and self.verifier and obs:
                candidates: list[Candidate] = []
                for observation in obs:
                    for detection in self.detector.detect(observation):
                        if detection.confidence > 0.5 and detection.geo is not None:
                            candidates.append(Candidate(
                                anomaly_id=detection.id,
                                target=detection.geo,
                                zone_id=self.zones.zone_of(detection.geo),
                                hazard=detection.hazard,
                                confidence=detection.confidence,
                            ))
                if candidates:
                    controller = InvestigationController(
                        self.drone,
                        self.verifier,
                        dock_position=self.dock_position,
                    )
                    results, deferred = investigate_many(
                        controller, candidates, self.zones.region_id, self.dock_position
                    )
                    investigations.extend(results)
                    deferred_investigations.extend(candidate.anomaly_id for candidate in deferred)

            if remaining_waypoints:
                drain_rate = getattr(self.drone, "drain_pct_per_km", 4.0)
                remaining_waypoints, dropped = replan_remaining(
                    remaining_waypoints,
                    self.drone.get_state().position,
                    self.dock_position,
                    self.drone.battery_level(),
                    drain_pct_per_km=drain_rate,
                )
                deferred_waypoints.extend(dropped)

        self.drone.dock()                                            # Return
        if isinstance(self.drone, MockDrone):                        # Recharge (sim only)
            self.dock_sim.recharge(self.drone)

        finished = self.clock.now()
        self._next_start = finished + self.interval
        return PatrolResult(
            patrol_id,
            route,
            collected,
            started,
            finished,
            investigations,
            deferred_investigations,
            deferred_waypoints,
        )
