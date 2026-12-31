"""Train the temporal hazard-risk model from Unreal Engine sensor exports."""
from __future__ import annotations

import argparse
import json
import math
import random
from datetime import datetime, timezone
from pathlib import Path
from typing import Any

import numpy as np

from aerosentinel.intelligence.unreal_dataset import (
    FEATURE_NAMES,
    HAZARD_NAMES,
    INPUT_NAMES,
    UnrealDatasetError,
    build_training_windows,
    load_unreal_dataset,
    split_training_windows,
)


def _normalization(training_features: np.ndarray) -> tuple[np.ndarray, np.ndarray]:
    continuous_count = len(FEATURE_NAMES)
    values = training_features[:, :, :continuous_count]
    available = training_features[:, :, continuous_count:] > 0.5
    means = np.zeros(continuous_count, dtype=np.float32)
    scales = np.ones(continuous_count, dtype=np.float32)
    for index in range(continuous_count):
        observed = values[:, :, index][available[:, :, index]]
        if observed.size:
            means[index] = float(observed.mean())
            standard_deviation = float(observed.std())
            scales[index] = standard_deviation if standard_deviation > 1e-6 else 1.0
    return means, scales


def _normalize(features: np.ndarray, means: np.ndarray, scales: np.ndarray) -> np.ndarray:
    normalized = features.copy()
    continuous_count = len(FEATURE_NAMES)
    normalized[:, :, :continuous_count] = (
        normalized[:, :, :continuous_count] - means
    ) / scales
    return normalized


def _metrics(
    probabilities: np.ndarray,
    targets: np.ndarray,
    hazard_names: tuple[str, ...],
) -> dict[str, dict[str, float | int | None]]:
    result: dict[str, dict[str, float | int | None]] = {}
    for index, hazard in enumerate(hazard_names):
        labels = targets[:, index].astype(bool)
        predicted = probabilities[:, index] >= 0.5
        true_positive = int(np.count_nonzero(predicted & labels))
        false_positive = int(np.count_nonzero(predicted & ~labels))
        positives = int(labels.sum())
        negatives = int(len(labels) - positives)
        precision = true_positive / (true_positive + false_positive) if true_positive + false_positive else 0.0
        recall = true_positive / positives if positives else 0.0
        f1 = 2 * precision * recall / (precision + recall) if precision + recall else 0.0
        result[hazard] = {
            "samples": len(labels),
            "positives": positives,
            "negatives": negatives,
            "precision_at_0_5": precision,
            "recall_at_0_5": recall,
            "f1_at_0_5": f1,
            "brier_score": float(np.mean((probabilities[:, index] - targets[:, index]) ** 2)),
        }
    return result


