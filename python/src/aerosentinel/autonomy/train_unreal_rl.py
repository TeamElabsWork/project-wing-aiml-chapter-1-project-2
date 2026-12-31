"""Train or evaluate a PyTorch PPO policy against a running Unreal simulation."""
from __future__ import annotations

import argparse
import csv
import json
import math
import re
import time
from collections import deque
from contextlib import nullcontext
from pathlib import Path
from typing import Any


def _load_torch() -> Any:
    try:
        import torch
    except ImportError as exc:
        raise RuntimeError(
            'PyTorch is missing; install with: '
            'python -m pip install -e packages/schemas -e "python[rl]"'
        ) from exc
    return torch


def _load_environment() -> Any:
    try:
        from aerosentinel.autonomy.rl_env import UnrealDroneEnv
    except ImportError as exc:
        raise RuntimeError(
            'Gymnasium dependencies are missing; install with: '
            'python -m pip install -e packages/schemas -e "python[rl]"'
        ) from exc
    return UnrealDroneEnv


def _make_environment(args: argparse.Namespace) -> Any:
    options = {} if args.bridge_port is None else {"bridge_port": args.bridge_port}
    return _load_environment()(
        args.bridge_directory,
        bridge_timeout_seconds=args.bridge_timeout,
        bridge_poll_interval_seconds=args.bridge_poll_interval,
        **options,
    )


def _reset_with_retry(environment: Any, *, seed: int | None = None, wait_seconds: float = 60.0) -> Any:
    """Start an episode, allowing for a simulation that was stalled or is still coming back."""
    deadline = time.monotonic() + wait_seconds
    while True:
        try:
            return environment.reset(seed=seed) if seed is not None else environment.reset()
        except OSError as exc:  # TimeoutError and ConnectionError included
            if time.monotonic() >= deadline:
                raise RuntimeError(f"The Unreal simulation stopped answering: {exc}") from exc
            time.sleep(1.0)


def _checkpoints(output: Path) -> list[tuple[int, Path]]:
    pattern = re.compile(re.escape(output.stem) + r"_(\d+)_steps\.pt")
    directory = output.parent / (output.stem + "-checkpoints")
    found = [(pattern.fullmatch(path.name), path) for path in directory.glob("*.pt")]
    return sorted((int(match[1]), path) for match, path in found if match)


def _resolve_device(torch: Any, requested: str) -> Any:
    if requested == "cuda":
        if not torch.cuda.is_available():
            raise RuntimeError("CUDA was requested but is not available")
        return torch.device("cuda")
    if requested == "auto":
        return torch.device("cuda" if torch.cuda.is_available() else "cpu")
    return torch.device(requested)


def _build_policy(
    observation_size: int,
    action_size: int,
    *,
    orthogonal_init: bool = False,
) -> Any:
    torch = _load_torch()
    nn = torch.nn

    class ActorCritic(nn.Module):
        def __init__(self) -> None:
            super().__init__()
            self.actor = nn.Sequential(
                nn.Linear(observation_size, 64),
                nn.Tanh(),
                nn.Linear(64, 64),
                nn.Tanh(),
                nn.Linear(64, action_size),
            )
            self.critic = nn.Sequential(
                nn.Linear(observation_size, 64),
                nn.Tanh(),
                nn.Linear(64, 64),
                nn.Tanh(),
                nn.Linear(64, 1),
            )
            self.log_std = nn.Parameter(torch.full((action_size,), -0.5))
            if orthogonal_init:
                for module in self.modules():
                    if isinstance(module, nn.Linear):
                        nn.init.orthogonal_(module.weight, gain=math.sqrt(2))
                        nn.init.zeros_(module.bias)
                nn.init.orthogonal_(self.actor[-1].weight, gain=0.01)
                nn.init.orthogonal_(self.critic[-1].weight, gain=1.0)

        def _distribution(self, observations: Any) -> Any:
            mean = self.actor(observations)
            standard_deviation = self.log_std.clamp(-5.0, 2.0).exp().expand_as(mean)
            return torch.distributions.Normal(mean, standard_deviation)

        @staticmethod
        def _squashed_log_probability(distribution: Any, raw_actions: Any) -> Any:
            actions = torch.tanh(raw_actions)
            correction = torch.log(torch.clamp(1.0 - actions.square(), min=1e-6))
            return (distribution.log_prob(raw_actions) - correction).sum(dim=-1)

        def act(self, observations: Any) -> tuple[Any, Any, Any, Any]:
            distribution = self._distribution(observations)
            raw_actions = distribution.sample()
            actions = torch.tanh(raw_actions)
            log_probability = self._squashed_log_probability(distribution, raw_actions)
            values = self.critic(observations).squeeze(-1)
            return actions, raw_actions, log_probability, values

        def evaluate_actions(self, observations: Any, raw_actions: Any) -> tuple[Any, Any, Any]:
            distribution = self._distribution(observations)
            log_probability = self._squashed_log_probability(distribution, raw_actions)
            entropy = distribution.entropy().sum(dim=-1)
            values = self.critic(observations).squeeze(-1)
            return log_probability, entropy, values

        def value(self, observations: Any) -> Any:
            return self.critic(observations).squeeze(-1)

        def predict(self, observation: Any, *, deterministic: bool = True) -> tuple[Any, None]:
            device = next(self.parameters()).device
            observation_tensor = torch.as_tensor(
                observation,
                dtype=torch.float32,
                device=device,
            )
            is_single = observation_tensor.ndim == 1
            if is_single:
                observation_tensor = observation_tensor.unsqueeze(0)
            with torch.no_grad():
                if deterministic:
                    actions = torch.tanh(self.actor(observation_tensor))
                else:
                    actions = torch.tanh(self._distribution(observation_tensor).sample())
            result = actions.cpu().numpy()
            return (result[0] if is_single else result), None

    return ActorCritic()


