"""Fly seeded hazard scenarios in Unreal and record a labelled training dataset.

Without ``--images`` nothing is rendered and only sensor values are kept, which is all the risk models
need. With it, RGB and thermal frames are saved with their boxes and masks for the detection models.

Each scenario is a living world: its weather evolves, and hazards follow from it. A scripted pilot visits
the sites from before their onset until after their peak. It reads them from the ground truth: this
produces training data, and is not an example of autonomy (``autonomy.train_patrol`` is).

With ``--drones``, several drones record the same world at the same time. Each starts in a region of its
own and has a pilot of its own, and its records are filed under its own drone ID.
"""
from __future__ import annotations

import argparse
import json
import math
import random
import shutil
import time
from collections import Counter
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import numpy as np

from aerosentinel.autonomy.unreal_bridge import UnrealAgentBridge, UnrealAgentObservation
from aerosentinel.autonomy.unreal_launch import running_simulation

_CRUISE_CM_S = 1_400.0
_REACH_CM = 75_000.0  # the simulation keeps a drone within 800 m of its dock, along each axis
_MINIMUM_FREE_GB = 3.0
_LONGEST_TRIP_S = 100.0
_WORLDS_PER_RUN = 10  # to choose from, when pictures are taken


_LABELS = "aero.labels/4"  # written by the simulation into every recording
# No risk model forecasts these, so hovering over them would teach it nothing.
_NOT_FORECAST = ("Earthquake", "StormDamage", "Avalanche")


def within_reach(site: Any, home: Any) -> bool:
    return max(abs(site[0] - home[0]), abs(site[1] - home[1])) < _REACH_CM


def hazard_sites(observation: UnrealAgentObservation, rng: random.Random, *, skip: tuple[str, ...] = ()) -> list[np.ndarray]:
    """Origins, in world centimetres, of the hazards a drone at its dock can reach, topped up to three with quiet places."""
    sites = [np.array(hazard["at"], dtype=float) for hazard in observation.world["hazards"]
             if hazard["type"] not in skip and within_reach(hazard["at"], observation.position)]
    while len(sites) < 3:
        x, y, z = observation.position
        sites.append(np.array([x + rng.uniform(-40_000, 40_000), y + rng.uniform(-40_000, 40_000), z]))
    return sites


def balanced_seeds(plans: list[dict[str, Any]], count: int) -> list[int]:
    """Worlds in which, together, every type of hazard happens about equally often."""
    left, chosen = {int(plan["seed"]): [int(hazard[0]) for hazard in plan["hazards"]] for plan in plans}, []
    seen: Counter[int] = Counter()
    while left and len(chosen) < count:
        seed = max(left, key=lambda s: (sum(1 / (1 + seen[kind]) for kind in set(left[s])), -s))
        seen.update(left.pop(seed))
        chosen.append(seed)
    return sorted(chosen)


def picture_site(
    observation: UnrealAgentObservation, rng: random.Random, visits: Counter[str], home: Any = None
) -> tuple[np.ndarray, str | None]:
    """The least photographed hazard that is going on, or now and then a place where nothing happens."""
    going_on = [hazard for hazard in observation.world["hazards"]
                if hazard["severity"] > 0.15 and (home is None or within_reach(hazard["at"], home))]
    if not going_on or rng.random() < 0.15:
        x, y, z = observation.position
        return np.array([x + rng.uniform(-15_000, 15_000), y + rng.uniform(-15_000, 15_000), z - 5_000]), None
    here = np.array(observation.position)
    hazard = min(going_on, key=lambda h: (visits[h["id"]], float(np.linalg.norm(np.array(h["at"]) - here))))
    return np.array(hazard["at"], dtype=float), hazard["id"]


