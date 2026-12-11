from __future__ import annotations

import importlib.util
import json
from pathlib import Path

import pytest
from aerosentinel.autonomy import train_unreal_rl


def test_evaluate_uses_deterministic_actions_and_disjoint_seed_sequence(monkeypatch, tmp_path):
    class FakeEnvironment:
        def __init__(self, _directory, **kwargs):
            self.kwargs = kwargs
            self.seeds = []
            self.closed = False
            instances.append(self)

        def reset(self, *, seed):
            self.seeds.append(seed)
            return object(), {"scenario_seed": seed}

        def step(self, action):
            assert action == "action"
            return object(), 2.5, True, False, {"is_success": True}

        def close(self):
            self.closed = True

    class FakeModel:
        def __init__(self):
            self.deterministic_flags = []

        def predict(self, _observation, *, deterministic):
            self.deterministic_flags.append(deterministic)
            return "action", None

    instances = []
    model = FakeModel()
    monkeypatch.setattr(train_unreal_rl, "_load_environment", lambda: FakeEnvironment)

    metrics = train_unreal_rl._evaluate(
        model,
        tmp_path,
        episodes=3,
        seed=10_000,
        bridge_timeout_seconds=5.0,
        bridge_poll_interval_seconds=0.02,
    )

    assert metrics["scenario_seeds"] == [10_000, 10_001, 10_002]
    assert metrics["episode_returns"] == [2.5, 2.5, 2.5]
    assert metrics["success_rate"] == 1.0
    assert metrics["deterministic"] is True
    assert model.deterministic_flags == [True, True, True]
    assert instances[0].closed
    assert instances[0].kwargs == {
        "bridge_timeout_seconds": 5.0,
        "bridge_poll_interval_seconds": 0.02,
    }


def test_evaluate_rejects_empty_episode_count():
    with pytest.raises(ValueError, match="episodes must be positive"):
        train_unreal_rl._evaluate(
            object(),
            Path("."),
            episodes=0,
            seed=1,
            bridge_timeout_seconds=5.0,
        )


def test_saved_policy_evaluation_includes_same_seed_random_baseline(monkeypatch, tmp_path):
    np = pytest.importorskip("numpy")

    class FakeEnvironment:
        def __init__(self, _directory, **_kwargs):
            self.action_space = type("FakeSpace", (), {"shape": (4,)})()

        def reset(self, *, seed):
            return [0.0] * 14, {"scenario_seed": seed}

        def step(self, action):
            return [0.0] * 14, float(action[0]), True, False, {"is_success": False}

        def close(self):
            pass

    class FakePolicy:
        def predict(self, _observation, *, deterministic):
            assert deterministic
            return np.zeros(4, dtype=np.float32), None

    class FakeTorch:
        @staticmethod
        def set_num_threads(_count):
            pass

    monkeypatch.setattr(train_unreal_rl, "_load_environment", lambda: FakeEnvironment)
    monkeypatch.setattr(train_unreal_rl, "_load_torch", FakeTorch)
    monkeypatch.setattr(
        train_unreal_rl, "_resolve_device", lambda _torch, _requested: type("Device", (), {"type": "cpu"})()
    )
    monkeypatch.setattr(train_unreal_rl, "_load_policy", lambda *_args, **_kwargs: FakePolicy())
    model_path = tmp_path / "policy.pt"
    args = train_unreal_rl._parser().parse_args([
        "evaluate",
        str(model_path),
        "--bridge-directory",
        str(tmp_path),
        "--episodes",
        "2",
        "--seed",
        "10",
        "--device",
        "cpu",
    ])

    train_unreal_rl._evaluate_saved(args)

    metrics = json.loads(model_path.with_suffix(".evaluation.json").read_text(encoding="utf-8"))
    assert metrics["scenario_seeds"] == metrics["random_baseline"]["scenario_seeds"] == [10, 11]
    assert metrics["random_baseline"]["deterministic"] is False
    assert metrics["policy_vs_random"]["same_scenario_seeds"] is True
    assert "mean_return_delta" in metrics["policy_vs_random"]


