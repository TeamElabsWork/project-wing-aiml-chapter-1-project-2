"""Drive one L_AeroValley airframe via its sequenced file bridge and journal acknowledged state."""
from __future__ import annotations

import math
import os
from datetime import datetime
from pathlib import Path
from time import monotonic, sleep
from typing import Literal

from aerosentinel_schemas import GeoPoint, utcnow
from aerosentinel_schemas.experiments import (
    CommandAcknowledgement,
    ExperimentRun,
    MissionCommand,
    MissionEvent,
    RunStatus,
    contains,
)
from aerosentinel_schemas.geo import haversine_m
from pydantic import BaseModel, Field, ValidationError

from aerosentinel.intelligence.mission_models import MissionModels
from aerosentinel.storage.experiments import ExperimentJournal
from aerosentinel.storage.image_store import ImageStore

from .clock import SimClock
from .mission_runtime import MissionRuntime, mission_route
from .unreal_bridge import UnrealAgentBridge, UnrealAgentObservation, UnrealCommandRejected
from .unreal_telemetry import DIRECTORIES, NativeTelemetry


def bridge_directory() -> Path:
    override = os.getenv("AEROSENTINEL_UNREAL_BRIDGE_DIR", "").strip()
    if override:
        return Path(override)
    project = Path(__file__).resolve().parents[4] / "unreal" / "AeroSentineal 5.8 - 5"
    return project / "Simulation" / "AgentBridge"


class NativeWorld(BaseModel):
    protocol: Literal["aero.mission-bridge/1"]
    instance: str = Field(min_length=1)
    level: str
    utc: datetime
    busy: bool
    records_dir: Path
    drone_id: str
    home: GeoPoint
    max_speed_mps: float = Field(gt=0, allow_inf_nan=False)
    max_range_m: float = Field(gt=0, allow_inf_nan=False)
    max_above_home_m: float = Field(gt=0, allow_inf_nan=False)
    battery_pct_per_s: float = Field(ge=0, allow_inf_nan=False)
    engine_version: str
    rendering: bool = False

    @classmethod
    def read(cls, directory: Path) -> NativeWorld:
        try:
            world = cls.model_validate_json((directory / "status.json").read_bytes())
        except (OSError, ValidationError) as exc:
            raise ConnectionError("Waiting for a local L_AeroValley game or Play-in-Editor session with the mission bridge") from exc
        if world.utc.tzinfo is None or not -1 <= (utcnow() - world.utc).total_seconds() <= 5:
            raise ConnectionError("Unreal heartbeat is stale. Open L_AeroValley and run or resume Play")
        if world.level != "L_AeroValley":
            raise ConnectionError(f"Unreal is running {world.level}. Open L_AeroValley to use mission control")
        return world

    def route(self, scenario, plan):
        if plan.drone_id != self.drone_id:
            raise ValueError(f"This world controls drone {self.drone_id}")
        if not contains(scenario.bounds, self.home):
            raise ValueError("The saved bounds must include the Unreal dock. Choose the L_AeroValley flood starter or edit the bounds")
        if plan.speed_mps > self.max_speed_mps or plan.altitude_agl_m > self.max_above_home_m:
            raise ValueError(f"This drone supports up to {self.max_speed_mps:g} m/s and {self.max_above_home_m:g} m above home")
        if plan.strategy != "fixed":
            raise ValueError("Unreal mission control supports the fixed coverage strategy")
        route = mission_route(scenario, plan, self.home)
        if any(haversine_m(p, self.home) > self.max_range_m for p in route["waypoints"]):
            raise ValueError(f"Waypoints must be within {self.max_range_m:g} m of the native dock")
        route["battery_pct"] = (route["duration_s"] + 2 * plan.altitude_agl_m / plan.speed_mps) * self.battery_pct_per_s
        route["waypoint_altitude_reference"] = "above_home"
        return route


