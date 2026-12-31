"""A fast copy of the living world, in which the patrol agent learns to find and report disasters.

The weather, the ground and the hazards of every world are planned by the Unreal simulation; this module
replays those plans for many drones at once. The agent is never told where or when anything happens. It
gets its instruments, and camera detections that are sometimes missing, misplaced, of the wrong type or
plain wrong, and it keeps what it has seen on a memory map. Every ten seconds it chooses where to fly
and whether to report something.

Positions are metres from the docking station. For simulation only.
"""
from __future__ import annotations

from dataclasses import dataclass
from pathlib import Path
from typing import Any, Protocol

import numpy as np

CLASSES = ("Flood", "ForestFire", "Landslide", "StructuralDamage", "Earthquake", "StormDamage", "Avalanche")
HORIZON_SECONDS = 900.0
DECISION_SECONDS = 10.0
DECISIONS = int(HORIZON_SECONDS / DECISION_SECONDS)
CELL_M = 80.0
SIDE = 15  # memory-map cells along each edge
HALF = SIDE // 2
CROP = 11  # cells of the map the policy sees around the drone
MOVES = np.array([(x, y) for y in range(-2, 3) for x in range(-2, 3)])  # cells from the drone's own
REPORTS = len(CLASSES) + 1  # 0 reports nothing
MAP_CHANNELS = 7 + len(CLASSES)
CANDIDATE_VALUES = 7  # per class, at the end of the instrument values
VECTOR_SIZE = 18 + CANDIDATE_VALUES * len(CLASSES)

REPORT_WITHIN_M = 120.0
FALSE_REPORT_COST = 0.7
# Seconds a hazard takes to appear, grow, stay and fade, and its full radius in metres, as in the Unreal actors.
_LIFE = np.array([(10, 240, 120, 300), (6, 180, 120, 240), (4, 90, 150, 260), (12, 300, 180, 3000),
                  (8, 30, 40, 240), (5, 35, 90, 300), (3, 28, 150, 260)], dtype=float)
_RADIUS_M = np.array([140, 150, 70, 18, 200, 55, 70], dtype=float)
# What a detector plausibly takes each class for when it gets the type wrong.
_CONFUSED_WITH = np.array([2, 4, 6, 4, 3, 2, 2])
_LOOKALIKES = 14
_VIEW_M = 100.0
_SMOKE_REACH, _SHAKING_REACH = 2.2, 3.0


@dataclass(frozen=True)
class Worlds:
    """Plans of many worlds on the same terrain."""

    seeds: np.ndarray  # (worlds,)
    timeline: np.ndarray  # (worlds, decisions, 9): rain, wind, temperature, visibility, cloud, soil, fuel, snow, river
    hazards: np.ndarray  # (worlds, 5, 6): class or -1, x, y, z, start second, severity
    hours: np.ndarray  # (worlds,): hour of the day at the start
    survey: np.ndarray  # (961, 6): ground height, slope, hollow depth, trees, built, valid
    home: np.ndarray  # (3,): world centimetres of the origin

    @classmethod
    def from_replies(cls, replies: list[dict[str, Any]], home: tuple[float, ...]) -> Worlds:
        plans = [plan for reply in replies for plan in reply["plans"]]
        hazards = np.full((len(plans), 5, 6), -1.0)
        for index, plan in enumerate(plans):
            for slot, (kind, x, y, z, start, severity) in enumerate(plan["hazards"]):
                hazards[index, slot] = (kind, (x - home[0]) / 100, (y - home[1]) / 100, (z - home[2]) / 100, start, severity)
        return cls(
            seeds=np.array([plan["seed"] for plan in plans]),
            timeline=np.array([plan["timeline"] for plan in plans], dtype=float),
            hazards=hazards,
            hours=np.array([plan["start_hour"] for plan in plans], dtype=float),
            survey=np.array(replies[0]["survey"], dtype=float),
            home=np.array(home, dtype=float),
        )

    def save(self, path: Path) -> None:
        path.parent.mkdir(parents=True, exist_ok=True)
        np.savez_compressed(path, **self.__dict__)

    @classmethod
    def load(cls, path: Path) -> Worlds:
        with np.load(path) as data:
            return cls(**{name: data[name] for name in data.files})

    def terrain(self) -> np.ndarray:
        """Slope, hollow depth, trees and buildings of each memory-map cell, scaled for the policy: (4, SIDE, SIDE)."""
        grid = self.survey.reshape(31, 31, 6)
        layers = np.zeros((4, SIDE, SIDE), dtype=np.float32)
        for row in range(SIDE):
            for column in range(SIDE):
                near = grid[2 * row:2 * row + 3, 2 * column:2 * column + 3]
                near = near[near[..., 5] > 0]
                if len(near):
                    layers[:, row, column] = (near[:, 1].max(), np.clip(near[:, 2].max() / 10, -1, 3),
                                              near[:, 3].mean() / 10, near[:, 4].max())
        return layers

    def ground_m(self, points: np.ndarray) -> np.ndarray:
        """Height of the ground above the origin at (n, 2) points, between the surveyed heights."""
        heights = (self.survey[:, 0].reshape(31, 31) - self.home[2]) / 100
        place = np.clip(points / 40.0 + 15, 0, 29.999)
        whole = place.astype(int)
        fx, fy = (place - whole).T
        x, y = whole.T
        return ((heights[y, x] * (1 - fx) + heights[y, x + 1] * fx) * (1 - fy)
                + (heights[y + 1, x] * (1 - fx) + heights[y + 1, x + 1] * fx) * fy)