def test_random_baseline_uses_reproducible_bounded_actions(monkeypatch, tmp_path):
    np = pytest.importorskip("numpy")

    class FakeEnvironment:
        def __init__(self, _directory, **_kwargs):
            self.action_space = type("FakeSpace", (), {"shape": (4,)})()
            self.actions = []
            self.seeds = []
            self.closed = False
            instances.append(self)

        def reset(self, *, seed):
            self.seeds.append(seed)
            return object(), {"scenario_seed": seed}

        def step(self, action):
            self.actions.append(action.copy())
            return object(), 1.0, True, False, {"is_success": False}

        def close(self):
            self.closed = True

    instances = []
    monkeypatch.setattr(train_unreal_rl, "_load_environment", lambda: FakeEnvironment)

    first = train_unreal_rl._evaluate_random(
        tmp_path, episodes=2, seed=500, bridge_timeout_seconds=5.0,
    )
    second = train_unreal_rl._evaluate_random(
        tmp_path, episodes=2, seed=500, bridge_timeout_seconds=5.0,
    )

    assert first["scenario_seeds"] == second["scenario_seeds"] == [500, 501]
    assert first["deterministic"] is False
    assert np.array_equal(instances[0].actions, instances[1].actions)
    assert all(np.all((-1.0 <= action) & (action <= 1.0)) for action in instances[0].actions)
    assert all(environment.closed for environment in instances)


def test_training_defaults_use_correct_unreal_project_and_held_out_seed():
    args = train_unreal_rl._parser().parse_args(["train"])

    assert args.bridge_directory == Path(
        "unreal/AeroSentineal 5.8 - 5/Simulation/AgentBridge"
    )
    assert args.seed == 42
    assert args.eval_seed == 10_000
    assert args.gamma == 0.99
    assert args.orthogonal_init is False
    assert args.rollout_steps % args.batch_size == 0


def test_metrics_are_written_as_valid_json(tmp_path):
    path = tmp_path / "nested" / "evaluation.json"

    train_unreal_rl._write_metrics(path, {"success_rate": 0.5})

    assert json.loads(path.read_text(encoding="utf-8")) == {"success_rate": 0.5}
    assert not path.with_name(path.name + ".tmp").exists()


def test_training_seeds_are_read_from_monitor_episode_rows(tmp_path):
    path = tmp_path / "training.monitor.csv"
    path.write_text(
        '#{"t_start":0,"env_id":"UnrealDroneEnv"}\n'
        "r,l,t,is_success,scenario_seed\n"
        "2.5,12,1.2,True,42\n"
        "3.5,14,2.1,False,43\n",
        encoding="utf-8",
    )

    assert train_unreal_rl._read_training_scenario_seeds(path) == [42, 43]

def test_gae_bootstraps_truncation_without_crossing_episode_boundary():
    advantages, returns = train_unreal_rl._compute_gae(
        rewards=[1.0, 2.0],
        values=[0.2, 0.4],
        next_values=[0.5, 0.6],
        terminated=[False, True],
        done=[True, True],
        gamma=0.99,
        gae_lambda=0.95,
    )

    assert advantages == pytest.approx([1.295, 1.6])
    assert returns == pytest.approx([1.495, 2.0])


def test_pytorch_policy_emits_bounded_actions_and_finite_values():
    torch = pytest.importorskip("torch")
    torch.set_num_threads(1)
    policy = train_unreal_rl._build_policy(14, 4)

    actions, raw_actions, log_probabilities, values = policy.act(
        torch.zeros((3, 14), dtype=torch.float32)
    )

    assert actions.shape == (3, 4)
    assert raw_actions.shape == (3, 4)
    assert torch.all(actions >= -1.0)
    assert torch.all(actions <= 1.0)
    assert torch.isfinite(log_probabilities).all()
    assert torch.isfinite(values).all()


