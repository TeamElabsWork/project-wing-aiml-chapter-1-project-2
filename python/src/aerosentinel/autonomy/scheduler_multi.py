"""C3 (multi-region): one drone and dock serving several regions.

Each region keeps its own ``MissionScheduler`` (interval, zones, sensors). This coordinator picks
which region is due next, so patrols never overlap on the single shared drone. Regions that are
due at the same time are ordered by ``priority``. A region that is already overdue is not starved:
selection is by due time first.
"""
from __future__ import annotations

from collections.abc import Sequence
from dataclasses import dataclass, field
from datetime import datetime

from aerosentinel.autonomy.mock_drone import MockDrone
from aerosentinel.autonomy.scheduler import MissionScheduler, PatrolBatteryError, PatrolResult
from aerosentinel.geosim.world import World


@dataclass
class RegionJob:
    scheduler: MissionScheduler
    priority: int = 0
    world: World | None = None
    failures: int = field(default=0, init=False)

    def __post_init__(self) -> None:
        if not isinstance(self.priority, int) or isinstance(self.priority, bool):
            raise ValueError("priority must be an integer")
        if self.world is not None and not isinstance(self.scheduler.drone, MockDrone):
            raise ValueError("region-specific worlds require a MockDrone")


class MultiRegionScheduler:
    def __init__(self, jobs: Sequence[RegionJob], *, max_consecutive_failures: int = 3) -> None:
        if not jobs:
            raise ValueError("at least one region is required")
        drones = {id(j.scheduler.drone) for j in jobs}
        clocks = {id(j.scheduler.clock) for j in jobs}
        if len(drones) != 1 or len(clocks) != 1:
            raise ValueError("all regions must share one drone and one clock")
        docks = {
            (j.scheduler.dock_position.lat, j.scheduler.dock_position.lon, j.scheduler.dock_position.alt_m)
            for j in jobs
        }
        if len(docks) != 1:
            raise ValueError("all regions must share one dock position")
        drone = jobs[0].scheduler.drone
        if isinstance(drone, MockDrone) and drone.clock is not jobs[0].scheduler.clock:
            raise ValueError("the MockDrone and schedulers must share one clock")
        ids = [j.scheduler.zones.region_id for j in jobs]
        if len(set(ids)) != len(ids):
            raise ValueError("region ids must be unique")
        if max_consecutive_failures < 1:
            raise ValueError("max_consecutive_failures must be at least 1")
        self.jobs, self.max_failures = list(jobs), max_consecutive_failures
        self._default_world = drone.world if isinstance(drone, MockDrone) else None
        self.errors: list[tuple[str, Exception]] = []     # (region_id, error) for every failed patrol

    def _eligible(self) -> list[RegionJob]:
        return [j for j in self.jobs if j.failures < self.max_failures]

    def next_job(self) -> RegionJob | None:
        jobs = self._eligible()
        return min(jobs, key=lambda j: (j.scheduler.next_start, -j.priority), default=None)

    def run_next(self) -> PatrolResult | None:
        """Run the next due patrol. A region that cannot fly (e.g. battery) is recharged once and
        retried; repeated failure parks that region instead of blocking the others."""
        job = self.next_job()
        if job is None:
            return None
        sched = job.scheduler
        if isinstance(sched.drone, MockDrone):
            if job.world is not None:
                sched.drone.world = job.world
            elif self._default_world is not None:
                sched.drone.world = self._default_world
        try:
            try:
                result = sched.run_patrol()
            except PatrolBatteryError:
                if not isinstance(sched.drone, MockDrone):
                    raise
                sched.dock_sim.recharge(sched.drone)
                result = sched.run_patrol()
        except Exception:
            job.failures += 1
            # Push the region back one interval so a failing region does not monopolise the drone.
            sched.defer_until(max(sched.next_start, sched.clock.now()) + sched.interval)
            raise
        job.failures = 0
        return result

    def run_until(self, end: datetime, *, max_patrols: int = 10_000) -> list[PatrolResult]:
        if end.tzinfo is None or end.utcoffset() is None:
            raise ValueError("end must be timezone-aware")
        if max_patrols < 1:
            raise ValueError("max_patrols must be positive")
        results: list[PatrolResult] = []
        while len(results) < max_patrols:
            job = self.next_job()
            if job is None or job.scheduler.next_start >= end:
                break
            try:
                result = self.run_next()
            except Exception as exc:  # noqa: BLE001 - recorded, and the job is backed off
                self.errors.append((job.scheduler.zones.region_id, exc))
                continue
            if result is not None:
                results.append(result)
        return results
