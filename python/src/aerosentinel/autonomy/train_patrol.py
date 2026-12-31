"""Teach a patrol agent to find and report disasters, and examine it in the Unreal simulation.

    python -m aerosentinel.autonomy.train_patrol train --output runs/patrol/main
    python -m aerosentinel.autonomy.train_patrol evaluate runs/patrol/main.pt --flight runs/flight/a-best.pt

Training replays worlds planned by Unreal in a fast copy (see ``patrol_env``). The examination flies the
real simulated drone with the trained flight policy, reads the simulated instruments, and uses worlds the
agent has never met. In both, camera detections are simulated with a detector's typical mistakes.
"""
from __future__ import annotations

import argparse
import dataclasses
import json
import time
from pathlib import Path
from typing import Any

import numpy as np
import torch
from torch import nn

from aerosentinel.autonomy.patrol_env import (
    CANDIDATE_VALUES,
    CLASSES,
    CROP,
    DECISION_SECONDS,
    FALSE_REPORT_COST,
    HORIZON_SECONDS,
    MAP_CHANNELS,
    MOVES,
    VECTOR_SIZE,
    PatrolWorld,
    SweepPilot,
    Worlds,
    summarise,
)
from aerosentinel.autonomy.unreal_bridge import UnrealAgentBridge, UnrealAgentObservation
from aerosentinel.autonomy.unreal_launch import running_simulation

TRAINING_SEEDS = (1, 4000)
CHECK_SEEDS = (1_000_000, 200)  # for choosing between versions of the agent
EXAM_FIRST_SEED = 2_000_000  # never used for anything but the final examination
PATROL_HEIGHT_CM = 9_000.0
CLEARANCE_M, CLIMB_M_S = 45.0, 5.0  # kept above the ground ahead; what the drone climbs with something in hand