def test_evaluation_seed_preflight_matches_bridge_seed_normalization():
    evaluation_seeds = train_unreal_rl._evaluation_scenario_seeds(2_147_483_646, 3)

    assert evaluation_seeds == [2_147_483_646, 0, 1]
    with pytest.raises(ValueError, match="evaluation seeds overlap"):
        train_unreal_rl._reject_seed_overlap([0, 42], evaluation_seeds)


def test_train_runs_native_torch_ppo_and_evaluates_held_out_seeds(monkeypatch, tmp_path):
    torch = pytest.importorskip("torch")

    class FakeSpace:
        def __init__(self, shape):
            self.shape = shape

    class FakeEnvironment:
        def __init__(self, *_args, **_kwargs):
            self.observation_space = FakeSpace((14,))
            self.action_space = FakeSpace((4,))
            self.next_seed = 41
            self.current_seed = 41
            self.closed = False
            instances.append(self)

        def reset(self, *, seed=None):
            if seed is not None:
                self.next_seed = seed
            else:
                self.next_seed += 1
            self.current_seed = self.next_seed
            return [0.0] * 14, {"scenario_seed": self.current_seed}

        def step(self, action):
            assert len(action) == 4
            return [0.0] * 14, 1.0, True, False, {"is_success": True}

        def close(self):
            self.closed = True

    instances = []
    monkeypatch.setattr(train_unreal_rl, "_load_environment", lambda: FakeEnvironment)
    output = tmp_path / "policy"
    args = train_unreal_rl._parser().parse_args(
        [
            "train",
            "--bridge-directory",
            str(tmp_path),
            "--output",
            str(output),
            "--timesteps",
            "4",
            "--eval-episodes",
            "2",
            "--seed",
            "42",
            "--eval-seed",
            "10000",
            "--rollout-steps",
            "2",
            "--batch-size",
            "2",
            "--epochs",
            "1",
            "--checkpoint-every",
            "2",
            "--device",
            "cpu",
        ]
    )

    train_unreal_rl._train(args)

    metrics = json.loads(output.with_suffix(".metrics.json").read_text(encoding="utf-8"))
    assert len(instances) == 3
    assert all(environment.closed for environment in instances)
    assert metrics["training_scenario_seeds"] == [42, 43, 44, 45]
    assert metrics["scenario_seeds"] == [10_000, 10_001]
    assert metrics["training_timesteps"] == 4
    assert metrics["training_updates"] == 2
    assert metrics["training_success_rate"] == 1.0
    assert metrics["success_rate"] == 1.0
    assert metrics["random_baseline"]["scenario_seeds"] == metrics["scenario_seeds"]
    assert metrics["random_baseline"]["deterministic"] is False
    assert metrics["trained_vs_random"] == {
        "mean_return_delta": 0.0,
        "success_rate_delta": 0.0,
        "same_scenario_seeds": True,
    }
    assert metrics["training_config"]["algorithm"] == "PyTorch PPO"
    assert output.with_suffix(".pt").is_file()
    assert not output.with_suffix(".zip").exists()
    checkpoint = torch.load(
        output.with_suffix(".pt"),
        map_location="cpu",
        weights_only=True,
    )
    assert checkpoint["step"] == 4
    assert "log_std" in checkpoint["model_state_dict"]


def test_embedded_adapter_delegates_to_canonical_env_and_current_project():
    pytest.importorskip("gymnasium")
    adapter_path = (
        Path(__file__).resolve().parents[2]
        / "unreal"
        / "AeroSentineal 5.8 - 5"
        / "Content"
        / "Python"
        / "aero_env_bridge.py"
    )
    spec = importlib.util.spec_from_file_location("aero_env_bridge", adapter_path)
    assert spec is not None and spec.loader is not None
    adapter = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(adapter)

    environment = adapter.AeroEnv()

    assert isinstance(environment, train_unreal_rl._load_environment())
    assert environment.bridge.directory == (
        adapter.PROJECT_DIR / "Simulation" / "AgentBridge"
    )
    environment.close()
