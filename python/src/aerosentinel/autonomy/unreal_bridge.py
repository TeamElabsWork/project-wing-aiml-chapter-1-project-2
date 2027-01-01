"""Synchronous Python control for the Unreal simulation's file-based agent bridge."""
from __future__ import annotations

import json
import math
import socket
import time
from collections.abc import Sequence
from dataclasses import dataclass, field
from datetime import datetime, timedelta, timezone
from pathlib import Path
from typing import Any
from uuid import uuid4

from aerosentinel_schemas import GeoPoint
from aerosentinel_schemas.experiments import Identifier, ScenarioDefinition
from pydantic import TypeAdapter


class UnrealCommandRejected(ValueError):
    """The matching bridge receipt contains a native rejection reason."""


@dataclass(frozen=True)
class UnrealAgentObservation:
    session: str
    step: int
    state: int
    episode_seconds: float
    goal_radius_cm: float
    position: tuple[float, ...]
    velocity: tuple[float, ...]
    yaw: float
    step_duration_seconds: float
    values: tuple[float, ...]
    reward: float
    terminated: bool
    truncated: bool
    scenario_run_id: str | None = None
    unsupported_parameters: tuple[str, ...] = ()
    geographic_position: GeoPoint | None = None
    above_home_m: float | None = None
    battery_pct: float | None = None
    captured_at: datetime | None = None
    target_reached: bool = False
    owns_drone: bool = False
    crashed: bool = False
    capture_counts: dict[str, int] = field(default_factory=dict)
    world: dict[str, Any] = field(default_factory=dict)
    """In a living world: ``sensors``, ``weather``, ``world_seconds``, ``hour`` and the true ``hazards``."""
    plans: dict[str, Any] = field(default_factory=dict)
    """The terrain ``survey`` and world ``plans``, when the reset asked for them."""
    fleet: tuple[UnrealAgentObservation, ...] = ()
    """The other drones in the same world, when the reset asked for several."""

    @property
    def done(self) -> bool:
        return self.terminated or self.truncated


