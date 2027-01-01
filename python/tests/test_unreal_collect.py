import random
import sys
from collections import Counter
from pathlib import Path
from types import SimpleNamespace

import numpy as np
import pytest
from aerosentinel.datagen.unreal_collect import (
    balanced_seeds,
    collect_run,
    hazard_sites,
    main,
    orbit_command,
    picture_site,
)

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "scripts"))
from build_unreal_yolo_dataset import clear_previous_build, thinned, validation_runs  # noqa: E402


def _observation(position, *, yaw=0.0, ground=60.0, ahead=100.0, seconds=0.0, step=0):
    values = [0.0] * 21
    values[19], values[20] = ground, ahead
    return SimpleNamespace(position=position, yaw=yaw, values=values, episode_seconds=seconds, step=step,
                           crashed=False, battery_pct=90.0, scenario_run_id="run", world={"hazards": []}, fleet=())


def _with_hazards(*types):
    observation = _observation((0.0, 0.0, 6_000.0))
    observation.world["hazards"] = [{"type": kind, "at": [20_000.0 * index, 0.0, 0.0]} for index, kind in enumerate(types)]
    return observation


def test_sites_can_skip_a_type_and_quiet_worlds_still_get_visits():
    observation = _with_hazards("Flood", "Earthquake", "Landslide", "ForestFire")
    assert [site[0] for site in hazard_sites(observation, random.Random(1))] == [0.0, 20_000.0, 40_000.0, 60_000.0]
    assert [site[0] for site in hazard_sites(observation, random.Random(1), skip=("Earthquake",))] == [0.0, 40_000.0, 60_000.0]
    assert len(hazard_sites(_with_hazards(), random.Random(1))) == 3
    observation.position = (-20_000.0, 0.0, 0.0)  # the last hazard is now 800 m away, out of reach
    assert [site[0] for site in hazard_sites(observation, random.Random(1))] == [0.0, 20_000.0, 40_000.0]


def test_command_is_in_the_heading_frame_and_climbs_away_from_the_ground():
    site = np.array([50_000.0, 0.0, 0.0])
    assert orbit_command(_observation((0.0, 0.0, 6_000.0)), site, 0.0, 6_000.0)[:2] == pytest.approx((1_400.0, 0.0))
    assert orbit_command(_observation((0.0, 0.0, 6_000.0), yaw=90.0), site, 0.0, 6_000.0)[:2] == pytest.approx(
        (0.0, -1_400.0))
    assert orbit_command(_observation((0.0, 0.0, 6_000.0), ground=10.0), site, 0.0, 6_000.0)[2] == 700.0


def test_hovering_pilot_settles_over_the_site():
    everywhere = _with_hazards("Earthquake", "Flood", "Flood", "Flood")
    for hazard in everywhere.world["hazards"][1:]:
        hazard["at"] = [20_000.0, 0.0, 0.0]

    class Bridge:
        state = everywhere

        def reset(self, **_):
            return self.state

        def step(self, forward, right, up, yaw_rate=0.0):
            old, yaw = self.state, np.radians(self.state.yaw)
            x, y, z = old.position
            self.state = _observation(
                (x + 0.1 * (forward * np.cos(yaw) - right * np.sin(yaw)),
                 y + 0.1 * (forward * np.sin(yaw) + right * np.cos(yaw)), z + 0.1 * up),
                yaw=old.yaw + 0.1 * yaw_rate, seconds=old.episode_seconds + 0.1, step=old.step + 1)
            return self.state

    bridge = Bridge()
    result = collect_run(bridge, 1, seconds=100.0, visit_seconds=200.0, hover=True)
    assert result["outcome"] == "complete"
    assert np.hypot(bridge.state.position[0] - 20_000.0, bridge.state.position[1]) < 300.0