def _compute_gae(
    rewards: list[float],
    values: list[float],
    next_values: list[float],
    terminated: list[bool],
    done: list[bool],
    *,
    gamma: float,
    gae_lambda: float,
) -> tuple[list[float], list[float]]:
    advantages = [0.0] * len(rewards)
    last_advantage = 0.0
    for index in reversed(range(len(rewards))):
        bootstrap = 0.0 if terminated[index] else 1.0
        continuation = 0.0 if done[index] else 1.0
        delta = (
            rewards[index]
            + gamma * next_values[index] * bootstrap
            - values[index]
        )
        last_advantage = (
            delta + gamma * gae_lambda * continuation * last_advantage
        )
        advantages[index] = last_advantage
    returns = [advantage + value for advantage, value in zip(advantages, values)]
    return advantages, returns


def _update_policy(
    torch: Any,
    policy: Any,
    optimizer: Any,
    rollout: dict[str, list[Any]],
    *,
    gamma: float,
    gae_lambda: float,
    clip_range: float,
    entropy_coefficient: float,
    batch_size: int,
    epochs: int,
    device: Any,
    random_generator: Any,
) -> dict[str, float]:
    import numpy as np

    advantages, returns = _compute_gae(
        rollout["rewards"],
        rollout["values"],
        rollout["next_values"],
        rollout["terminated"],
        rollout["done"],
        gamma=gamma,
        gae_lambda=gae_lambda,
    )
    observations = torch.as_tensor(
        np.asarray(rollout["observations"], dtype=np.float32),
        device=device,
    )
    raw_actions = torch.as_tensor(
        np.asarray(rollout["raw_actions"], dtype=np.float32),
        device=device,
    )
    old_log_probabilities = torch.as_tensor(
        rollout["log_probabilities"],
        dtype=torch.float32,
        device=device,
    )
    advantage_tensor = torch.as_tensor(advantages, dtype=torch.float32, device=device)
    return_tensor = torch.as_tensor(returns, dtype=torch.float32, device=device)
    advantage_tensor = (advantage_tensor - advantage_tensor.mean()) / (
        advantage_tensor.std(unbiased=False) + 1e-8
    )

    policy_losses: list[float] = []
    value_losses: list[float] = []
    entropies: list[float] = []
    approximate_kls: list[float] = []
    count = len(rollout["rewards"])
    for _ in range(epochs):
        indices = random_generator.permutation(count)
        for start in range(0, count, batch_size):
            batch_indices = torch.as_tensor(
                indices[start : start + batch_size],
                dtype=torch.long,
                device=device,
            )
            log_probabilities, entropy, values = policy.evaluate_actions(
                observations[batch_indices],
                raw_actions[batch_indices],
            )
            log_ratio = log_probabilities - old_log_probabilities[batch_indices]
            ratio = log_ratio.exp()
            unclipped_policy_loss = -advantage_tensor[batch_indices] * ratio
            clipped_policy_loss = -advantage_tensor[batch_indices] * torch.clamp(
                ratio,
                1.0 - clip_range,
                1.0 + clip_range,
            )
            policy_loss = torch.maximum(
                unclipped_policy_loss,
                clipped_policy_loss,
            ).mean()
            value_loss = 0.5 * (values - return_tensor[batch_indices]).square().mean()
            entropy_mean = entropy.mean()
            loss = (
                policy_loss
                + 0.5 * value_loss
                - entropy_coefficient * entropy_mean
            )

            optimizer.zero_grad(set_to_none=True)
            loss.backward()
            torch.nn.utils.clip_grad_norm_(policy.parameters(), max_norm=0.5)
            optimizer.step()

            policy_losses.append(float(policy_loss.detach().cpu()))
            value_losses.append(float(value_loss.detach().cpu()))
            entropies.append(float(entropy_mean.detach().cpu()))
            approximate_kls.append(
                float((((ratio - 1.0) - log_ratio).mean()).detach().cpu())
            )

    return {
        "policy_loss": sum(policy_losses) / len(policy_losses),
        "value_loss": sum(value_losses) / len(value_losses),
        "entropy": sum(entropies) / len(entropies),
        "approx_kl": sum(approximate_kls) / len(approximate_kls),
    }