def train_from_unreal(
    *,
    data: str | Path,
    output: str | Path,
    window_steps: int = 12,
    horizon_seconds: float = 300.0,
    max_gap_seconds: float = 30.0,
    max_staleness_seconds: float = 15.0,
    hazards: tuple[str, ...] = HAZARD_NAMES,
    validation_fraction: float = 0.2,
    epochs: int = 30,
    batch_size: int = 64,
    hidden_size: int = 64,
    layers: int = 2,
    learning_rate: float = 1e-3,
    seed: int = 42,
    device: str = "auto",
    torch_threads: int = 1,
) -> dict[str, Any]:
    """Build windows, train the LSTM, evaluate it, and save a loadable checkpoint."""
    if epochs < 1 or batch_size < 1 or hidden_size < 1 or layers < 1 or learning_rate <= 0:
        raise ValueError("epochs, batch_size, hidden_size, layers, and learning_rate must be positive")
    if torch_threads < 1:
        raise ValueError("torch_threads must be positive")
    if not hazards or len(set(hazards)) != len(hazards) or any(hazard not in HAZARD_NAMES for hazard in hazards):
        raise ValueError(f"hazards must be a non-empty unique subset of {HAZARD_NAMES}")

    dataset = load_unreal_dataset(data)
    windows = build_training_windows(
        dataset,
        window_steps=window_steps,
        horizon_seconds=horizon_seconds,
        max_gap_seconds=max_gap_seconds,
        max_staleness_seconds=max_staleness_seconds,
    )
    train_indices, validation_indices, split_strategy = split_training_windows(
        windows,
        validation_fraction=validation_fraction,
        seed=seed,
    )
    target_indices = [HAZARD_NAMES.index(hazard) for hazard in hazards]
    train_targets = windows.targets[train_indices][:, target_indices]
    positives = train_targets.sum(axis=0)
    missing_positives = [hazard for index, hazard in enumerate(hazards) if positives[index] == 0]
    if missing_positives:
        raise UnrealDatasetError(
            "Training split has no positive examples for "
            f"{', '.join(missing_positives)}. Capture triggered scenarios or train only represented hazards."
        )

    try:
        import torch
        from torch import nn
    except ImportError as exc:
        raise RuntimeError(
            "PyTorch is required to train the LSTM. Install the project ML extra with "
            "`pip install -e \"python[ml]\"`."
        ) from exc

    random.seed(seed)
    np.random.seed(seed)
    torch.manual_seed(seed)
    if device == "auto":
        target_device = torch.device("cuda" if torch.cuda.is_available() else "cpu")
    else:
        target_device = torch.device(device)
    if target_device.type == "cpu":
        torch.set_num_threads(torch_threads)

    train_features = windows.features[train_indices]
    validation_features = windows.features[validation_indices]
    means, scales = _normalization(train_features)
    train_features = _normalize(train_features, means, scales)
    validation_features = _normalize(validation_features, means, scales)

    train_y = train_targets.astype(np.float32)
    validation_y = windows.targets[validation_indices][:, target_indices].astype(np.float32)
    negatives = len(train_y) - positives
    weights = np.divide(
        negatives,
        positives,
        out=np.ones_like(positives, dtype=np.float32),
        where=positives > 0,
    )
    weights = np.clip(weights, 1.0, 20.0).astype(np.float32)

    from aerosentinel.intelligence.risk_lstm import LSTMRiskNet, train

    model_config: dict[str, int | float] = {
        "n_features": len(INPUT_NAMES),
        "n_hazards": len(hazards),
        "hidden": hidden_size,
        "layers": layers,
        "dropout": 0.1,
    }
    model = LSTMRiskNet(**model_config).to(target_device)
    train_x_tensor = torch.as_tensor(train_features, device=target_device)
    train_y_tensor = torch.as_tensor(train_y, device=target_device)
    validation_x_tensor = torch.as_tensor(validation_features, device=target_device)
    validation_y_tensor = torch.as_tensor(validation_y, device=target_device)
    positive_weights = torch.as_tensor(weights, device=target_device)
    validation_loss = nn.BCEWithLogitsLoss(pos_weight=positive_weights)

    best_loss = math.inf
    best_state: dict[str, torch.Tensor] | None = None
    best_epoch = 0
    stale_epochs = 0
    loss_history: list[float] = []
    patience = min(6, max(2, epochs // 4))
    for epoch in range(1, epochs + 1):
        epoch_losses = train(
            model,
            train_x_tensor,
            train_y_tensor,
            epochs=1,
            lr=learning_rate,
            batch_size=batch_size,
            pos_weight=positive_weights,
        )
        loss_history.extend(epoch_losses)
        model.eval()
        with torch.no_grad():
            current_validation_loss = float(
                validation_loss(model.forward_logits(validation_x_tensor), validation_y_tensor).item()
            )
        if current_validation_loss < best_loss:
            best_loss = current_validation_loss
            best_state = {key: value.detach().cpu().clone() for key, value in model.state_dict().items()}
            best_epoch = epoch
            stale_epochs = 0
        else:
            stale_epochs += 1
            if stale_epochs >= patience:
                break

    if best_state is None:
        raise RuntimeError("Training did not produce a valid model checkpoint")
    model.load_state_dict(best_state)
    model.eval()
    with torch.no_grad():
        validation_probabilities = model(validation_x_tensor).cpu().numpy()

    validation_metrics = _metrics(validation_probabilities, validation_y, hazards)
    output_path = Path(output)
    output_path.parent.mkdir(parents=True, exist_ok=True)
    metadata = {
        "created_at": datetime.now(timezone.utc).isoformat(),
        "window_steps": window_steps,
        "horizon_seconds": horizon_seconds,
        "max_gap_seconds": max_gap_seconds,
        "max_staleness_seconds": max_staleness_seconds,
        "feature_names": list(FEATURE_NAMES),
        "input_names": list(INPUT_NAMES),
        "hazard_names": list(hazards),
        "scenario_count": len(set(windows.scenario_ids)),
        "window_count": len(windows.features),
        "training_window_count": len(train_indices),
        "validation_window_count": len(validation_indices),
        "split_strategy": split_strategy,
        "best_epoch": best_epoch,
        "validation_loss": best_loss,
        "device": str(target_device),
        "torch_threads": torch.get_num_threads() if target_device.type == "cpu" else None,
        "sensor_files_read": dataset.sensor_files_read,
        "timeline_files_read": dataset.timeline_files_read,
        "records_outside_zones": dataset.records_outside_zones,
    }
    artifact = {
        "artifact_format": "aerosentinel-risk/1",
        "model_config": model_config,
        "state_dict": best_state,
        "feature_means": means.tolist(),
        "feature_scales": scales.tolist(),
        "metadata": metadata,
        "validation_metrics": validation_metrics,
    }
    temporary_path = output_path.with_name(output_path.name + ".tmp")
    try:
        torch.save(artifact, temporary_path)
        temporary_path.replace(output_path)
    except OSError:
        temporary_path.unlink(missing_ok=True)
        raise

    metrics_path = output_path.with_suffix(output_path.suffix + ".metrics.json")
    metrics_document = {
        "metadata": metadata,
        "training_loss": loss_history,
        "validation_metrics": validation_metrics,
        "training_positive_counts": {
            hazard: int(positives[index]) for index, hazard in enumerate(hazards)
        },
        "validation_positive_counts": {
            hazard: int(validation_y[:, index].sum()) for index, hazard in enumerate(hazards)
        },
    }
    metrics_path.write_text(json.dumps(metrics_document, indent=2, allow_nan=False), encoding="utf-8")
    return {"artifact": str(output_path), "metrics": str(metrics_path), **metrics_document}


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--data", required=True, help="Unreal Simulation/Datasets directory")
    parser.add_argument("--model", choices=("lstm", "xgboost"), default="lstm")
    parser.add_argument("--output", help="default: models/aerosentinel-risk.pt, or .json for xgboost")
    parser.add_argument("--window-steps", type=int, default=12)
    parser.add_argument("--horizon-seconds", type=float, default=300.0)
    parser.add_argument("--max-gap-seconds", type=float, default=30.0)
    parser.add_argument("--max-staleness-seconds", type=float, default=15.0)
    parser.add_argument("--hazards", nargs="+", choices=HAZARD_NAMES, default=list(HAZARD_NAMES))
    parser.add_argument("--validation-fraction", type=float, default=0.2)
    parser.add_argument("--epochs", type=int, default=30)
    parser.add_argument("--batch-size", type=int, default=64)
    parser.add_argument("--hidden-size", type=int, default=64)
    parser.add_argument("--layers", type=int, default=2)
    parser.add_argument("--learning-rate", type=float, default=1e-3)
    parser.add_argument("--seed", type=int, default=42)
    parser.add_argument("--device", default="auto", help="auto, cpu, or a PyTorch device such as cuda")
    parser.add_argument("--torch-threads", type=int, default=1, help="CPU intra-op threads for stable LSTM training")
    args = parser.parse_args()
    shared = {
        "data": args.data,
        "output": args.output or f"models/aerosentinel-risk.{'pt' if args.model == 'lstm' else 'json'}",
        "window_steps": args.window_steps,
        "horizon_seconds": args.horizon_seconds,
        "max_gap_seconds": args.max_gap_seconds,
        "max_staleness_seconds": args.max_staleness_seconds,
        "hazards": tuple(args.hazards),
        "validation_fraction": args.validation_fraction,
        "seed": args.seed,
    }
    try:
        if args.model == "xgboost":
            from aerosentinel.intelligence.risk_xgboost import train_xgboost_from_unreal

            print(json.dumps(train_xgboost_from_unreal(**shared), indent=2))
            return
        result = train_from_unreal(
            **shared,
            epochs=args.epochs,
            batch_size=args.batch_size,
            hidden_size=args.hidden_size,
            layers=args.layers,
            learning_rate=args.learning_rate,
            device=args.device,
            torch_threads=args.torch_threads,
        )
    except (ValueError, RuntimeError) as exc:
        parser.error(str(exc))
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