class Vehicle(Protocol):
    """Something real to fly instead of the simple model: the drone in the Unreal simulation."""

    def reset(self, seed: int) -> None: ...
    def fly(self, goal: np.ndarray) -> tuple[np.ndarray, bool]: ...
    def instruments(self) -> dict[str, float]: ...


def life_stage(kind: np.ndarray, elapsed: np.ndarray) -> tuple[np.ndarray, np.ndarray]:
    """How far a hazard has grown (0 to 1) and how much of it can still be seen, after ``elapsed`` seconds."""
    appear, grow, stay, fade = np.moveaxis(_LIFE[kind], -1, 0)
    growth = np.clip(elapsed / appear, 0, 1) * 0.05 + np.clip((elapsed - appear) / grow, 0, 1) * 0.95
    left = np.clip(1 - (elapsed - appear - grow - stay) / fade, 0, 1)
    return growth * left, growth * np.clip(left / 0.12, 0, 1)


class PatrolWorld:
    """``count`` drones patrolling worlds side by side. Finished episodes restart by themselves unless ``worlds_once``."""

    def __init__(self, worlds: Worlds, count: int, *, seed: int = 0, vehicle: Vehicle | None = None,
                 worlds_once: bool = False) -> None:
        if vehicle is not None and count != 1:
            raise ValueError("A vehicle flies one episode at a time")
        self.worlds, self.count, self.vehicle, self.worlds_once = worlds, count, vehicle, worlds_once
        self.rng = np.random.default_rng(seed)
        self.terrain = worlds.terrain()
        axis = (np.arange(SIDE) - HALF) * CELL_M
        self.cells = np.stack(np.meshgrid(axis, axis), axis=-1)  # [row, column] -> x, y
        self.false_report_cost = FALSE_REPORT_COST
        self.look_reward = 0.0  # per stale map cell looked at; only a help while learning, never part of a score
        self._next = 0
        self._best: tuple[np.ndarray, ...] | None = None
        n = count
        self.world = np.zeros(n, dtype=int)
        self.time = np.zeros(n, dtype=int)
        self.position = np.zeros((n, 2))
        self.unseen = np.zeros((n, SIDE, SIDE))
        self.evidence = np.zeros((n, len(CLASSES), SIDE, SIDE), dtype=np.float32)
        self.hits = np.zeros_like(self.evidence)
        self.where = np.zeros((*self.evidence.shape, 2), dtype=np.float32)
        self.reported = np.zeros_like(self.evidence)
        self.found = np.zeros((n, 5), dtype=bool)
        self.lookalikes = np.zeros((n, _LOOKALIKES, 3))
        self.sums = np.zeros((n, 3))  # rain so far, warmth so far, strongest shaking
        self.senses = np.zeros((n, 6))
        self.tally = np.zeros((n, 5))  # reported right, false, missed, seconds to report, crashes
        self.returns = np.zeros(n)
        self.finished: list[dict[str, Any]] = []
        self._start(np.arange(n))

    # ---- episodes

    def _start(self, which: np.ndarray) -> None:
        if not len(which):
            return
        if self.worlds_once:
            self.world[which] = (self._next + np.arange(len(which))) % len(self.worlds.seeds)
            self._next += len(which)
        else:
            self.world[which] = self.rng.integers(len(self.worlds.seeds), size=len(which))
        for array in (self.time, self.position, self.evidence, self.hits, self.where, self.reported, self.found,
                      self.sums, self.tally, self.returns):
            array[which] = 0
        self.unseen[which] = 300.0
        for index in which:
            # Rocks, roofs and shadows that look like a hazard belong to the world, so they repeat their mistakes.
            fixed = np.random.default_rng(int(self.worlds.seeds[self.world[index]]) + 77)
            angle, distance = fixed.uniform(0, 2 * np.pi, _LOOKALIKES), 560 * np.sqrt(fixed.uniform(0, 1, _LOOKALIKES))
            self.lookalikes[index] = np.stack(
                (fixed.integers(len(CLASSES), size=_LOOKALIKES), distance * np.cos(angle), distance * np.sin(angle)), axis=1)
        if self.vehicle is not None:
            self.vehicle.reset(int(self.worlds.seeds[self.world[0]]))
        self._look(which, self.position[which])

    def _hazards(self, which: np.ndarray) -> tuple[np.ndarray, ...]:
        rows = self.worlds.hazards[self.world[which]]
        kind = rows[..., 0].astype(int)
        elapsed = np.where(kind >= 0, self.time[which, None] * DECISION_SECONDS - rows[..., 4], -1.0)
        growth, visible = life_stage(np.maximum(kind, 0), np.maximum(elapsed, 0))
        started = elapsed > 0
        return kind, rows[..., 1:3], growth * rows[..., 5] * started, visible * rows[..., 5] * started, elapsed

    def _look(self, which: np.ndarray, before: np.ndarray) -> np.ndarray:
        """Read the instruments and the camera along the leg just flown. Returns how much stale ground was seen."""
        self._best = None
        here = self.position[which]
        weather = self.worlds.timeline[self.world[which], np.minimum(self.time[which], DECISIONS - 1)]
        kind, at, severity, visible, _ = self._hazards(which)
        rng, n = self.rng, len(which)

        away = np.linalg.norm(at - here[:, None], axis=-1)
        grown = _RADIUS_M[np.maximum(kind, 0)] * np.sqrt(np.clip(severity, 0, 1))
        near = lambda k, reach: ((kind == k) * severity * np.clip(1 - away / np.maximum(grown * reach, 1), 0, 1)).sum(1)  # noqa: E731
        if self.vehicle is not None:
            reading = self.vehicle.instruments()
            self.senses[which] = [[reading.get(name, 0.0) for name in
                                   ("pm25", "rain_mm_h", "seismic", "soil", "water_cm", "temperature_c")]]
        else:
            self.senses[which] = np.stack((
                9 + 850 * near(1, _SMOKE_REACH) + rng.normal(0, 1, n), np.maximum(weather[:, 0] + rng.normal(0, 0.5, n), 0),
                np.clip(near(4, _SHAKING_REACH) + rng.normal(0, 0.02, n), 0, 1), np.clip(weather[:, 5] + rng.normal(0, 0.04, n), 0, 1),
                np.maximum(400 * near(0, 1.0) + rng.normal(0, 2, n), 0), weather[:, 2] + rng.normal(0, 0.4, n)), axis=1)
        self.sums[which, 0] += self.senses[which, 1] / 90
        self.sums[which, 1] += self.senses[which, 5] / 25 / 90
        self.sums[which, 2] = np.maximum(self.sums[which, 2] * 0.98, self.senses[which, 2])

        leg = here - before
        length = np.maximum((leg ** 2).sum(-1), 1e-6)

        def off_track(points: np.ndarray) -> np.ndarray:
            along = np.clip(((points - before[:, None]) * leg[:, None]).sum(-1) / length[:, None], 0, 1)
            return np.linalg.norm(points - before[:, None] - along[..., None] * leg[:, None], axis=-1)

        clear = np.clip(weather[:, 3] / 1500, 0.35, 1.0)
        reach = _VIEW_M * np.sqrt(clear)
        seen = off_track(np.broadcast_to(self.cells.reshape(1, -1, 2), (n, SIDE * SIDE, 2))) < reach[:, None]
        seen = seen.reshape(n, SIDE, SIDE)
        fresh = (np.minimum(self.unseen[which], 300) / 300 * seen).sum((1, 2))
        self.unseen[which] = np.where(seen, 0.0, self.unseen[which] + DECISION_SECONDS)
        rows, y, x = np.nonzero(seen)
        self.evidence[which[rows], :, y, x] *= 0.88

        # Real hazards: often seen, sometimes taken for something else. Lookalikes: weaker, and less often.
        real = (off_track(at) < reach[:, None] + 0.3 * grown) & (
            rng.random(kind.shape) < 0.8 * np.clip(visible / 0.35, 0, 1) * clear[:, None])
        self._remember(which, real, np.where(rng.random(kind.shape) < 0.1, _CONFUSED_WITH[np.maximum(kind, 0)], kind),
                       at, rng.beta(6, 3, kind.shape))
        fakes = self.lookalikes[which]
        wrong = (off_track(fakes[..., 1:]) < reach[:, None]) & (rng.random(fakes.shape[:2]) < 0.3)
        self._remember(which, wrong, fakes[..., 0].astype(int), fakes[..., 1:], rng.beta(3, 4, fakes.shape[:2]))
        return fresh

    def _remember(self, which: np.ndarray, noticed: np.ndarray, kind: np.ndarray, at: np.ndarray, confidence: np.ndarray) -> None:
        rows, slots = np.nonzero(noticed)
        if not len(rows):
            return
        places = at[rows, slots] + self.rng.normal(0, 20, (len(rows), 2))
        column, row = np.clip(np.rint(places / CELL_M) + HALF, 0, SIDE - 1).astype(int).T
        index = (which[rows], kind[rows, slots], row, column)
        weight = confidence[rows, slots]
        total = self.evidence[index] + weight
        self.where[index] += (places - self.where[index]) * (weight / total)[:, None]
        np.add.at(self.evidence, index, weight)
        np.add.at(self.hits, index, 1)

    def candidates(self) -> tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
        """For each class the likeliest hazard not reported yet: strength, sightings, place, seconds since it was in view."""
        if self._best is not None:
            return self._best
        # The map is nearly empty, so only the cells with evidence are worked on.
        n, kinds = self.count, len(CLASSES)
        strength, hits, best = np.zeros((n, kinds)), np.zeros((n, kinds)), np.zeros((n, kinds), dtype=int)
        noted = np.nonzero((self.evidence > 0) & (self.reported == 0))
        env, kind, row, column = noted
        if len(env):
            near = np.zeros((2, n * kinds, SIDE + 2, SIDE + 2), dtype=np.float32)
            flat = env * kinds + kind
            for dy in (0, 1, 2):
                for dx in (0, 1, 2):
                    near[0, flat, row + dy, column + dx] += self.evidence[noted]
                    near[1, flat, row + dy, column + dx] += self.hits[noted]
            total = near[0, flat, row + 1, column + 1] + 0.01 * self.evidence[noted]
            order = np.argsort(total, kind="stable")  # the strongest is written last, so it stays
            env, kind, row, column, flat = (part[order] for part in (env, kind, row, column, flat))
            strength[env, kind] = total[order]
            hits[env, kind] = near[1, flat, row + 1, column + 1]
            best[env, kind] = row * SIDE + column
        rows, columns = np.divmod(best, SIDE)
        everyone, each = np.arange(n)[:, None], np.arange(kinds)[None]
        self._best = strength, hits, self.where[everyone, each, rows, columns], self.unseen[everyone, rows, columns]
        return self._best

    # ---- what the policy sees

    def observe(self) -> tuple[np.ndarray, np.ndarray, np.ndarray]:
        """Map around the drone, instrument and candidate values, and which reports are possible."""
        n = self.count
        strength, hits, place, age = self.candidates()
        maps = np.zeros((n, MAP_CHANNELS, SIDE + CROP - 1, SIDE + CROP - 1), dtype=np.float32)
        inner = slice(CROP // 2, CROP // 2 + SIDE)
        maps[:, 0, inner, inner] = 1
        maps[:, 1, inner, inner] = np.minimum(self.unseen, 600) / 300
        maps[:, 2:6, inner, inner] = self.terrain
        maps[:, 6, inner, inner] = self.reported.max(1)
        maps[:, 7:, inner, inner] = np.minimum(self.evidence, 4) / 2
        column, row = self._cell().T
        rows = row[:, None] + np.arange(CROP)
        columns = column[:, None] + np.arange(CROP)
        crop = maps[np.arange(n)[:, None, None], :, rows[:, :, None], columns[:, None, :]].transpose(0, 3, 1, 2)

        weather = self.worlds.timeline[self.world, np.minimum(self.time, DECISIONS - 1)]
        hour = (self.worlds.hours[self.world] + self.time * DECISION_SECONDS * 6 / HORIZON_SECONDS) / 24 * 2 * np.pi
        senses = self.senses
        vector = np.column_stack((
            self.time / DECISIONS, self.position / 560, np.sin(hour), np.cos(hour),
            np.log1p(np.maximum(senses[:, 0], 0)) / 5, senses[:, 1] / 20, senses[:, 2] * 3, senses[:, 3], np.log1p(np.maximum(senses[:, 4], 0)) / 5,
            senses[:, 5] / 25, weather[:, 1] / 10, weather[:, 3] / 25000, weather[:, 4], self.sums[:, 0] / 10, self.sums[:, 1],
            self.sums[:, 2] * 3, self.tally[:, 0] / 3,
            np.concatenate((np.stack((
                np.minimum(strength, 4) / 2, np.minimum(hits, 8) / 4,
                np.where(strength > 0, strength / np.maximum(hits, 1), 0),
                np.where(strength > 0, np.linalg.norm(place - self.position[:, None], axis=-1) / 560, 2),
                np.minimum(age, 600) / 300 * (strength > 0),
            ), axis=-1), (place - self.position[:, None]) / 560 * (strength > 0)[..., None]), axis=-1).reshape(n, -1),
        )).astype(np.float32)
        possible = np.concatenate((np.ones((n, 1), dtype=bool), strength > 0), axis=1)
        return crop.astype(np.float32), vector, possible

    def _cell(self) -> np.ndarray:
        return np.clip(np.rint(self.position / CELL_M) + HALF, 0, SIDE - 1).astype(int)

    # ---- acting

    def step(self, move: np.ndarray, report: np.ndarray) -> tuple[np.ndarray, np.ndarray]:
        """Report, fly for ten seconds, and look around. Returns rewards and which episodes ended."""
        everyone = np.arange(self.count)
        reward = np.zeros(self.count)
        self._report(np.asarray(report), reward)

        goal = np.clip(self._cell() + MOVES[np.asarray(move)] - HALF, -HALF, HALF) * CELL_M
        before = self.position.copy()
        crashed = np.zeros(self.count, dtype=bool)
        if self.vehicle is not None:
            self.position[0], crashed[0] = self.vehicle.fly(goal[0])
        else:
            # Measured from the trained flight policy: it covers most of a short leg and about 100 m of a long one.
            leg = goal - before
            distance = np.maximum(np.linalg.norm(leg, axis=1), 1e-6)
            flown = np.minimum(0.85 * distance, 100) * self.rng.uniform(0.75, 1.15, self.count)
            # It climbs only some 5.5 m/s, so a steep slope ahead takes longer.
            ahead = before + leg / distance[:, None] * flown[:, None]
            rise = self.worlds.ground_m(ahead) - self.worlds.ground_m(before)
            flown *= np.clip(5.5 * DECISION_SECONDS / np.maximum(rise, 1), 0.3, 1)
            self.position += leg / distance[:, None] * flown[:, None] + self.rng.normal(0, 8, (self.count, 2))
        self.time += 1
        reward += self.look_reward * self._look(everyone, before)

        kind, _, _, _, elapsed = self._hazards(everyone)
        ended = (self.time >= DECISIONS) | crashed
        over = (kind >= 0) & ~self.found & (elapsed > 0) & (ended[:, None] | (elapsed >= self._lasts(kind)))
        self.found |= over
        reward -= 0.6 * over.sum(1) + 2.0 * crashed
        self.tally[:, 2] += over.sum(1)
        self.tally[:, 4] += crashed
        self.returns += reward
        for index in np.nonzero(ended)[0]:
            right, false, missed, seconds, crash = self.tally[index]
            self.finished.append({"seed": int(self.worlds.seeds[self.world[index]]), "return": float(self.returns[index]),
                                  "reported": int(right), "false_reports": int(false), "missed": int(missed),
                                  "seconds_to_report": float(seconds), "crashed": bool(crash)})
        if not self.worlds_once or self._next < len(self.worlds.seeds):
            self._start(np.nonzero(ended)[0])
        return reward, ended

    @staticmethod
    def _lasts(kind: np.ndarray) -> np.ndarray:
        life = _LIFE[np.maximum(kind, 0)]
        return life[..., :3].sum(-1) + 0.9 * life[..., 3]

    def _report(self, report: np.ndarray, reward: np.ndarray) -> None:
        which = np.nonzero(report)[0]
        if not len(which):
            return
        strength, _, place, _ = self.candidates()
        chosen = report[which] - 1
        valid = strength[which, chosen] > 0
        which, chosen = which[valid], chosen[valid]
        spot = place[which, chosen]
        kind, at, _, _, elapsed = self._hazards(which)
        fits = ((kind == chosen[:, None]) & (elapsed > 0) & (elapsed < self._lasts(kind))
                & (np.linalg.norm(at - spot[:, None], axis=-1) < REPORT_WITHIN_M))
        new = fits & ~self.found[which]
        right = new.any(1)
        slot = new.argmax(1)
        delay = elapsed[np.arange(len(which)), slot]
        self.found[which[right], slot[right]] = True
        reward[which[right]] += 0.4 + 0.6 * np.exp(-delay[right] / 240)
        repeat = ~right & fits.any(1)
        false = ~right & ~repeat
        reward[which[repeat]] -= 0.1
        reward[which[false]] -= self.false_report_cost
        self.tally[which[right], 0] += 1
        self.tally[which[right], 3] += delay[right]
        self.tally[which[false], 1] += 1
        # Reported once is reported: the same sighting is not offered again nearby.
        near = np.linalg.norm(self.cells[None] - spot[:, None, None], axis=-1) < 170
        self._best = None
        self.reported[which, chosen] = np.maximum(self.reported[which, chosen], near)


class SweepPilot:
    """The yardstick: fly lanes over the whole area, and report whatever has been seen clearly enough, often enough."""

    def __init__(self, strength: float, sightings: int) -> None:
        self.strength, self.sightings = strength, sightings
        lanes = [(x if row % 4 == 1 else -x, row - HALF) for row in range(1, SIDE, 2) for x in range(-HALF + 1, HALF, 2)]
        self.route = np.array([point for point in lanes if np.hypot(*point) <= HALF + 0.5])

    def __call__(self, env: PatrolWorld) -> tuple[np.ndarray, np.ndarray]:
        if not hasattr(self, "leg") or len(self.leg) != env.count:
            self.leg = np.zeros(env.count, dtype=int)
        self.leg[env.time == 0] = 0
        cell = env._cell() - HALF
        self.leg += np.abs(self.route[self.leg % len(self.route)] - cell).max(1) == 0
        step = np.clip(self.route[self.leg % len(self.route)] - cell, -2, 2)
        strength, hits, _, _ = env.candidates()
        sure = np.where((strength >= self.strength) & (hits >= self.sightings), strength, 0)
        return (step[:, 1] + 2) * 5 + step[:, 0] + 2, np.where(sure.max(1) > 0, sure.argmax(1) + 1, 0)


def summarise(episodes: list[dict[str, Any]]) -> dict[str, float]:
    """Scores over a set of episodes."""
    right = sum(e["reported"] for e in episodes)
    false = sum(e["false_reports"] for e in episodes)
    missed = sum(e["missed"] for e in episodes)
    return {
        "episodes": len(episodes),
        "mean_return": round(sum(e["return"] for e in episodes) / max(len(episodes), 1), 3),
        "hazards": right + missed,
        "found_share": round(right / max(right + missed, 1), 3),
        "report_precision": round(right / max(right + false, 1), 3),
        "false_reports_per_patrol": round(false / max(len(episodes), 1), 2),
        "mean_seconds_to_report": round(sum(e["seconds_to_report"] for e in episodes) / max(right, 1), 1),
        "crashes": sum(e["crashed"] for e in episodes),
    }
