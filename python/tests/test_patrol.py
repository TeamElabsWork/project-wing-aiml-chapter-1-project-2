import numpy as np
import pytest
from aerosentinel.autonomy import patrol_env
from aerosentinel.autonomy.patrol_env import (
    CROP,
    DECISIONS,
    MAP_CHANNELS,
    MOVES,
    VECTOR_SIZE,
    PatrolWorld,
    SweepPilot,
    Worlds,
    life_stage,
    summarise,
)

STAY = int(np.flatnonzero((MOVES == 0).all(1))[0])


def _worlds(*hazards, count=1):
    """Flat, clear, dry worlds with the given (class, x, y, start, severity) hazards."""
    survey = np.zeros((961, 6))
    survey[:, 5] = 1
    timeline = np.tile([0.0, 2.0, 20.0, 25000.0, 0.1, 0.2, 0.3, 0.0, 0.1], (count, DECISIONS, 1))
    rows = np.full((count, 5, 6), -1.0)
    for slot, (kind, x, y, start, severity) in enumerate(hazards):
        rows[:, slot] = (kind, x, y, 0.0, start, severity)
    return Worlds(np.arange(count) + 5, timeline, rows, np.full(count, 9.0), survey, np.zeros(3))


@pytest.fixture
def no_lookalikes(monkeypatch):
    monkeypatch.setattr(patrol_env, "_LOOKALIKES", 0)


def _finish(env, reports=lambda _: 0):
    while not env.finished:
        env.step(np.array([STAY]), np.array([reports(env)]))
    return env.finished[0]


def test_what_the_policy_sees_has_the_declared_shape_and_no_truth(no_lookalikes):
    env = PatrolWorld(_worlds((1, 400.0, 0.0, 50.0, 1.0), count=3), 3)
    maps, vector, possible = env.observe()
    assert maps.shape == (3, MAP_CHANNELS, CROP, CROP) and vector.shape == (3, VECTOR_SIZE)
    assert np.isfinite(maps).all() and np.isfinite(vector).all()
    assert possible[:, 0].all() and not possible[:, 1:].any()
    # A hazard out of sight and out of the instruments' reach leaves no mark on what the policy sees.
    quiet = PatrolWorld(_worlds(count=3), 3)
    for _ in range(20):
        env.step(np.full(3, STAY), np.zeros(3, dtype=int))
        quiet.step(np.full(3, STAY), np.zeros(3, dtype=int))
    assert not env.evidence.any() and not env.observe()[2][:, 1:].any()


def test_a_seen_hazard_is_reported_once_and_early_reports_pay_more(no_lookalikes):
    def patrol(wait):
        env = PatrolWorld(_worlds((1, 40.0, 30.0, 20.0, 1.0)), 1, seed=1, worlds_once=True)
        return _finish(env, lambda e: 2 if e.time[0] >= wait else 0)

    early, late = patrol(12), patrol(40)
    for result in (early, late):
        assert (result["reported"], result["missed"]) == (1, 0)
    assert early["return"] > late["return"]


def test_missed_and_false_reports_cost(no_lookalikes):
    silent = _finish(PatrolWorld(_worlds((2, 300.0, 300.0, 20.0, 1.0)), 1, worlds_once=True))
    assert silent["missed"] == 1 and silent["return"] == pytest.approx(-0.6)

    env = PatrolWorld(_worlds(), 1, worlds_once=True)
    env.evidence[0, 3, 7, 7] = 2.0
    env._best = None
    reward, _ = env.step(np.array([STAY]), np.array([4]))
    assert reward[0] == pytest.approx(-0.7, abs=0.05) and env.tally[0, 1] == 1
    assert not env.observe()[2][0, 4]  # the same sighting is not offered twice


def test_worlds_are_replayed_the_same_and_survive_saving(tmp_path):
    worlds = _worlds((0, 100.0, 0.0, 30.0, 0.8), count=4)
    worlds.save(tmp_path / "worlds.npz")
    pilot = SweepPilot(1.0, 1)
    results = []
    for source in (worlds, Worlds.load(tmp_path / "worlds.npz")):
        env = PatrolWorld(source, 4, seed=3, worlds_once=True)
        while len(env.finished) < 4:
            env.step(*pilot(env))
        results.append(env.finished)
    assert results[0] == results[1]
    assert summarise(results[0])["hazards"] == 4


def test_the_sweep_covers_the_area(no_lookalikes):
    env, pilot = PatrolWorld(_worlds(), 1, worlds_once=True), SweepPilot(1.0, 1)
    seen = np.zeros_like(env.unseen[0], dtype=bool)
    while not env.finished:
        env.step(*pilot(env))
        seen |= env.unseen[0] == 0
    inside = np.linalg.norm(env.cells, axis=-1) <= 500
    assert seen[inside].mean() > 0.7


def test_a_hazard_grows_then_fades():
    growth, visible = life_stage(np.full(4, 1), np.array([0.0, 100.0, 250.0, 546.0]))
    assert growth[0] == 0 and 0 < growth[1] < growth[2] == 1 and growth[3] == 0
    assert visible[2] == 1 and visible[3] == 0


def test_plans_from_unreal_are_turned_into_metres_from_the_dock():
    reply = {"survey": [[1000.0, 0.1, 0.0, 2, 0, 1]] * 961, "plans": [
        {"seed": 9, "start_hour": 8.0, "timeline": [[0.0] * 9] * DECISIONS, "hazards": [[2, 11_000.0, -4_000.0, 1_000.0, 60.0, 0.7]]}]}
    worlds = Worlds.from_replies([reply], (1_000.0, 1_000.0, 0.0))
    assert worlds.hazards[0, 0] == pytest.approx([2, 100.0, -50.0, 10.0, 60.0, 0.7])
    assert (worlds.hazards[0, 1:, 0] == -1).all()
    assert worlds.ground_m(np.array([[13.0, -200.0]])) == pytest.approx([10.0])


def test_the_agent_only_reports_what_it_has_seen(no_lookalikes):
    torch = pytest.importorskip("torch")
    from aerosentinel.autonomy.train_patrol import PatrolPolicy

    env = PatrolWorld(_worlds(count=2), 2)
    policy = PatrolPolicy().eval()
    with torch.no_grad():
        policy.report[-1].bias[:] = 5.0
    move, report = policy.decide(env)
    assert move.shape == (2,) and (report == 0).all()