def _save_policy(
    torch: Any,
    path: Path,
    policy: Any,
    optimizer: Any,
    *,
    step: int,
    observation_size: int,
    action_size: int,
    orthogonal_init: bool,
) -> None:
    temporary_path = path.with_name(path.name + ".tmp")
    torch.save(
        {
            "format_version": 1,
            "step": step,
            "observation_size": observation_size,
            "action_size": action_size,
            "orthogonal_init": orthogonal_init,
            "model_state_dict": policy.state_dict(),
            "optimizer_state_dict": optimizer.state_dict(),
        },
        temporary_path,
    )
    temporary_path.replace(path)


def _load_policy(
    torch: Any, path: Path, *, device: Any, expected_observation_size: int | None = None, optimizer: Any = None
) -> Any:
    """Load a policy for use, or, given an optimizer to fill, together with the state to train it further."""
    checkpoint = torch.load(path, map_location=device, weights_only=True)
    size = int(checkpoint["observation_size"])
    if expected_observation_size is not None and size != expected_observation_size:
        raise ValueError(
            f"{path} expects {size} observation values but the simulation provides {expected_observation_size}. "
            "It was trained on a different flight model; train a new policy"
        )
    policy = _build_policy(
        int(checkpoint["observation_size"]),
        int(checkpoint["action_size"]),
        orthogonal_init=bool(checkpoint["orthogonal_init"]),
    )
    policy.load_state_dict(checkpoint["model_state_dict"])
    policy.to(device)
    if optimizer is not None:
        optimizer = optimizer(policy.parameters())
        optimizer.load_state_dict(checkpoint["optimizer_state_dict"])
        return policy, optimizer, int(checkpoint["step"])
    policy.eval()
    return policy


def _evaluate(
    model: Any,
    bridge_directory: Path,
    *,
    episodes: int,
    seed: int,
    bridge_timeout_seconds: float,
    bridge_poll_interval_seconds: float = 0.005,
    **environment_options: Any,
) -> dict[str, Any]:
    if episodes <= 0:
        raise ValueError("episodes must be positive")
    Environment = _load_environment()
    environment = Environment(
        bridge_directory,
        bridge_timeout_seconds=bridge_timeout_seconds,
        bridge_poll_interval_seconds=bridge_poll_interval_seconds,
        **environment_options,
    )
    crashes = 0
    returns: list[float] = []
    lengths: list[int] = []
    successes: list[bool] = []
    scenario_seeds: list[int] = []
    evaluation_seeds = _evaluation_scenario_seeds(seed, episodes)
    try:
        for scenario_seed in evaluation_seeds:
            observation, reset_info = environment.reset(seed=scenario_seed)
            scenario_seeds.append(int(reset_info["scenario_seed"]))
            total_reward = 0.0
            length = 0
            while True:
                action, _ = model.predict(observation, deterministic=True)
                observation, reward, terminated, truncated, info = environment.step(action)
                total_reward += reward
                length += 1
                if terminated or truncated:
                    returns.append(total_reward)
                    lengths.append(length)
                    successes.append(bool(info["is_success"]))
                    crashes += bool(info.get("crashed", False))
                    break
    finally:
        environment.close()

    mean_return = sum(returns) / len(returns)
    variance = sum((value - mean_return) ** 2 for value in returns) / len(returns)
    return {
        "episodes": len(returns),
        "mean_return": mean_return,
        "std_return": math.sqrt(variance),
        "mean_episode_length": sum(lengths) / len(lengths),
        "successes": sum(successes),
        "success_rate": sum(successes) / len(successes),
        "crashes": crashes,
        "scenario_seeds": scenario_seeds,
        "episode_returns": returns,
        "episode_lengths": lengths,
        "deterministic": True,
        "evaluation_seed": seed,
        "simulation_only": True,
        "deployable": False,
    }