class UnrealMission(MissionRuntime):
    def __init__(self, run: ExperimentRun, models: MissionModels, journal: ExperimentJournal, world: NativeWorld,
                 bridge: UnrealAgentBridge, images: ImageStore | None) -> None:
        self.initialize_records(run, models, journal)
        self.native = world
        self.dock = world.home
        self.bridge = bridge
        self.telemetry = NativeTelemetry(run, world.records_dir, journal, images)
        self.monitors = self.telemetry.monitors
        self.pose: UnrealAgentObservation | None = None
        self.limitations: list[str] = []
        self.connected = False
        self.at_dock = False
        self.last_recorded_s = -1.0

    def _pending(self) -> CommandAcknowledgement | None:
        for ack in self.journal.commands(self.run.id):
            if ack.state != "pending":
                continue
            command = ack.command
            if ack.expires_at <= utcnow():
                self.command_state(ack, "expired", "Wall-clock command validity elapsed")
                continue
            reason = self.invalid_command(command)
            if reason:
                self.command_state(ack, "rejected", reason)
                if command.action == "investigate":
                    self.event("investigation", command_id=command.id, incident_id=command.incident_id,
                               outcome="rejected", reason=reason)
                    if "reserve" in reason:
                        self.enqueue(MissionCommand(run_id=self.run.id, drone_id=self.plan.drone_id, action="return"))
                continue
            self.command_state(ack, "accepted", "Dispatched to the Unreal bridge; awaiting the matching native acknowledgement")
            return ack
        return None

    def invalid_command(self, cmd: MissionCommand) -> str | None:
        if cmd.drone_id != self.native.drone_id:
            return f"Command addresses another drone. Unreal is controlling {self.native.drone_id}"
        if (self.pose is None) != (cmd.action == "start"):
            return "Invalid start or control command for the current run state"
        if cmd.action == "resume" and self.run.status != RunStatus.INVESTIGATING:
            return "Only an interrupted patrol can resume"
        if cmd.action != "investigate":
            return None
        target = cmd.target
        if self.run.status not in {RunStatus.RUNNING, RunStatus.INVESTIGATING}:
            return "The drone must be patrolling or investigating to accept a target"
        if target is None or not contains(self.run.scenario.bounds, target):
            return "Choose an investigation target inside the mission's map boundary"
        if haversine_m(target, self.dock) > self.native.max_range_m:
            return "Investigation target lies outside the native flight envelope"
        pose = self.pose
        travel = math.hypot(haversine_m(pose.geographic_position, target),
                            self.plan.altitude_agl_m - pose.above_home_m) / self.plan.speed_mps
        dwell = self.plan.investigation_dwell_s
        home = math.hypot(haversine_m(target, self.dock), self.plan.altitude_agl_m) / self.plan.speed_mps
        needed = self.plan.reserve_pct + (travel + dwell + home) * self.native.battery_pct_per_s
        if needed > pose.battery_pct:
            return f"Investigation and return need {needed:.2f}% including reserve. Native battery is {pose.battery_pct:.2f}%"
        if self.run.sim_s + travel + dwell >= self.run.scenario.duration_s:
            return "Investigation cannot finish before the configured patrol time limit"
        return None

    def _drain_exports(self, obs: UnrealAgentObservation) -> list:
        """Freeze simulation availability at the release receipt while late image/JSON writers finish."""
        deadline = monotonic() + 5
        samples = []
        while True:
            with self.journal.transaction():
                samples.extend(self.telemetry.poll(obs.episode_seconds, force=True))
                received = {DIRECTORIES[s]: monitor.expected for s, monitor in self.monitors.items()}
                missing = {s: n - received.get(s, 0) for s, n in obs.capture_counts.items() if n > received.get(s, 0)}
                if not missing or monotonic() >= deadline:
                    self.journal.event(MissionEvent(run_id=self.run.id, sim_s=obs.episode_seconds, kind="native_export",
                                                    data={"capture_counts": obs.capture_counts, "ingested": received,
                                                          "missing_at_close": missing, "wait_limit_s": 5}))
                    return samples
            sleep(0.05)

    def _record(self, obs: UnrealAgentObservation, final_samples: list | None, command_applied: bool) -> None:
        arrived = obs.target_reached and self.pose is not None and self.pose.position != obs.position
        self.pose = obs
        self.clock = SimClock(obs.captured_at)
        self.run = self.run.model_copy(update={"sim_s": obs.episode_seconds})
        zone = self.telemetry.zone_of(obs.geographic_position)
        prior_captures = len(self.telemetry.capture_seconds)
        samples = final_samples if final_samples is not None else self.telemetry.poll(obs.episode_seconds)
        health = self.telemetry.health(obs.episode_seconds) if samples else []
        for sample in samples:
            self.samples[(sample.zone_id, sample.sensor)].append((self.telemetry.capture_seconds[sample.id], sample))
            self._detect(sample, health)
        if self.dwell_since is not None:
            self.dwell_captures += len(samples)
        self._forecast(zone, [sample for sample in samples if sample.zone_id == zone])
        # Navigation consumes every native exchange. Cap ordinary path snapshots at 4 Hz of sim
        # time and always preserve turns, captures, applied commands and the final pose.
        if not (obs.episode_seconds - self.last_recorded_s >= 0.25 or arrived or command_applied
                or final_samples is not None or obs.done or len(self.telemetry.capture_seconds) != prior_captures):
            return
        self.last_recorded_s = obs.episode_seconds
        self.telemetry.record_pose(obs.episode_seconds, position=obs.geographic_position, altitude_above_home_m=obs.above_home_m,
                                   battery_pct=obs.battery_pct, mode=self.run.status.value, captured_at=obs.captured_at,
                                   risk_status=self.risk_status, forecast=self.probability, forecast_sim_s=self.risk_time,
                                   forecast_zone=self.risk_zone, bridge_session=obs.session, bridge_step=obs.step,
                                   bridge_step_duration_s=obs.step_duration_seconds)

    def _target_for(self, action: str | None, cmd: MissionCommand | None):
        if action in {"return", "stop"} or self.run.status == RunStatus.RETURNING:
            return self.dock, 0.0
        if action == "investigate":
            return cmd.target, self.plan.altitude_agl_m
        if self.investigation and action != "resume":
            return self.investigation.target, self.plan.altitude_agl_m
        return self.route[self.index], self.plan.altitude_agl_m

    def _applied(self, cmd: MissionCommand) -> None:
        if cmd.action == "start":
            self.status(RunStatus.RUNNING, "Unreal applied the saved scenario and granted exclusive control")
            self.event("native_configuration", level=self.native.level, instance=self.native.instance,
                       unsupported_parameters=self.limitations, home=self.dock.model_dump(), home_altitude_datum="WGS84",
                       waypoint_altitude_reference="above_home")
            self.event("planned_route", points=[point.model_dump(mode="json") for point in self.route],
                       altitude_reference="above_home")
        elif cmd.action == "investigate":
            self._end_investigation("interrupted")
            self.investigation = cmd
            self.status(RunStatus.INVESTIGATING, "Unreal applied the investigation waypoint")
            self.event("investigation", command_id=cmd.id, incident_id=cmd.incident_id, outcome="started")
        elif cmd.action == "resume":
            self._end_investigation("interrupted")
            self.status(RunStatus.RUNNING, "Unreal resumed the patrol waypoint")
        else:
            self.cancelling |= cmd.action == "stop"
            self._return("Unreal applied the return waypoint before shutdown" if self.cancelling else "Unreal applied the dock waypoint")

    def _dispatch(self, ack: CommandAcknowledgement | None) -> UnrealAgentObservation:
        cmd = ack.command if ack else None
        action = cmd.action if cmd else None
        if self.pose is None:
            if action != "start":
                raise RuntimeError("No valid start command remains for the Unreal run")
            return self.bridge.reset(scenario=self.run.scenario, run_id=self.run.id, instance=self.native.instance,
                                     command_id=cmd.id, initial_battery_pct=self.plan.initial_battery_pct, expires_at=ack.expires_at)
        target, altitude = self._target_for(action, cmd)
        return self.bridge.navigate(target, altitude, self.plan.speed_mps, command_id=cmd.id if cmd else "",
                                    release=self.at_dock, expires_at=ack.expires_at if ack else None)

    def step(self) -> None:
        # I/O can take a wall-clock timeout. Release SQLite while waiting so operators can see accepted commands and stale state.
        with self.journal.transaction():
            if self.pose and self.run.status != RunStatus.RETURNING:
                travel_s = math.hypot(haversine_m(self.pose.geographic_position, self.dock), self.pose.above_home_m) / self.plan.speed_mps
                if (self.run.sim_s >= self.run.scenario.duration_s or
                        self.pose.battery_pct <= self.plan.reserve_pct + travel_s * self.native.battery_pct_per_s):
                    if not any(a.state == "pending" and a.command.action in {"stop", "return"}
                               for a in self.journal.commands(self.run.id)):
                        self.enqueue(MissionCommand(run_id=self.run.id, drone_id=self.plan.drone_id, action="return"))
            ack = self._pending()
        cmd = ack.command if ack else None
        action = cmd.action if cmd else None
        try:
            obs = self._dispatch(ack)
        except UnrealCommandRejected as exc:
            if ack:
                with self.journal.transaction():
                    self.command_state(ack, "rejected", str(exc))
            raise
        final = self.at_dock
        self.connected = obs.owns_drone
        final_samples = self._drain_exports(obs) if final else None
        with self.journal.transaction():
            self.run = self.run.model_copy(update={"sim_s": obs.episode_seconds})
            if action == "start":
                self.limitations = list(obs.unsupported_parameters)
                self.run = self.run.model_copy(update={"simulation_epoch": obs.captured_at})
            if cmd:
                self._applied(cmd)
                self.command_state(ack, "applied", f"Unreal {self.native.level} acknowledged command {cmd.id} at bridge step {obs.step}")
            if final:
                self.status(RunStatus.CANCELLED if self.cancelling else RunStatus.COMPLETED, "Native dock reached and control released")
                for remaining in self.journal.commands(self.run.id):
                    if remaining.state == "pending":
                        self.command_state(remaining, "rejected", "Native control released before this command could be dispatched")
            elif obs.done:
                self.status(RunStatus.FAILED, "Unreal ended the flight before a confirmed return to dock")
            elif obs.target_reached:
                if self.run.status == RunStatus.RETURNING:
                    self.at_dock = True
                elif self.run.status == RunStatus.INVESTIGATING and self.dwell_since is None:
                    self.dwell_since = self.run.sim_s
                elif self.run.status == RunStatus.RUNNING:
                    self.index = (self.index + 1) % len(self.route)
            if self.dwell_since is not None and self.run.sim_s - self.dwell_since >= self.plan.investigation_dwell_s:
                self._end_investigation("completed")
                self.status(RunStatus.RUNNING, "Investigation dwell complete. Patrol resumed")
            self._record(obs, final_samples, cmd is not None)
            self.journal.put("run", self.run)
