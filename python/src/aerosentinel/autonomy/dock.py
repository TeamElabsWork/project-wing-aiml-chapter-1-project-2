"""C2: dock & battery simulator. Decides readiness and charge duration."""
from __future__ import annotations

import math
from dataclasses import dataclass
from datetime import timedelta

from aerosentinel.autonomy.mock_drone import MockDrone


@dataclass
class BatteryHealth:
    """Capacity fade from charge cycling. One cycle is 100% of discharge, so a drone that
    always lands at 60% accrues 0.4 cycles per patrol."""

    fade_pct_per_100_cycles: float = 2.0
    min_capacity_pct: float = 60.0
    cycles: float = 0.0

    def __post_init__(self) -> None:
        if (
            not math.isfinite(self.fade_pct_per_100_cycles)
            or not math.isfinite(self.cycles)
            or self.fade_pct_per_100_cycles < 0
            or self.cycles < 0
        ):
            raise ValueError("fade and cycles must be finite and non-negative")
        if not math.isfinite(self.min_capacity_pct) or not 0 < self.min_capacity_pct <= 100:
            raise ValueError("min_capacity_pct must be in (0, 100]")

    @property
    def capacity_pct(self) -> float:
        return max(self.min_capacity_pct, 100.0 - self.fade_pct_per_100_cycles * self.cycles / 100.0)


@dataclass
class DockSimulator:
    charge_pct_per_min: float = 2.0
    ready_pct: float = 95.0
    health: BatteryHealth | None = None      # None keeps the original ideal-battery behaviour

    def __post_init__(self) -> None:
        if not math.isfinite(self.charge_pct_per_min) or self.charge_pct_per_min <= 0:
            raise ValueError("charge_pct_per_min must be finite and positive")
        if not math.isfinite(self.ready_pct) or not 0 <= self.ready_pct <= 100:
            raise ValueError("ready_pct must be between 0 and 100")

    def is_ready(self, battery_pct: float) -> bool:
        if not math.isfinite(battery_pct) or not 0 <= battery_pct <= 100:
            raise ValueError("battery_pct must be finite and between 0 and 100")
        ready = self.ready_pct if self.health is None else min(self.ready_pct, self.health.capacity_pct)
        return battery_pct >= ready

    def recharge(self, drone: MockDrone) -> timedelta:
        """Charge the mock drone to full; advances the sim clock. Returns time spent."""
        capacity = 100.0 if self.health is None else self.health.capacity_pct
        current = drone.battery_level()
        if current > capacity:
            raise ValueError("battery level exceeds the configured degraded capacity")
        need = max(0.0, capacity - current)
        if self.health is not None:
            self.health.cycles += need / 100.0
        dt = timedelta(minutes=need / self.charge_pct_per_min)
        drone.clock.advance(dt)
        drone._charge(need)
        return dt