def _evaluate_random(
    bridge_directory: Path,
    *,
    episodes: int,
    seed: int,
    bridge_timeout_seconds: float,
    bridge_poll_interval_seconds: float = 0.005,
    **environment_options: Any,
) -> dict[str, Any]:
    import numpy as np

    if episodes <= 0:
        raise ValueError("episodes must be positive")
    Environment = _load_environment()
    environment = Environment(
        bridge_directory,
        bridge_timeout_seconds=bridge_timeout_seconds,
        bridge_poll_interval_seconds=bridge_poll_interval_seconds,
        **environment_options,
    )
    crashes = 0
    action_rng = np.random.default_rng(seed)
    returns: list[float] = []
    lengths: list[int] = []
    successes: list[bool] = []
    evaluation_seeds = _evaluation_scenario_seeds(seed, episodes)
    try:
        for scenario_seed in evaluation_seeds:
            observation, _ = environment.reset(seed=scenario_seed)
            total_reward = 0.0
            length = 0
            while True:
                action = action_rng.uniform(
                    -1.0,
                    1.0,
                    size=environment.action_space.shape,
                ).astype(np.float32)
                observation, reward, terminated, truncated, info = environment.step(action)
                total_reward += reward
                length += 1
                if terminated or truncated:
                    returns.append(total_reward)
                    lengths.append(length)
                    successes.append(bool(info["is_success"]))
                    crashes += bool(info.get("crashed", False))
                    break
    finally:
        environment.close()

    mean_return = sum(returns) / len(returns)
    variance = sum((value - mean_return) ** 2 for value in returns) / len(returns)
    return {
        "episodes": len(returns),
        "mean_return": mean_return,
        "std_return": math.sqrt(variance),
        "mean_episode_length": sum(lengths) / len(lengths),
        "successes": sum(successes),
        "success_rate": sum(successes) / len(successes),
        "crashes": crashes,
        "scenario_seeds": evaluation_seeds,
        "episode_returns": returns,
        "episode_lengths": lengths,
        "deterministic": False,
        "random_policy_seed": seed,
        "simulation_only": True,
        "deployable": False,
    }