def orbit_command(
    observation: UnrealAgentObservation, site: np.ndarray, radius_cm: float, height_cm: float
) -> tuple[float, float, float, float]:
    """Heading-frame velocity and yaw rate that circle ``site`` while the camera keeps facing it. Radius 0 hovers over it."""
    position = np.array(observation.position)
    to_site = site - position
    distance = float(np.hypot(to_site[0], to_site[1]))
    inward = to_site[:2] / max(distance, 1.0)
    tangent = np.array([-inward[1], inward[0]])
    approach = float(np.clip((distance - radius_cm) / 3_000.0, -1.0, 1.0))
    circling = 0.6 * (1.0 - abs(approach)) if radius_cm else 0.0
    velocity = _CRUISE_CM_S * (approach * inward + circling * tangent)

    ground_m, ahead_m = observation.values[19], observation.values[20]
    climb = float(np.clip(site[2] + height_cm - position[2], -500.0, 700.0))
    if ground_m < 25.0:  # rise with the hillside, however low the site is
        climb = 700.0
        velocity = velocity * 0.35
    elif ground_m < 35.0:
        climb = max(climb, 0.0)
    if ahead_m < 30.0:
        climb = 900.0
        velocity = velocity * 0.2

    yaw = math.radians(observation.yaw)
    cosine, sine = math.cos(yaw), math.sin(yaw)
    bearing = math.degrees(math.atan2(to_site[1], to_site[0]))
    turn = (bearing - observation.yaw + 180.0) % 360.0 - 180.0 if distance > 1_000.0 else 0.0
    return (
        float(cosine * velocity[0] + sine * velocity[1]),
        float(cosine * velocity[1] - sine * velocity[0]),
        climb,
        float(np.clip(2.0 * turn, -90.0, 90.0)),
    )


@dataclass
class SitePilot:
    """Flies one drone from site to site.

    Hazards are only 8 to 40 m across, so readings of one need the drone directly over it (``hover``).
    Pictures need it at a distance, seeing the hazard from changing directions. Pilots in the same world
    share ``visits``, so that they photograph different hazards.
    """

    sites: list[np.ndarray]
    rng: random.Random
    visits: Counter[str]
    visit_seconds: float
    hover: bool
    home: tuple[float, ...]
    target: np.ndarray = field(init=False)
    subject: str | None = None
    arrived: bool = False
    order: list[int] = field(default_factory=list)
    radius: float = 12_000.0
    height: float = 6_000.0
    leave_at: float = 0.0

    def __post_init__(self) -> None:
        self.target = self.sites[0]

    def command(self, observation: UnrealAgentObservation) -> tuple[float, float, float, float]:
        now, rng = observation.episode_seconds, self.rng
        if not self.hover:
            away = np.linalg.norm(self.target[:2] - np.array(observation.position[:2]))
            if now < self.leave_at and not self.arrived and away < 1.3 * self.radius:
                self.arrived, self.leave_at = True, now + self.visit_seconds  # the way there does not count as the visit
            over = self.subject is not None and not any(
                h["id"] == self.subject and h["severity"] > 0.15 for h in observation.world["hazards"])
            if now >= self.leave_at or over:
                self.target, self.subject = picture_site(observation, rng, self.visits, self.home)
                if self.subject:
                    self.visits[self.subject] += 1
                self.radius = rng.uniform(8_000.0, 18_000.0)
                self.height = max(4_000.0, self.radius * rng.uniform(0.35, 0.65))  # keeps the site in the middle of the picture
                self.arrived, self.leave_at = False, now + (_LONGEST_TRIP_S if self.subject else 20.0)
        elif now >= self.leave_at:
            if not self.order:
                self.order = rng.sample(range(len(self.sites)), len(self.sites))
            self.target = self.sites[self.order.pop()]
            self.radius = 0.0
            self.height = rng.uniform(4_000.0, 8_000.0)
            self.leave_at = now + self.visit_seconds
        return orbit_command(observation, self.target, self.radius, self.height)


def _outcome(observation: UnrealAgentObservation) -> str:
    return "crashed" if observation.crashed else "complete" if observation.battery_pct else "battery empty"


