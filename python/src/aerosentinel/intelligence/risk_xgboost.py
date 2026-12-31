"""D4: gradient-boosted trees for the same forecast, inputs and split as the LSTM risk model."""
from __future__ import annotations

import json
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

ARTIFACT_FORMAT = "aerosentinel-risk-xgboost/1"
_SUMMARIES = ("last", "mean", "minimum", "maximum", "change")


def _load_xgboost() -> Any:
    try:
        import xgboost
    except ImportError as exc:
        raise RuntimeError(
            'XGBoost is required for this model. Install the project ML extra with `pip install -e "python[ml]"`.'
        ) from exc
    return xgboost


def summarize_windows(windows: np.ndarray) -> np.ndarray:
    """Trees see no order in time, so give them each reading's level, range and change over the window."""
    readings = windows[:, :, : len(FEATURE_NAMES)]
    available = windows[:, -1, len(FEATURE_NAMES):]
    return np.concatenate(
        (readings[:, -1], readings.mean(axis=1), readings.min(axis=1), readings.max(axis=1),
         readings[:, -1] - readings[:, 0], available),
        axis=1,
    ).astype(np.float32)


def summary_names() -> list[str]:
    return [f"{name}_{summary}" for summary in _SUMMARIES for name in FEATURE_NAMES] + list(
        INPUT_NAMES[len(FEATURE_NAMES):]
    )


def train_xgboost_from_unreal(
    *,
    data: str | Path,
    output: str | Path,
    window_steps: int = 12,
    horizon_seconds: float = 300.0,
    max_gap_seconds: float = 30.0,
    max_staleness_seconds: float = 15.0,
    hazards: tuple[str, ...] = HAZARD_NAMES,
    validation_fraction: float = 0.2,
    rounds: int = 400,
    seed: int = 42,
) -> dict[str, Any]:
    """Train one classifier per hazard, evaluate them on held-out scenarios, and save them in one file."""
    from aerosentinel.intelligence.train_risk import _metrics

    if not hazards or len(set(hazards)) != len(hazards) or any(hazard not in HAZARD_NAMES for hazard in hazards):
        raise ValueError(f"hazards must be a non-empty unique subset of {HAZARD_NAMES}")
    if rounds < 1:
        raise ValueError("rounds must be positive")
    dataset = load_unreal_dataset(data)
    windows = build_training_windows(
        dataset, window_steps=window_steps, horizon_seconds=horizon_seconds,
        max_gap_seconds=max_gap_seconds, max_staleness_seconds=max_staleness_seconds,
    )
    training, validation, split_strategy = split_training_windows(
        windows, validation_fraction=validation_fraction, seed=seed
    )
    columns = [HAZARD_NAMES.index(hazard) for hazard in hazards]
    targets = windows.targets[:, columns]
    positives = targets[training].sum(axis=0)
    missing = [hazard for hazard, count in zip(hazards, positives) if count == 0]
    if missing:
        raise UnrealDatasetError(
            f"Training split has no positive examples for {', '.join(missing)}. "
            "Capture triggered scenarios or train only represented hazards."
        )
    xgboost = _load_xgboost()
    features = summarize_windows(windows.features)
    names = summary_names()
    probabilities = np.zeros((len(validation), len(hazards)), dtype=np.float32)
    boosters: dict[str, Any] = {}
    best_rounds: dict[str, int] = {}
    top_inputs: dict[str, list[str]] = {}
    for index, hazard in enumerate(hazards):
        matrices = [
            xgboost.DMatrix(features[rows], label=targets[rows, index], feature_names=names)
            for rows in (training, validation)
        ]
        negatives = len(training) - positives[index]
        booster = xgboost.train(
            {
                "objective": "binary:logistic", "eval_metric": "logloss", "max_depth": 4, "eta": 0.05,
                "subsample": 0.8, "colsample_bytree": 0.8, "min_child_weight": 5, "seed": seed,
                "scale_pos_weight": float(np.clip(negatives / positives[index], 1.0, 20.0)),
            },
            matrices[0], num_boost_round=rounds, evals=[(matrices[1], "validation")],
            early_stopping_rounds=30, verbose_eval=False,
        )
        booster = booster[: booster.best_iteration + 1]
        probabilities[:, index] = booster.predict(matrices[1])
        boosters[hazard] = json.loads(bytes(booster.save_raw("json")))
        best_rounds[hazard] = booster.num_boosted_rounds()
        gain = booster.get_score(importance_type="gain")
        top_inputs[hazard] = sorted(gain, key=gain.__getitem__, reverse=True)[:5]

    metadata = {
        "created_at": datetime.now(timezone.utc).isoformat(),
        "model": "xgboost",
        "window_steps": window_steps,
        "horizon_seconds": horizon_seconds,
        "max_gap_seconds": max_gap_seconds,
        "max_staleness_seconds": max_staleness_seconds,
        "input_names": list(INPUT_NAMES),
        "hazard_names": list(hazards),
        "scenario_count": len(set(windows.scenario_ids)),
        "training_window_count": len(training),
        "validation_window_count": len(validation),
        "split_strategy": split_strategy,
        "boosting_rounds": best_rounds,
        "most_used_inputs": top_inputs,
    }
    metrics = _metrics(probabilities, targets[validation], hazards)
    output_path = Path(output)
    output_path.parent.mkdir(parents=True, exist_ok=True)
    temporary_path = output_path.with_name(output_path.name + ".tmp")
    temporary_path.write_text(
        json.dumps({"artifact_format": ARTIFACT_FORMAT, "metadata": metadata, "boosters": boosters}), encoding="utf-8"
    )
    temporary_path.replace(output_path)
    metrics_path = output_path.with_suffix(output_path.suffix + ".metrics.json")
    document = {"metadata": metadata, "validation_metrics": metrics}
    metrics_path.write_text(json.dumps(document, indent=2, allow_nan=False), encoding="utf-8")
    return {"artifact": str(output_path), "metrics": str(metrics_path), **document}


class XGBoostRiskPredictor:
    """Score one raw feature window, with the same call as the LSTM predictor."""

    def __init__(self, boosters: dict[str, Any], metadata: dict[str, Any]) -> None:
        self.boosters = boosters
        self.metadata = metadata

    def predict_proba(self, window: np.ndarray) -> dict[str, float]:
        values = np.asarray(window, dtype=np.float32)
        expected = (int(self.metadata["window_steps"]), len(INPUT_NAMES))
        if values.shape != expected or not np.isfinite(values).all():
            raise ValueError(f"window must hold finite values in shape {expected}, got {values.shape}")
        matrix = _load_xgboost().DMatrix(summarize_windows(values[None]), feature_names=summary_names())
        return {hazard: float(booster.predict(matrix)[0]) for hazard, booster in self.boosters.items()}


def load_xgboost_predictor(path: str | Path) -> XGBoostRiskPredictor:
    xgboost = _load_xgboost()
    artifact = json.loads(Path(path).read_text(encoding="utf-8"))
    if not isinstance(artifact, dict) or artifact.get("artifact_format") != ARTIFACT_FORMAT:
        raise ValueError(f"{path}: unsupported risk-model artifact format")
    if artifact["metadata"]["input_names"] != list(INPUT_NAMES):
        raise ValueError(f"{path}: trained on different inputs; train it again")
    boosters = {}
    for hazard, model in artifact["boosters"].items():
        boosters[hazard] = xgboost.Booster()
        boosters[hazard].load_model(bytearray(json.dumps(model).encode()))
    return XGBoostRiskPredictor(boosters, artifact["metadata"])