def test_several_drones_record_together_and_a_crash_grounds_only_that_one():
    class Bridge:
        commands: list = []

        def _world(self, step, crashed=False):
            lead = _with_hazards("Flood", "Flood", "Flood")
            lead.episode_seconds = float(step)
            lead.fleet = tuple(_with_hazards("Flood", "Flood", "Flood") for _ in range(2))
            for index, drone in enumerate(lead.fleet):
                drone.position, drone.episode_seconds = (30_000.0 * (index + 1), 9_000.0, 6_000.0), float(step)
            lead.fleet[0].crashed = crashed
            return lead

        def reset(self, **options):
            assert options["drones"] == 3
            return self._world(0)

        def step(self, *command, fleet):
            self.commands.append((command, *fleet))
            return self._world(len(self.commands), crashed=len(self.commands) >= 5)

    bridge = Bridge()
    result = collect_run(bridge, 1, seconds=10.0, visit_seconds=200.0, hover=True, drones=3)
    assert (result["outcome"], result["others"]) == ("complete", ["crashed", "complete"])
    assert len(bridge.commands) == 10 and len(set(bridge.commands[0])) == 3
    assert bridge.commands[-1][1] == (0.0, 0.0, 0.0, 0.0) and any(bridge.commands[-1][2])


def test_validation_share_is_exact_and_never_empties_a_split():
    runs = {f"run-{index}": [1, 5 * (index in (3, 7))] for index in range(10)}
    assert len(validation_runs(runs, 0.2)) == 2
    assert validation_runs(runs, 0.2) == validation_runs(dict(reversed(runs.items())), 0.2)
    assert len(validation_runs(runs, 0.2) & {"run-3", "run-7"}) == 1  # the only two that show the rare class
    assert len(validation_runs({"a": [1, 0], "b": [1, 0]}, 0.2)) == 1
    assert validation_runs(runs, 0.0) == set()


def test_only_empty_training_frames_are_thinned(tmp_path):
    frames = [tmp_path / f"{index:02}.png" for index in range(40)]
    for index, frame in enumerate(frames):
        frame.with_suffix(".txt").write_text("1 .5 .5 .1 .1\n" if index % 5 == 0 else "", encoding="utf-8")
    kept = thinned(frames, 0.2)
    assert len(kept) == 10 and set(frames[::5]) <= set(kept)
    assert thinned(frames, 0.9) == frames


def test_rebuilding_clears_the_earlier_build_but_nothing_else(tmp_path):
    (tmp_path / "images" / "train").mkdir(parents=True)
    with pytest.raises(ValueError, match="did not make"):
        clear_previous_build(tmp_path)
    (tmp_path / "dataset.yaml").write_text("# scenario_engine_version: 3", encoding="utf-8")
    clear_previous_build(tmp_path)
    assert not (tmp_path / "images").exists()


def test_recordings_of_an_older_simulation_are_not_added_to(tmp_path, monkeypatch, capsys):
    run = tmp_path / "OLD"
    run.mkdir()
    (run / "manifest.json").write_text('{"label_taxonomy": {"version": "aero.labels/3"}}', encoding="utf-8")
    monkeypatch.setattr("sys.argv", ["unreal_collect", "--output", str(tmp_path)])
    with pytest.raises(SystemExit):
        main()
    assert "older simulation" in capsys.readouterr().err


def test_picture_scenarios_are_balanced_and_the_pilot_goes_where_something_happens():
    plans = [{"seed": seed, "hazards": [[0]]} for seed in range(5)] + [{"seed": 9, "hazards": [[6], [1]]}]
    assert balanced_seeds(plans, 2) == [0, 9]

    hazards = [{"id": "over", "at": [0, 0, 0], "severity": 0.0}, {"id": "seen", "at": [100, 0, 0], "severity": 1.0},
               {"id": "new", "at": [90_000, 0, 0], "severity": 1.0}]
    observation = SimpleNamespace(position=(0.0, 0.0, 0.0), world={"hazards": hazards})
    chosen = [picture_site(observation, random.Random(n), Counter(seen=1))[1] for n in range(40)]
    assert set(chosen) == {"new", None} and chosen.count("new") > 25
    near = [picture_site(observation, random.Random(n), Counter(seen=1), home=(0.0, 0.0, 0.0))[1] for n in range(40)]
    assert set(near) == {"seen", None}  # "new" is beyond this drone's reach