def collect_run(
    bridge: UnrealAgentBridge, seed: int, *, seconds: float, visit_seconds: float, hover: bool = False, drones: int = 1
) -> dict[str, object]:
    """Fly one scenario, filed under its own run ID, and describe how it went.

    The first drone ends it by crashing or running out of battery; any other just stops, and the rest fly on.
    """
    several = {"drones": drones} if drones > 1 else {}
    observation = bridge.reset(seed=seed, new_run=True, living=True, horizon_seconds=seconds, **several)
    run_id = observation.scenario_run_id
    if not run_id:
        raise RuntimeError("Unreal did not report a run ID")
    visits: Counter[str] = Counter()
    pilots = []
    for index, drone in enumerate((observation, *observation.fleet)):
        rng = random.Random(f"{seed}/{index}" if index else seed)
        pilots.append(SitePilot(hazard_sites(drone, rng, skip=_NOT_FORECAST), rng, visits, visit_seconds, hover, drone.position))
    while observation.episode_seconds < seconds and _outcome(observation) == "complete":
        command = pilots[0].command(observation)
        others = [pilot.command(drone) if _outcome(drone) == "complete" else (0.0, 0.0, 0.0, 0.0)
                  for pilot, drone in zip(pilots[1:], observation.fleet, strict=True)]
        observation = bridge.step(*command, **({"fleet": others} if others else {}))
    result: dict[str, object] = {"seed": seed, "run_id": run_id, "seconds": round(observation.episode_seconds, 1),
                                 "outcome": _outcome(observation)}
    if observation.fleet:
        result["others"] = [_outcome(drone) for drone in observation.fleet]
    return result


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--output", type=Path, required=True, help="new or existing dataset folder")
    parser.add_argument("--runs", type=int, default=20, help="number of scenario seeds to fly")
    parser.add_argument("--first-seed", type=int, default=1, help="use a new range to add to an existing dataset; "
                        f"with --images, the scenarios are chosen from the first {_WORLDS_PER_RUN} times --runs seeds")
    parser.add_argument("--seconds", type=float, help="simulated seconds per scenario (default: 1800, or 600 with --images)")
    parser.add_argument("--visit-seconds", type=float,
                        help="time at one hazard site before the next (default: 180, or 45 with --images)")
    parser.add_argument("--drones", type=int, default=1, choices=range(1, 6),
                        help="drones recording each scenario together, each starting in a different region (default: 1)")
    parser.add_argument("--images", action="store_true", help="also render and save labelled camera frames")
    parser.add_argument("--engine", type=Path, help="UE 5.8 folder, if it is not found")
    args = parser.parse_args()
    args.seconds = args.seconds if args.seconds is not None else 600.0 if args.images else 1_800.0
    args.visit_seconds = args.visit_seconds if args.visit_seconds is not None else 45.0 if args.images else 180.0
    if args.runs < 1 or args.seconds <= 0 or args.visit_seconds <= 0 or args.first_seed < 0:
        parser.error("--runs, --seconds and --visit-seconds must be positive and --first-seed not negative")

    records = args.output.resolve()
    if any(f'"{_LABELS}"' not in manifest.read_text(encoding="utf-8") for manifest in records.glob("*/manifest.json")):
        parser.error(f"{records} holds recordings of an older simulation, which cannot be mixed with new ones; "
                     "record under a new name")
    records.mkdir(parents=True, exist_ok=True)
    index = records / "collected.jsonl"
    done = {json.loads(line)["seed"] for line in index.read_text(encoding="utf-8").splitlines()} if index.exists() else set()
    seeds = [seed for seed in range(args.first_seed, args.first_seed + args.runs) if seed not in done]
    if not seeds and not args.images:
        print("Every one of these seeds is already in the dataset; use --first-seed to add more")
        return
    # For the risk model the pilot picks sites at random, so its visits say nothing about when a hazard will start.
    with running_simulation(engine=args.engine, records=records, render=args.images) as simulation:
        bridge = UnrealAgentBridge(
            simulation.bridge_directory, port=simulation.port, timeout_seconds=30.0, free_flight=True
        )
        try:
            if args.images:
                plans: list[dict[str, Any]] = []
                last = args.first_seed + args.runs * _WORLDS_PER_RUN
                for first in range(args.first_seed, last, 200):
                    reply = bridge.reset(seed=0, living=True, horizon_seconds=args.seconds, plan_seeds=(first, min(200, last - first)))
                    plans += reply.plans["plans"]
                seeds = [seed for seed in balanced_seeds(plans, args.runs) if seed not in done]
            for count, seed in enumerate(seeds, 1):
                free_gb = shutil.disk_usage(records).free / 1e9
                if free_gb < _MINIMUM_FREE_GB:
                    print(f"Stopping early: only {free_gb:.1f} GB is free on this drive")
                    break
                started = time.monotonic()
                result = collect_run(bridge, seed, seconds=args.seconds,
                                     visit_seconds=args.visit_seconds, hover=not args.images, drones=args.drones)
                with index.open("a", encoding="utf-8") as stream:
                    stream.write(json.dumps(result) + "\n")
                others = f" (others: {', '.join(result['others'])})" if "others" in result else ""
                print(f"[{count}/{len(seeds)}] seed {seed}: {result['outcome']}{others} after {result['seconds']} simulated s, "
                      f"{time.monotonic() - started:.0f} s", flush=True)
        except KeyboardInterrupt:
            print("Stopped. Run the same command again to continue.")
        finally:
            time.sleep(2.0)  # let Unreal finish the files it has queued
            bridge.close()


if __name__ == "__main__":
    main()