class PatrolPolicy(nn.Module):
    """Looks at the memory map and the instruments; answers where to fly, what to report, and how well things stand."""

    def __init__(self) -> None:
        super().__init__()
        self.register_buffer("caution", torch.tensor(0.5))
        self.sight = nn.Sequential(
            nn.Conv2d(MAP_CHANNELS, 32, 3, padding=1), nn.ReLU(),
            nn.Conv2d(32, 32, 3, stride=2, padding=1), nn.ReLU(),
            nn.Conv2d(32, 32, 3, stride=2, padding=1), nn.ReLU(), nn.Flatten(),
        )
        size = 32 * ((CROP + 3) // 4) ** 2
        self.body = nn.Sequential(nn.Linear(size + VECTOR_SIZE, 192), nn.ReLU(), nn.Linear(192, 128), nn.ReLU())
        self.move, self.worth = nn.Linear(128, len(MOVES)), nn.Linear(128, 1)
        # One judgement for every type: how convincing its best sighting is, given the type and the situation.
        self.report = nn.Sequential(nn.Linear(CANDIDATE_VALUES + len(CLASSES) + 18, 64), nn.Tanh(), nn.Linear(64, 1))
        for layer in (self.move, self.report[-1]):
            nn.init.normal_(layer.weight, std=0.01)
            nn.init.zeros_(layer.bias)
        with torch.no_grad():
            self.report[-1].bias[:] = -2.0  # start by mostly keeping quiet

    def forward(self, maps: torch.Tensor, vector: torch.Tensor, possible: torch.Tensor) -> tuple[torch.Tensor, ...]:
        features = self.body(torch.cat((self.sight(maps), vector), dim=1))
        n, kinds = len(vector), len(CLASSES)
        candidates = torch.cat((vector[:, 18:].view(n, kinds, CANDIDATE_VALUES), torch.eye(kinds).expand(n, kinds, kinds),
                                vector[:, None, :18].expand(n, kinds, 18)), dim=2)
        report = torch.cat((torch.zeros(n, 1), self.report(candidates)[..., 0]), dim=1)
        return self.move(features), report.masked_fill(~possible, -1e9), self.worth(features)[:, 0]

    @torch.no_grad()
    def decide(self, env: PatrolWorld) -> tuple[np.ndarray, np.ndarray]:
        """The best move, and the best report if the wish to report is at least ``caution``."""
        move, report, _ = self(*(torch.as_tensor(part) for part in env.observe()))
        wish = 1 - report.softmax(1)[:, 0]
        return move.argmax(1).numpy(), torch.where(wish >= self.caution, report[:, 1:].argmax(1) + 1, 0).numpy()


def fly_patrols(worlds: Worlds, pilot: Any, *, seed: int = 0) -> list[dict[str, Any]]:
    """Fly every world once in the fast copy."""
    env = PatrolWorld(worlds, len(worlds.seeds), seed=seed, worlds_once=True)
    while len(env.finished) < len(worlds.seeds):
        env.step(*pilot(env))
    return env.finished


def tune_sweep(worlds: Worlds) -> SweepPilot:
    """Give the yardstick its best reporting threshold, so that beating it means something."""
    options = [(strength, sightings) for strength in (0.4, 0.8, 1.2, 1.6, 2.0) for sightings in (1, 2, 3, 4)]
    return SweepPilot(*max(options, key=lambda o: summarise(fly_patrols(worlds, SweepPilot(*o)))["mean_return"]))


def fetch_worlds(path: Path, engine: Path | None) -> tuple[Worlds, Worlds]:
    """Worlds for training and for checking, planned by Unreal once and kept next to the results."""
    check_path = path.with_name(path.stem + "-check.npz")
    if not (path.exists() and check_path.exists()):
        with running_simulation(engine=engine) as simulation:
            bridge = UnrealAgentBridge(simulation.bridge_directory, port=simulation.port, timeout_seconds=120.0)
            try:
                for target, (first, count) in ((path, TRAINING_SEEDS), (check_path, CHECK_SEEDS)):
                    plans_of(bridge, first, count).save(target)
            finally:
                bridge.close()
    return Worlds.load(path), Worlds.load(check_path)


def plans_of(bridge: UnrealAgentBridge, first: int, count: int) -> Worlds:
    replies, home = [], (0.0, 0.0, 0.0)
    for start in range(first, first + count, 200):
        reply = bridge.reset(seed=0, living=True, horizon_seconds=HORIZON_SECONDS, plan_seeds=(start, min(200, first + count - start)))
        replies.append(reply.plans)
        home = reply.position  # type: ignore[assignment]
    return Worlds.from_replies(replies, home)


def train(worlds: Worlds, check: Worlds, output: Path, *, decisions: int, seed: int = 0, count: int = 256, length: int = 45) -> dict[str, Any]:
    """Proximal policy optimisation over many patrols at once. Keeps the version that scores best on ``check``."""
    torch.manual_seed(seed)
    torch.set_num_threads(min(torch.get_num_threads(), 4))  # more only get in each other's way
    np_rng = np.random.default_rng(seed)
    policy = PatrolPolicy()
    optimizer = torch.optim.Adam(policy.parameters(), lr=5e-4, eps=1e-5)
    env = PatrolWorld(worlds, count, seed=seed)
    # Spread the patrols over their fifteen minutes, so that every batch holds beginnings and endings.
    for index in range(1, 90):
        env.step(np_rng.integers(len(MOVES), size=count), np.zeros(count, dtype=int))
        env._start(np.nonzero(env.time > np.arange(count) * 90 // count)[0])
    env.finished.clear()
    output.parent.mkdir(parents=True, exist_ok=True)
    rounds = max(decisions // (count * length), 1)
    best, history, started = -np.inf, [], time.monotonic()
    parts = [torch.as_tensor(part) for part in env.observe()]
    for number in range(1, rounds + 1):
        left = 1 - (number - 1) / rounds
        # Mistakes are cheap at first: an agent punished for its first clumsy reports learns to say nothing at all.
        env.look_reward = 0.01 * max(left, 0.2)
        env.false_report_cost = FALSE_REPORT_COST * min(0.1 + 1.8 * (1 - left), 1.0)
        for group in optimizer.param_groups:
            group["lr"] = 5e-4 * max(left, 0.05)
        kept: list[tuple[torch.Tensor, ...]] = []
        rewards, ends = np.zeros((length, count), dtype=np.float32), np.zeros((length, count), dtype=np.float32)
        worth = np.zeros((length + 1, count), dtype=np.float32)
        policy.eval()
        with torch.no_grad():
            for t in range(length):
                move_logits, report_logits, value = policy(*parts)
                moves, reports = torch.distributions.Categorical(logits=move_logits), torch.distributions.Categorical(logits=report_logits)
                move, report = moves.sample(), reports.sample()
                kept.append((*parts, move, report, moves.log_prob(move) + reports.log_prob(report)))
                worth[t] = value.numpy()
                rewards[t], ends[t] = env.step(move.numpy(), report.numpy())
                parts = [torch.as_tensor(part) for part in env.observe()]
            worth[length] = policy(*parts)[2].numpy()
        gain = np.zeros_like(rewards)
        running = np.zeros(count, dtype=np.float32)
        for t in reversed(range(length)):
            error = rewards[t] + 0.99 * worth[t + 1] * (1 - ends[t]) - worth[t]
            running = error + 0.99 * 0.95 * (1 - ends[t]) * running
            gain[t] = running
        data = [torch.cat(column) for column in zip(*kept)]
        advantage = torch.as_tensor(gain.reshape(-1))
        target = advantage + torch.as_tensor(worth[:-1].reshape(-1))
        policy.train()
        for _ in range(3):
            for batch in np.array_split(np_rng.permutation(count * length), 6):
                maps, vector, possible, move, report, old = (column[batch] for column in data)
                move_logits, report_logits, value = policy(maps, vector, possible)
                moves, reports = torch.distributions.Categorical(logits=move_logits), torch.distributions.Categorical(logits=report_logits)
                ratio = (moves.log_prob(move) + reports.log_prob(report) - old).exp()
                a = advantage[batch]
                a = (a - a.mean()) / (a.std() + 1e-8)
                loss = (-torch.min(a * ratio, a * ratio.clamp(0.8, 1.2)).mean() + 0.5 * (value - target[batch]).square().mean()
                        - left * (0.01 * moves.entropy() + 0.002 * reports.entropy()).mean())
                optimizer.zero_grad()
                loss.backward()
                nn.utils.clip_grad_norm_(policy.parameters(), 0.5)
                optimizer.step()
        if number % 20 == 0 or number == rounds:
            policy.eval()
            scores = []
            for caution in (0.05, 0.1, 0.2, 0.35, 0.5):
                policy.caution.fill_(caution)
                scores.append((summarise(fly_patrols(check, policy.decide)), caution))
            score, caution = max(scores, key=lambda pair: pair[0]["mean_return"])
            policy.caution.fill_(caution)
            history.append({"decisions": number * count * length, **score})
            practised, env.finished = env.finished, []
            print(f"[{number}/{rounds}] {time.monotonic() - started:.0f} s: found {score['found_share']:.0%} of hazards, "
                  f"{score['false_reports_per_patrol']} false reports per patrol, return {score['mean_return']} "
                  f"(practising: found {summarise(practised)['found_share']:.0%}, {summarise(practised)['false_reports_per_patrol']} false)", flush=True)
            if score["mean_return"] > best:
                best = score["mean_return"]
                temporary = output.with_suffix(".tmp")
                torch.save({"format": "aero.patrol/1", "model": policy.state_dict(), "score": score}, temporary)
                temporary.replace(output)
    sweep = tune_sweep(Worlds(worlds.seeds[:200], worlds.timeline[:200], worlds.hazards[:200], worlds.hours[:200], worlds.survey, worlds.home))
    result = {"decisions": rounds * count * length, "best_on_check_worlds": load_checkpoint(output)["score"],
              "sweep_on_check_worlds": summarise(fly_patrols(check, sweep)),
              "sweep_rule": {"strength": sweep.strength, "sightings": sweep.sightings}, "history": history}
    output.with_suffix(".metrics.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    return result


def load_checkpoint(path: Path) -> dict[str, Any]:
    checkpoint = torch.load(path, map_location="cpu", weights_only=True)
    if checkpoint.get("format") != "aero.patrol/1":
        raise ValueError(f"{path} is not a patrol agent")
    return checkpoint


def load_agent(path: Path) -> PatrolPolicy:
    policy = PatrolPolicy()
    policy.load_state_dict(load_checkpoint(path)["model"])
    return policy.eval()


class UnrealVehicle:
    """The drone in the Unreal simulation, steered to the agent's waypoints by the trained flight policy."""

    def __init__(self, bridge: UnrealAgentBridge, flight: Any, worlds: Worlds) -> None:
        self.bridge, self.flight, self.worlds = bridge, flight, worlds
        self.observation: UnrealAgentObservation

    def reset(self, seed: int) -> None:
        self.observation = self.bridge.reset(seed=seed, living=True, horizon_seconds=HORIZON_SECONDS)
        planned = self.worlds.hazards[self.worlds.seeds == seed][0]
        planned = planned[planned[:, 0] >= 0]
        real = np.array([h["at"][:2] for h in self.observation.world["hazards"]]).reshape(-1, 2)
        wanted = planned[:, 1:3] * 100 + self.worlds.home[:2]
        if len(real) != len(planned) or any(np.linalg.norm(real - at, axis=1).min() > 500 for at in wanted):
            raise RuntimeError(f"The simulation did not start the world that was planned for seed {seed}")

    def instruments(self) -> dict[str, float]:
        return self.observation.world["sensors"]

    def fly(self, goal: np.ndarray) -> tuple[np.ndarray, bool]:
        from aerosentinel.autonomy.rl_env import UnrealDroneEnv

        start = np.array(self.observation.position)
        here = (start[:2] - self.worlds.home[:2]) / 100
        # High enough for the whole leg, not only for its end.
        way = here + np.linspace(0, 1, 5)[:, None] * (goal - here)
        height = self.worlds.home[2] + 100 * self.worlds.ground_m(way)[1:].max() + PATROL_HEIGHT_CM
        target = np.array([*(goal * 100 + self.worlds.home[:2]), height])
        until = self.observation.episode_seconds + DECISION_SECONDS - 1e-3
        limit = self.bridge.max_speed_cm_s
        while self.observation.episode_seconds < until and not self.bridge.done:
            values = np.array(self.observation.values)
            values[9:12] = target - np.array(self.observation.position)
            steered = dataclasses.replace(self.observation, values=tuple(values))
            action, _ = self.flight.predict(UnrealDroneEnv._to_policy_observation(steered))
            velocity = action[:3].astype(float) * limit
            velocity[:2] *= min(1.0, self._safe_speed(target[2]) / max(float(np.linalg.norm(velocity[:2])), 1.0))
            velocity *= min(1.0, 0.999 * limit / max(float(np.linalg.norm(velocity)), 1.0))
            self.observation = self.bridge.step(*map(float, velocity), float(action[3]) * self.bridge.max_yaw_rate_deg_s)
        return (np.array(self.observation.position[:2]) - self.worlds.home[:2]) / 100, self.bridge.done

    def _safe_speed(self, height_cm: float) -> float:
        """Fastest horizontal speed, cm/s, at which the drone can still climb over the ground it is heading for.

        The flight policy steers for the waypoint alone, and the drone climbs far slower than it flies forward.
        """
        now, velocity = np.array(self.observation.position), np.array(self.observation.velocity[:2])
        moving = float(np.linalg.norm(velocity))
        if moving < 100:
            # Barely moving, so the direction is not known yet: wait until most of the climb is done.
            return self.bridge.max_speed_cm_s if height_cm - now[2] < 3_000 else 400.0
        away = np.arange(20.0, 201.0, 20.0)
        points = (now[:2] - self.worlds.home[:2]) / 100 + velocity / moving * away[:, None]
        needed = self.worlds.ground_m(points) + CLEARANCE_M - (now[2] - self.worlds.home[2]) / 100
        climbing = needed > 0
        if not climbing.any():
            return self.bridge.max_speed_cm_s
        return float(np.clip(100 * (away[climbing] / needed[climbing]).min() * CLIMB_M_S, 150.0, self.bridge.max_speed_cm_s))


def examine(pilots: dict[str, Any], flight_path: Path, *, episodes: int, first_seed: int, engine: Path | None) -> dict[str, Any]:
    """Fly each pilot through the same unseen worlds in the Unreal simulation."""
    from aerosentinel.autonomy.train_unreal_rl import _load_policy

    flight = _load_policy(torch, flight_path, device=torch.device("cpu"))
    results: dict[str, Any] = {}
    with running_simulation(engine=engine) as simulation:
        bridge = UnrealAgentBridge(simulation.bridge_directory, port=simulation.port, timeout_seconds=60.0, free_flight=True)
        try:
            worlds = plans_of(bridge, first_seed, episodes)
            for name, pilot in pilots.items():
                env = PatrolWorld(worlds, 1, seed=first_seed, vehicle=UnrealVehicle(bridge, flight, worlds), worlds_once=True)
                for number in range(1, episodes + 1):
                    while len(env.finished) < number:
                        env.step(*pilot(env))
                    done = env.finished[-1]
                    print(f"{name} {number}/{episodes} seed {done['seed']}: reported {done['reported']}, missed {done['missed']}, "
                          f"false {done['false_reports']}{', CRASHED' if done['crashed'] else ''}", flush=True)
                results[name] = {**summarise(env.finished), "patrols": env.finished}
        finally:
            bridge.close()
    return results


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest="command", required=True)
    learn = commands.add_parser("train", help="train the agent")
    learn.add_argument("--output", type=Path, required=True, help="name of the result, without an extension")
    learn.add_argument("--decisions", type=int, default=3_000_000, help="decisions to practise (one per ten simulated seconds)")
    learn.add_argument("--seed", type=int, default=0)
    exam = commands.add_parser("evaluate", help="examine a trained agent in the Unreal simulation")
    exam.add_argument("model", type=Path)
    exam.add_argument("--flight", type=Path, required=True, help="trained flight policy that flies the drone")
    exam.add_argument("--episodes", type=int, default=20)
    exam.add_argument("--first-seed", type=int, default=EXAM_FIRST_SEED)
    for command in (learn, exam):
        command.add_argument("--engine", type=Path, help="UE 5.8 folder, if it is not found")
    args = parser.parse_args()
    if args.command == "train":
        if args.decisions < 1:
            parser.error("--decisions must be positive")
        worlds, check = fetch_worlds(args.output.parent / "worlds.npz", args.engine)
        result = train(worlds, check, args.output.with_suffix(".pt"), decisions=args.decisions, seed=args.seed)
        print(json.dumps({key: result[key] for key in ("best_on_check_worlds", "sweep_on_check_worlds")}, indent=2))
        return
    if not 1 <= args.episodes <= 200:
        parser.error("--episodes must be from 1 to 200")
    rule = json.loads(args.model.with_suffix(".metrics.json").read_text(encoding="utf-8"))["sweep_rule"]
    results = examine({"agent": load_agent(args.model).decide, "sweep": SweepPilot(**rule)}, args.flight,
                      episodes=args.episodes, first_seed=args.first_seed, engine=args.engine)
    args.model.with_suffix(".exam.json").write_text(json.dumps(results, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({name: {k: v for k, v in result.items() if k != "patrols"} for name, result in results.items()}, indent=2))


if __name__ == "__main__":
    main()