class UnrealAgentBridge:
    """Exchange sequenced actions and observations with a running Unreal simulation.

    Commands use Unreal's local body frame and centimeters per second. The Unreal pawn
    independently clamps commands and expires control when its lease is not renewed.

    Messages travel as files in ``bridge_directory``. With ``port``, they use the faster loopback
    socket of a simulation started with ``-AeroBridgePort`` instead. With ``free_flight``, reaching
    the goal or the time limit does not end the episode; only a crash or an empty battery does.
    """

    def __init__(
        self,
        bridge_directory: str | Path,
        *,
        timeout_seconds: float = 5.0,
        poll_interval_seconds: float = 0.005,
        max_speed_cm_s: float = 3000.0,
        max_yaw_rate_deg_s: float = 120.0,
        port: int | None = None,
        free_flight: bool = False,
    ) -> None:
        limits = (timeout_seconds, poll_interval_seconds, max_speed_cm_s, max_yaw_rate_deg_s)
        if any(not math.isfinite(value) or value <= 0 for value in limits):
            raise ValueError("timeout, poll interval, and command limits must be finite and positive")
        self.directory = Path(bridge_directory)
        self.action_path = self.directory / "action.json"
        self.observation_path = self.directory / "observation.json"
        self.timeout_seconds = timeout_seconds
        self.poll_interval_seconds = poll_interval_seconds
        self.max_speed_cm_s = max_speed_cm_s
        self.max_yaw_rate_deg_s = max_yaw_rate_deg_s
        self.session: str | None = None
        self.owner = uuid4().hex
        self.step_index = 0
        self._done = True
        self.instance: str | None = None
        self.managed_run_id: str | None = None
        self.port = port
        self.free_flight = free_flight
        self._socket: socket.socket | None = None
        self._received = b""

    def close(self) -> None:
        """Drop the socket, if any. Unreal then takes the drone back at once."""
        if self._socket is not None:
            self._socket.close()
        self._socket = None
        self._received = b""

    @property
    def done(self) -> bool:
        return self._done

    def reset(
        self, *, seed: int | None = None, scenario: ScenarioDefinition | None = None, run_id: str | None = None,
        instance: str | None = None, command_id: str | None = None, initial_battery_pct: float = 100,
        expires_at: datetime | None = None, new_run: bool = False, living: bool = False,
        horizon_seconds: float | None = None, plan_seeds: tuple[int, int] | None = None, drones: int = 1,
    ) -> UnrealAgentObservation:
        """Start an episode. ``new_run`` files its records under a run ID of their own.

        ``living`` starts a world whose weather evolves and sets off hazards, over ``horizon_seconds``.
        ``plan_seeds`` (first seed, count up to 200) also returns what would happen in those worlds.
        ``drones`` flies several in the same world, each starting in a region of its own. The first is the
        dock's and decides when the episode ends; the others are in the observation's ``fleet``.
        """
        if drones < 1 or drones > 1 and scenario is not None:
            raise ValueError("drones must be at least 1, and exactly 1 in a configured scenario")
        if scenario is not None:
            if seed is not None or run_id is None:
                raise ValueError("A configured reset requires a run ID and uses the scenario seed")
            TypeAdapter(Identifier).validate_python(run_id)
        elif run_id is not None:
            raise ValueError("A run ID requires a configured scenario")
        if seed is not None and (
            not isinstance(seed, int) or isinstance(seed, bool) or seed < 0 or seed > 2_147_483_647
        ):
            raise ValueError("scenario seed must be an integer from 0 to 2147483647")
        self.session = uuid4().hex
        self.instance = instance
        self.managed_run_id = run_id if instance else None
        self.step_index = 0
        self._done = False
        action: dict[str, Any] = {"session": self.session, "step": 0, "reset": True}
        if seed is not None:
            action["scenario_seed"] = seed
        if new_run:
            action["new_run"] = True
        if living:
            action["living"] = True
        if drones > 1:
            action["drones"] = drones
        if horizon_seconds is not None:
            action["horizon_seconds"] = horizon_seconds
        if plan_seeds is not None:
            action["plan_seeds"] = list(plan_seeds)
        if scenario is not None:
            action.update(scenario=scenario.model_dump(mode="json"), run_id=run_id)
        if instance:
            action.update(command_id=command_id, initial_battery_pct=initial_battery_pct)
        try:
            observation = self._exchange(action, expires_at)
            if scenario is not None and observation.scenario_run_id != run_id:
                raise ValueError("Unreal did not confirm the requested scenario run ID")
            if len(observation.fleet) != drones - 1:
                raise ValueError(f"Unreal started {len(observation.fleet) + 1} of the {drones} drones; "
                                 "there is one starting place per region")
            return observation
        except (OSError, TimeoutError, ValueError):
            self._done = True
            raise

    def step(
        self,
        vx: float,
        vy: float,
        vz: float,
        yaw_rate: float = 0.0,
        *,
        release: bool = False,
        fleet: Sequence[tuple[float, float, float, float]] = (),
    ) -> UnrealAgentObservation:
        """Fly one step. ``fleet`` holds one such command for each of the other drones, in their order."""
        if self.session is None or self._done:
            raise RuntimeError("reset the Unreal bridge before sending a step")
        for command in ((vx, vy, vz, yaw_rate), *fleet):
            if any(
                not isinstance(value, (int, float))
                or isinstance(value, bool)
                or not math.isfinite(value)
                for value in command
            ):
                raise ValueError("flight commands must be finite")
            if math.hypot(*command[:3]) > self.max_speed_cm_s:
                raise ValueError(f"velocity magnitude exceeds {self.max_speed_cm_s} cm/s")
            if abs(command[3]) > self.max_yaw_rate_deg_s:
                raise ValueError(f"yaw rate exceeds {self.max_yaw_rate_deg_s} degrees/s")

        self.step_index += 1
        try:
            action = {
                "session": self.session,
                "step": self.step_index,
                "vx": vx,
                "vy": vy,
                "vz": vz,
                "yaw_rate": yaw_rate,
            }
            if fleet:
                action["fleet"] = [list(command) for command in fleet]
            if release:
                action["stop"] = True
            observation = self._exchange(action)
        except (OSError, TimeoutError, ValueError):
            self._done = True
            raise
        ended = observation.crashed or observation.battery_pct == 0 if self.free_flight else observation.done
        self._done = ended or release
        return observation

    def stop(self) -> UnrealAgentObservation:
        """Send a zero-velocity step before ending a control loop."""
        return self.step(0.0, 0.0, 0.0, 0.0, release=True)

    def navigate(
        self, target: GeoPoint, above_home_m: float, speed_mps: float, *, command_id: str = "",
        release: bool = False, expires_at: datetime | None = None,
    ) -> UnrealAgentObservation:
        """Advance one native, georeferenced waypoint step under the active managed lease."""
        if self._done or not self.instance or not self.managed_run_id:
            raise RuntimeError("A managed reset must be acknowledged before navigation")
        self.step_index += 1
        action = {"session": self.session, "step": self.step_index, "vx": 0, "vy": 0, "vz": 0, "yaw_rate": 0,
                  "command_id": command_id, "stop": release,
                  "target": {"lat": target.lat, "lon": target.lon, "above_home_m": above_home_m, "speed_mps": speed_mps}}
        try:
            obs = self._exchange(action, expires_at)
        except (OSError, ValueError, TimeoutError):
            self._done = True
            raise
        self._done = release or obs.done
        return obs

    def _exchange(self, action: dict[str, Any], expires_at: datetime | None = None) -> UnrealAgentObservation:
        temporary_path = self.action_path.with_name(f"action-{self.owner}.tmp")
        issued = datetime.now(timezone.utc)
        expires = issued + timedelta(seconds=self.timeout_seconds)
        if expires_at is not None:
            expires = min(expires, expires_at)
        remaining_s = (expires - datetime.now(timezone.utc)).total_seconds()
        if remaining_s <= 0:
            raise TimeoutError("Command expired before it reached Unreal")
        deadline = time.monotonic() + remaining_s
        if self.instance:
            action["instance"] = self.instance
            action["issued_utc"] = issued.isoformat(timespec="milliseconds").replace("+00:00", "Z")
        action = {**action, "owner": self.owner, "expires_utc": expires.isoformat(timespec="milliseconds").replace("+00:00", "Z")}
        if self.port is not None:
            return self._exchange_by_socket(action, deadline)
        self.directory.mkdir(parents=True, exist_ok=True)
        last_receipt = self._receipt_version()
        try:
            temporary_path.write_text(
                json.dumps(action, allow_nan=False, separators=(",", ":")),
                encoding="utf-8",
            )
            while True:
                try:
                    temporary_path.replace(self.action_path)
                    break
                except PermissionError:
                    if time.monotonic() >= deadline:
                        raise TimeoutError(
                            f"Unreal kept the action file locked for session {action['session']} "
                            f"step {action['step']}"
                        )
                    time.sleep(self.poll_interval_seconds)
        except OSError:
            temporary_path.unlink(missing_ok=True)
            raise

        while time.monotonic() < deadline:
            # Unreal opens observation.json for exclusive writing on Windows. Reopening the stale
            # receipt each poll can block that write. Wait for publication before opening it again.
            version = self._receipt_version()
            if version is None or version == last_receipt:
                time.sleep(self.poll_interval_seconds)
                continue
            try:
                payload = json.loads(self.observation_path.read_text(encoding="utf-8"))
            except (FileNotFoundError, PermissionError, json.JSONDecodeError):
                payload = None
            if isinstance(payload, dict):
                last_receipt = version

            if isinstance(payload, dict) and self._answers(payload, action):
                return self._accept(payload, action)
            time.sleep(self.poll_interval_seconds)

        raise TimeoutError(
            f"Unreal did not acknowledge session {action['session']} step {action['step']} "
            f"within {self.timeout_seconds:g} seconds"
        )

    def _answers(self, payload: dict[str, Any], action: dict[str, Any]) -> bool:
        return (
            payload.get("session") == action["session"]
            and payload.get("step") == action["step"]
            and (not self.instance or (
                payload.get("instance") == self.instance and payload.get("command_id") == action.get("command_id", "")
            ))
        )

    def _accept(self, payload: dict[str, Any], action: dict[str, Any]) -> UnrealAgentObservation:
        if isinstance(payload.get("command_error"), str):
            raise UnrealCommandRejected(f"Unreal rejected the command: {payload['command_error']}")
        result = _parse_observation(payload)
        if self.instance and (
            result.scenario_run_id != self.managed_run_id or result.geographic_position is None
            or result.above_home_m is None or result.battery_pct is None or result.captured_at is None
            or result.owns_drone == bool(action.get("stop"))
        ):
            raise ValueError("Invalid run, native telemetry or ownership in the Unreal acknowledgement")
        return result

    def _exchange_by_socket(self, action: dict[str, Any], deadline: float) -> UnrealAgentObservation:
        try:
            if self._socket is None:
                self._socket = socket.create_connection(("127.0.0.1", self.port), timeout=self.timeout_seconds)
                self._socket.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            self._socket.sendall(json.dumps(action, allow_nan=False, separators=(",", ":")).encode() + b"\n")
            while True:
                line, separator, rest = self._received.partition(b"\n")
                if separator:
                    self._received = rest
                    payload = json.loads(line)
                    if self._answers(payload, action):
                        return self._accept(payload, action)
                    continue
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise TimeoutError
                self._socket.settimeout(remaining)
                received = self._socket.recv(65536)
                if not received:
                    raise ConnectionError("The Unreal simulation closed the connection")
                self._received += received
        except TimeoutError as exc:
            self.close()
            raise TimeoutError(
                f"Unreal did not answer session {action['session']} step {action['step']} "
                f"within {self.timeout_seconds:g} seconds"
            ) from exc
        except (OSError, json.JSONDecodeError):
            self.close()
            raise

    def _receipt_version(self) -> tuple[int, int, int] | None:
        try:
            metadata = self.observation_path.stat()
        except (FileNotFoundError, PermissionError):
            return None
        return metadata.st_mtime_ns, metadata.st_size, metadata.st_ino