def _write_metrics(path: Path, metrics: dict[str, Any]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary_path = path.with_name(path.name + ".tmp")
    temporary_path.write_text(
        json.dumps(metrics, indent=2, allow_nan=False) + "\n",
        encoding="utf-8",
    )
    temporary_path.replace(path)


def _read_training_scenario_seeds(path: Path) -> list[int]:
    with path.open(encoding="utf-8", newline="") as monitor_file:
        rows = (line for line in monitor_file if not line.startswith("#"))
        return [int(row["scenario_seed"]) for row in csv.DictReader(rows)]


def _evaluation_scenario_seeds(seed: int, episodes: int) -> list[int]:
    return [(seed + episode) % 2_147_483_647 for episode in range(episodes)]


def _reject_seed_overlap(training_seeds: list[int], evaluation_seeds: list[int]) -> None:
    overlap = set(training_seeds).intersection(evaluation_seeds)
    if overlap:
        raise ValueError(
            "evaluation seeds overlap completed training episodes: "
            + ", ".join(str(seed) for seed in sorted(overlap))
            + "; choose another --eval-seed"
        )


def _compare_with_random(
    metrics: dict[str, Any],
    bridge_directory: Path,
    *,
    episodes: int,
    seed: int,
    bridge_timeout_seconds: float,
    bridge_poll_interval_seconds: float,
    **environment_options: Any,
) -> dict[str, Any]:
    random_baseline = _evaluate_random(
        bridge_directory,
        episodes=episodes,
        seed=seed,
        bridge_timeout_seconds=bridge_timeout_seconds,
        bridge_poll_interval_seconds=bridge_poll_interval_seconds,
        **environment_options,
    )
    comparison = {
        "mean_return_delta": metrics["mean_return"] - random_baseline["mean_return"],
        "success_rate_delta": metrics["success_rate"] - random_baseline["success_rate"],
        "same_scenario_seeds": metrics["scenario_seeds"] == random_baseline["scenario_seeds"],
    }
    metrics["random_baseline"] = random_baseline
    metrics["policy_vs_random"] = comparison
    return comparison


def _protect_earlier_run(output: Path, *, resume: bool) -> None:
    """Stop before anything is started if this command would replace an earlier run's results."""
    checkpoints = _checkpoints(output)
    if resume:
        if not checkpoints and output.with_suffix(".pt").exists():
            raise SystemExit(f"{output} is a finished run without checkpoints, so it cannot be continued. "
                             "Choose another --output")
    elif checkpoints or output.with_suffix(".pt").exists() or output.with_suffix(".monitor.csv").exists():
        raise SystemExit(f"{output} already holds a training run. Add --resume to continue it, or choose another --output")


def _train(args: argparse.Namespace) -> None:
    import numpy as np

    torch = _load_torch()
    device = _resolve_device(torch, args.device)
    if device.type == "cpu":
        torch.set_num_threads(1)

    output = args.output.resolve()
    output.parent.mkdir(parents=True, exist_ok=True)
    model_path = output.with_suffix(".pt")
    best_path = output.parent / f"{output.stem}-best.pt"
    monitor_path = output.with_suffix(".monitor.csv")
    checkpoints = _checkpoints(output)
    _protect_earlier_run(output, resume=args.resume)
    if args.resume and not checkpoints:
        print(f"No checkpoint of {output.stem} yet; starting from the beginning", flush=True)

    summary_writer = None
    if args.tensorboard_log:
        try:
            from torch.utils.tensorboard import SummaryWriter
        except ImportError as exc:
            raise RuntimeError(
                "TensorBoard logging requires tensorboard; install it with "
                "`python -m pip install tensorboard`."
            ) from exc
        summary_writer = SummaryWriter(str(args.tensorboard_log))

    environment = _make_environment(args)
    observation_size = int(environment.observation_space.shape[0])
    action_size = int(environment.action_space.shape[0])

    def make_optimizer(parameters: Any) -> Any:
        return torch.optim.Adam(parameters, lr=args.learning_rate)

    first_step = 0
    training_scenario_seeds: list[int] = []
    if checkpoints:
        policy, optimizer, first_step = _load_policy(
            torch, checkpoints[-1][1], device=device, expected_observation_size=observation_size,
            optimizer=make_optimizer,
        )
        if monitor_path.exists():
            training_scenario_seeds = _read_training_scenario_seeds(monitor_path)
        print(f"Resuming from {checkpoints[-1][1].name}", flush=True)
    # A resumed run must not replay the scenarios and noise it started with.
    run_seed = (args.seed + first_step) % 2_147_483_647
    torch.manual_seed(run_seed)
    if device.type == "cuda":
        torch.cuda.manual_seed_all(run_seed)
    random_generator = np.random.default_rng(run_seed)
    if not checkpoints:
        policy = _build_policy(observation_size, action_size, orthogonal_init=args.orthogonal_init).to(device)
        optimizer = make_optimizer(policy.parameters())

    checkpoint_directory = output.parent / (output.stem + "-checkpoints")
    checkpoint_directory.mkdir(parents=True, exist_ok=True)

    def save(path: Path, step: int) -> None:
        _save_policy(
            torch, path, policy, optimizer, step=step, observation_size=observation_size,
            action_size=action_size, orthogonal_init=args.orthogonal_init,
        )

    def new_rollout() -> dict[str, list[Any]]:
        return {key: [] for key in ("observations", "raw_actions", "log_probabilities", "values", "rewards",
                                    "next_values", "terminated", "done")}

    continues_monitor = first_step > 0 and monitor_path.exists()
    monitor_file = monitor_path.open("a" if continues_monitor else "w", encoding="utf-8", newline="")
    monitor = csv.DictWriter(monitor_file, fieldnames=("r", "l", "t", "is_success", "scenario_seed"))
    if not continues_monitor:
        monitor_file.write('#{"env_id":"UnrealDroneEnv"}\n')
        monitor.writeheader()
        monitor_file.flush()

    completed_episode_returns: list[float] = []
    completed_episode_successes: list[bool] = []
    recent: deque[tuple[float, bool, bool]] = deque(maxlen=100)
    best_success = -1.0
    rollout = new_rollout()
    update_count = 0
    checkpoint_steps = first_step
    interruptions = 0
    timestep = first_step
    stopped = False
    training_started = time.monotonic()

    try:
        observation, reset_info = _reset_with_retry(environment, seed=run_seed)
        episode_seed = int(reset_info["scenario_seed"])
        episode_return = 0.0
        episode_length = 0
        episode_started = training_started = time.monotonic()
        while timestep < args.timesteps:
            observation_tensor = torch.as_tensor(
                observation,
                dtype=torch.float32,
                device=device,
            ).unsqueeze(0)
            with torch.no_grad():
                actions, raw_actions, log_probabilities, values = policy.act(
                    observation_tensor
                )
            action = actions[0].cpu().numpy()
            try:
                next_observation, reward, terminated, truncated, info = environment.step(action)
            except OSError as exc:
                # A sleeping laptop or a long stall costs this episode, not the whole run.
                interruptions += 1
                print(f"Episode dropped at step {timestep}: {exc}", flush=True)
                if rollout["done"]:
                    rollout["done"][-1] = True
                observation, reset_info = _reset_with_retry(environment)
                episode_seed = int(reset_info["scenario_seed"])
                episode_return, episode_length = 0.0, 0
                episode_started = time.monotonic()
                continue
            timestep += 1
            done = terminated or truncated
            next_observation_tensor = torch.as_tensor(
                next_observation,
                dtype=torch.float32,
                device=device,
            ).unsqueeze(0)
            with torch.no_grad():
                next_value = (
                    0.0
                    if terminated
                    else float(policy.value(next_observation_tensor)[0].cpu())
                )

            rollout["observations"].append(observation)
            rollout["raw_actions"].append(raw_actions[0].cpu().numpy())
            rollout["log_probabilities"].append(float(log_probabilities[0].cpu()))
            rollout["values"].append(float(values[0].cpu()))
            rollout["rewards"].append(float(reward))
            rollout["next_values"].append(next_value)
            rollout["terminated"].append(bool(terminated))
            rollout["done"].append(bool(done))
            episode_return += float(reward)
            episode_length += 1

            if done:
                completed_episode_returns.append(episode_return)
                episode_success = bool(info.get("is_success", False))
                completed_episode_successes.append(episode_success)
                recent.append((episode_return, episode_success, bool(info.get("crashed", False))))
                training_scenario_seeds.append(episode_seed)
                monitor.writerow(
                    {
                        "r": f"{episode_return:.6f}",
                        "l": episode_length,
                        "t": f"{time.monotonic() - episode_started:.6f}",
                        "is_success": episode_success,
                        "scenario_seed": episode_seed,
                    }
                )
                monitor_file.flush()
                observation, reset_info = _reset_with_retry(environment)
                episode_seed = int(reset_info["scenario_seed"])
                episode_return = 0.0
                episode_length = 0
                episode_started = time.monotonic()
            else:
                observation = next_observation

            if len(rollout["rewards"]) == args.rollout_steps or timestep == args.timesteps:
                update_metrics = _update_policy(
                    torch,
                    policy,
                    optimizer,
                    rollout,
                    gamma=args.gamma,
                    gae_lambda=args.gae_lambda,
                    clip_range=args.clip_range,
                    entropy_coefficient=args.entropy_coefficient,
                    batch_size=args.batch_size,
                    epochs=args.epochs,
                    device=device,
                    random_generator=random_generator,
                )
                update_count += 1
                rollout = new_rollout()
                success = sum(item[1] for item in recent) / len(recent) if recent else 0.0
                if len(recent) == recent.maxlen and success > best_success:
                    best_success = success
                    save(best_path, timestep)
                if summary_writer is not None:
                    for name, value in update_metrics.items():
                        summary_writer.add_scalar(f"train/{name}", value, timestep)
                    summary_writer.add_scalar("episodes/recent_success_rate", success, timestep)
                if update_count % args.log_interval == 0 or timestep == args.timesteps:
                    rate = (timestep - first_step) / max(time.monotonic() - training_started, 1e-6)
                    crashed = sum(item[2] for item in recent) / len(recent) if recent else 0.0
                    mean_return = sum(item[0] for item in recent) / len(recent) if recent else 0.0
                    print(
                        f"timesteps={timestep}/{args.timesteps} episodes={len(completed_episode_returns)} "
                        f"last {len(recent)}: success={success:.0%} crashed={crashed:.0%} return={mean_return:.2f} | "
                        f"value_loss={update_metrics['value_loss']:.4f} approx_kl={update_metrics['approx_kl']:.4f} | "
                        f"{rate:.0f} steps/s, {(args.timesteps - timestep) / rate / 60:.0f} min left",
                        flush=True,
                    )

            if timestep % args.checkpoint_every == 0:
                checkpoint_steps = timestep
                save(checkpoint_directory / f"{output.stem}_{timestep}_steps.pt", timestep)
        save(model_path, timestep)
    except KeyboardInterrupt:
        stopped = True
    except RuntimeError:
        # Whatever ended the run, keep what it learned.
        if timestep > first_step:
            save(checkpoint_directory / f"{output.stem}_{timestep}_steps.pt", timestep)
        raise
    finally:
        try:
            environment.close()
        except (OSError, ValueError, RuntimeError):
            pass  # The simulation may already be gone.
        monitor_file.close()
        if summary_writer is not None:
            summary_writer.close()
    if stopped:
        if timestep > first_step:
            save(checkpoint_directory / f"{output.stem}_{timestep}_steps.pt", timestep)
        print(f"Stopped at step {timestep}. Run the same command with --resume to continue.", flush=True)
        return

    training_elapsed = time.monotonic() - training_started
    _reject_seed_overlap(
        training_scenario_seeds,
        _evaluation_scenario_seeds(args.eval_seed, args.eval_episodes),
    )
    model = _load_policy(torch, model_path, device=device)
    options = {} if args.bridge_port is None else {"bridge_port": args.bridge_port}
    metrics = _evaluate(
        model,
        args.bridge_directory,
        episodes=args.eval_episodes,
        seed=args.eval_seed,
        bridge_timeout_seconds=args.bridge_timeout,
        bridge_poll_interval_seconds=args.bridge_poll_interval,
        **options,
    )
    _reject_seed_overlap(training_scenario_seeds, metrics["scenario_seeds"])
    trained_vs_random = _compare_with_random(
        metrics,
        args.bridge_directory,
        episodes=args.eval_episodes,
        seed=args.eval_seed,
        bridge_timeout_seconds=args.bridge_timeout,
        bridge_poll_interval_seconds=args.bridge_poll_interval,
        **options,
    )
    metrics["trained_vs_random"] = trained_vs_random
    metrics["training_scenario_seeds"] = training_scenario_seeds
    metrics["best_model_path"] = str(best_path) if best_path.exists() else None
    metrics["best_recent_success_rate"] = best_success if best_success >= 0 else None
    metrics["interruptions"] = interruptions
    metrics["resumed_from_step"] = first_step
    metrics["training_monitor_path"] = str(monitor_path)
    metrics["model_path"] = str(model_path)
    metrics["training_timesteps"] = args.timesteps
    metrics["training_updates"] = update_count
    metrics["training_episode_returns"] = completed_episode_returns
    metrics["training_success_rate"] = (
        sum(completed_episode_successes) / len(completed_episode_successes)
        if completed_episode_successes
        else None
    )
    metrics["training_seed"] = args.seed
    metrics["training_config"] = {
        "algorithm": "PyTorch PPO",
        "optimizer": "Adam",
        "rollout_steps": args.rollout_steps,
        "batch_size": args.batch_size,
        "epochs": args.epochs,
        "learning_rate": args.learning_rate,
        "gamma": args.gamma,
        "gae_lambda": args.gae_lambda,
        "entropy_coefficient": args.entropy_coefficient,
        "clip_range": args.clip_range,
        "orthogonal_init": args.orthogonal_init,
        "checkpoint_every": args.checkpoint_every,
        "last_checkpoint_step": checkpoint_steps,
        "bridge_timeout_seconds": args.bridge_timeout,
        "bridge_poll_interval_seconds": args.bridge_poll_interval,
        "tensorboard_log": str(args.tensorboard_log) if args.tensorboard_log else None,
        "device": str(device),
        "elapsed_seconds": training_elapsed,
    }
    metrics["scenario"] = "Unreal simulation; not real-flight validated"
    metrics_path = output.with_suffix(".metrics.json")
    _write_metrics(metrics_path, metrics)
    print(json.dumps(metrics, indent=2))
    print(f"Saved PyTorch model: {model_path}")
    print(f"Saved evaluation report: {metrics_path}")


def _evaluate_saved(args: argparse.Namespace) -> None:
    torch = _load_torch()
    device = _resolve_device(torch, args.device)
    if device.type == "cpu":
        torch.set_num_threads(1)
    from aerosentinel.autonomy.rl_env import OBSERVATION_SIZE

    options = {} if args.bridge_port is None else {"bridge_port": args.bridge_port}
    model = _load_policy(torch, args.model, device=device, expected_observation_size=OBSERVATION_SIZE)
    metrics = _evaluate(
        model,
        args.bridge_directory,
        episodes=args.episodes,
        seed=args.seed,
        bridge_timeout_seconds=args.bridge_timeout,
        bridge_poll_interval_seconds=args.bridge_poll_interval,
        **options,
    )
    _compare_with_random(
        metrics,
        args.bridge_directory,
        episodes=args.episodes,
        seed=args.seed,
        bridge_timeout_seconds=args.bridge_timeout,
        bridge_poll_interval_seconds=args.bridge_poll_interval,
        **options,
    )
    metrics["model_path"] = str(args.model.resolve())
    metrics["scenario"] = "Unreal simulation; not real-flight validated"
    metrics_path = args.metrics or args.model.with_suffix(".evaluation.json")
    _write_metrics(metrics_path, metrics)
    print(json.dumps(metrics, indent=2))
    print(f"Saved evaluation report: {metrics_path}")


def _positive_int(value: str) -> int:
    parsed = int(value)
    if parsed <= 0:
        raise argparse.ArgumentTypeError("must be a positive integer")
    return parsed


def _nonnegative_int(value: str) -> int:
    parsed = int(value)
    if parsed < 0:
        raise argparse.ArgumentTypeError("must be a non-negative integer")
    return parsed


def _positive_float(value: str) -> float:
    parsed = float(value)
    if not math.isfinite(parsed) or parsed <= 0:
        raise argparse.ArgumentTypeError("must be a finite positive number")
    return parsed


def _unit_interval(value: str) -> float:
    parsed = float(value)
    if not math.isfinite(parsed) or not 0 <= parsed <= 1:
        raise argparse.ArgumentTypeError("must be a finite number between 0 and 1")
    return parsed


def _nonnegative_float(value: str) -> float:
    parsed = float(value)
    if not math.isfinite(parsed) or parsed < 0:
        raise argparse.ArgumentTypeError("must be a finite non-negative number")
    return parsed


def _add_simulation_arguments(parser: argparse.ArgumentParser) -> None:
    parser.add_argument("--launch", action="store_true",
                        help="start a headless Unreal simulation for this command and stop it afterwards")
    parser.add_argument("--engine", type=Path, help="UE 5.8 folder, if --launch does not find it")
    parser.add_argument("--bridge-port", type=_positive_int,
                        help="use the socket of a simulation started with -AeroBridgePort")


def _parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Simulation-only PyTorch PPO training/evaluation for Unreal."
    )
    commands = parser.add_subparsers(dest="command", required=True)

    train = commands.add_parser("train", help="train PPO and evaluate the saved policy")
    train.add_argument(
        "--bridge-directory",
        type=Path,
        default=Path("unreal/AeroSentineal 5.8 - 5/Simulation/AgentBridge"),
    )
    train.add_argument("--output", type=Path, default=Path("models/aerosentinel-unreal-ppo"))
    train.add_argument("--timesteps", type=_positive_int, default=1_000_000)
    train.add_argument("--eval-episodes", type=_positive_int, default=10)
    train.add_argument("--seed", type=_nonnegative_int, default=42)
    train.add_argument("--eval-seed", type=_nonnegative_int, default=10_000)
    train.add_argument("--rollout-steps", type=_positive_int, default=2048)
    train.add_argument("--batch-size", type=_positive_int, default=256)
    train.add_argument("--epochs", type=_positive_int, default=10)
    train.add_argument("--checkpoint-every", type=_positive_int, default=20_000)
    train.add_argument("--resume", action="store_true", help="continue from the newest checkpoint of --output")
    train.add_argument("--learning-rate", type=_positive_float, default=3e-4)
    train.add_argument("--gamma", type=_unit_interval, default=0.99)
    train.add_argument("--gae-lambda", type=_unit_interval, default=0.95)
    train.add_argument("--entropy-coefficient", type=_nonnegative_float, default=0.0)
    train.add_argument("--clip-range", type=_positive_float, default=0.2)
    train.add_argument(
        "--orthogonal-init",
        action="store_true",
        help="use orthogonal layer initialization instead of PyTorch defaults",
    )
    train.add_argument("--log-interval", type=_positive_int, default=10)
    train.add_argument("--tensorboard-log", type=Path)
    train.add_argument("--bridge-timeout", type=_positive_float, default=5.0)
    train.add_argument("--bridge-poll-interval", type=_positive_float, default=0.005)
    train.add_argument("--device", choices=("auto", "cpu", "cuda"), default="cpu")
    _add_simulation_arguments(train)
    train.set_defaults(handler=_train)

    evaluate = commands.add_parser("evaluate", help="evaluate an existing PyTorch checkpoint")
    evaluate.add_argument("model", type=Path)
    evaluate.add_argument(
        "--bridge-directory",
        type=Path,
        default=Path("unreal/AeroSentineal 5.8 - 5/Simulation/AgentBridge"),
    )
    evaluate.add_argument("--episodes", type=_positive_int, default=20)
    evaluate.add_argument("--seed", type=_nonnegative_int, default=10_000)
    evaluate.add_argument("--bridge-timeout", type=_positive_float, default=5.0)
    evaluate.add_argument("--bridge-poll-interval", type=_positive_float, default=0.005)
    evaluate.add_argument("--device", choices=("auto", "cpu", "cuda"), default="cpu")
    evaluate.add_argument("--metrics", type=Path)
    _add_simulation_arguments(evaluate)
    evaluate.set_defaults(handler=_evaluate_saved)
    return parser


def main() -> None:
    args = _parser().parse_args()
    if args.command == "train":
        if args.rollout_steps < 2:
            raise SystemExit("--rollout-steps must be at least 2")
        if args.batch_size > args.rollout_steps or args.rollout_steps % args.batch_size:
            raise SystemExit("--batch-size must divide --rollout-steps and not exceed it")
        _protect_earlier_run(args.output.resolve(), resume=args.resume)
    simulation: Any = nullcontext()
    if args.launch:
        from aerosentinel.autonomy.unreal_launch import running_simulation

        simulation = running_simulation(engine=args.engine)
    with simulation as running:
        if running is not None:
            args.bridge_directory, args.bridge_port = running.bridge_directory, running.port
        args.handler(args)


if __name__ == "__main__":
    main()
