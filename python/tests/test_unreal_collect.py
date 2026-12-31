import random
import sys
from pathlib import Path
from types import SimpleNamespace

import numpy as np
import pytest
from aerosentinel.datagen.unreal_collect import collect_run, hazard_sites, main, orbit_command

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "scripts"))
from build_unreal_yolo_dataset import clear_previous_build, validation_runs  # noqa: E402


def _observation(position, *, yaw=0.0, ground=60.0, ahead=100.0, seconds=0.0, step=0):
    values = [0.0] * 21
    values[19], values[20] = ground, ahead
    return SimpleNamespace(position=position, yaw=yaw, values=values, episode_seconds=seconds, step=step,
                           crashed=False, battery_pct=90.0, scenario_run_id="run", world={"hazards": []})


def _with_hazards(*types):
    observation = _observation((0.0, 0.0, 6_000.0))
    observation.world["hazards"] = [{"type": kind, "at": [20_000.0 * index, 0.0, 0.0]} for index, kind in enumerate(types)]
    return observation


def test_sites_can_skip_a_type_and_quiet_worlds_still_get_visits():
    observation = _with_hazards("Flood", "Earthquake", "Landslide", "ForestFire")
    assert [site[0] for site in hazard_sites(observation, random.Random(1))] == [0.0, 20_000.0, 40_000.0, 60_000.0]
    assert [site[0] for site in hazard_sites(observation, random.Random(1), skip=("Earthquake",))] == [0.0, 40_000.0, 60_000.0]
    assert len(hazard_sites(_with_hazards(), random.Random(1))) == 3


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


def test_validation_share_is_exact_and_never_empties_a_split():
    runs = [f"run-{index}" for index in range(10)]
    assert len(validation_runs(runs, 0.2)) == 2
    assert validation_runs(runs, 0.2) == validation_runs(runs[::-1], 0.2)
    assert len(validation_runs(runs[:2], 0.2)) == 1
    assert validation_runs(runs, 0.0) == set()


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