def _parse_observation(payload: dict[str, Any]) -> UnrealAgentObservation:
    def number(name: str) -> float:
        value = payload.get(name)
        if not isinstance(value, (int, float)) or isinstance(value, bool) or not math.isfinite(value):
            raise ValueError(f"Unreal observation field {name!r} must be a finite number")
        return float(value)

    def vector(name: str, expected_length: int) -> tuple[float, ...]:
        value = payload.get(name)
        if not isinstance(value, list) or len(value) != expected_length:
            raise ValueError(f"Unreal observation field {name!r} must contain {expected_length} numbers")
        parsed = tuple(
            float(item)
            for item in value
            if isinstance(item, (int, float)) and not isinstance(item, bool) and math.isfinite(item)
        )
        if len(parsed) != expected_length:
            raise ValueError(f"Unreal observation field {name!r} contains a non-finite or non-numeric value")
        return parsed

    session = payload.get("session")
    step = payload.get("step")
    state = payload.get("state")
    terminated = payload.get("terminated")
    truncated = payload.get("truncated")
    if not isinstance(session, str) or not session:
        raise ValueError("Unreal observation is missing its session identifier")
    if not isinstance(step, int) or isinstance(step, bool) or step < 0:
        raise ValueError("Unreal observation step must be a non-negative integer")
    if not isinstance(state, int) or isinstance(state, bool):
        raise ValueError("Unreal observation state must be an integer")
    if not isinstance(terminated, bool) or not isinstance(truncated, bool):
        raise ValueError("Unreal observation must include boolean terminated and truncated fields")
    observation_values = payload.get("obs")
    if not isinstance(observation_values, list) or not observation_values:
        raise ValueError("Unreal observation field 'obs' must be a non-empty number list")

    step_duration_seconds = number("step_duration_seconds")
    goal_radius_cm = number("goal_radius_cm")
    if step_duration_seconds <= 0 or goal_radius_cm <= 0:
        raise ValueError("Unreal step duration and goal radius must be positive")

    return UnrealAgentObservation(
        session=session,
        step=step,
        state=state,
        episode_seconds=number("episode_seconds"),
        goal_radius_cm=goal_radius_cm,
        position=vector("pos", 3),
        velocity=vector("vel", 3),
        yaw=number("yaw"),
        step_duration_seconds=step_duration_seconds,
        values=vector("obs", len(observation_values)),
        reward=number("reward"),
        terminated=terminated,
        truncated=truncated,
        scenario_run_id=payload.get("scenario_run_id") if isinstance(payload.get("scenario_run_id"), str) else None,
        geographic_position=GeoPoint.model_validate(payload["geographic_position"]) if "geographic_position" in payload else None,
        above_home_m=number("above_home_m") if "above_home_m" in payload else None,
        battery_pct=number("battery_pct") if "battery_pct" in payload else None,
        captured_at=datetime.fromisoformat(payload["captured_at"].replace("Z", "+00:00")) if "captured_at" in payload else None,
        target_reached=payload.get("target_reached") is True,
        owns_drone=payload.get("owns_drone") is True,
        crashed=payload.get("crashed") is True,
        capture_counts=TypeAdapter(dict[str, int]).validate_python(payload.get("capture_counts", {}), strict=True),
        world={key: payload[key] for key in ("sensors", "world_seconds", "hour", "weather", "hazards") if key in payload},
        plans={key: payload[key] for key in ("survey", "survey_spacing_cm", "horizon_seconds", "plans") if key in payload},
        fleet=tuple(_parse_observation({**payload, "fleet": [], **member}) for member in payload.get("fleet", [])),
        unsupported_parameters=tuple(
            item for item in payload.get("unsupported_parameters", []) if isinstance(item, str)
        ) if isinstance(payload.get("unsupported_parameters"), list) else (),
    )
