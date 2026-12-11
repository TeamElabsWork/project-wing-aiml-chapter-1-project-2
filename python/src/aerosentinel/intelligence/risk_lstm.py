"""PyTorch temporal risk model and training helpers (requires the ``ml`` extra)."""
from __future__ import annotations

from pathlib import Path
from typing import Any

import numpy as np
import torch
from torch import nn

from aerosentinel.intelligence.unreal_dataset import HAZARD_NAMES


class LSTMRiskNet(nn.Module):
    """Multi-label LSTM: P(each hazard starts within the configured forecast horizon)."""

    def __init__(
        self,
        n_features: int = 20,
        n_hazards: int = len(HAZARD_NAMES),
        hidden: int = 64,
        layers: int = 2,
        dropout: float = 0.1,
    ) -> None:
        super().__init__()
        self.n_features = n_features
        self.n_hazards = n_hazards
        self.lstm = nn.LSTM(
            n_features,
            hidden,
            layers,
            batch_first=True,
            dropout=dropout if layers > 1 else 0.0,
        )
        self.head = nn.Linear(hidden, n_hazards)

    def forward_logits(self, x: torch.Tensor) -> torch.Tensor:
        output, _ = self.lstm(x)
        return self.head(output[:, -1])

    def forward(self, x: torch.Tensor) -> torch.Tensor:
        return torch.sigmoid(self.forward_logits(x))


def train(
    model: LSTMRiskNet,
    X: torch.Tensor,
    y: torch.Tensor,
    epochs: int = 20,
    lr: float = 1e-3,
    *,
    batch_size: int = 64,
    pos_weight: torch.Tensor | None = None,
) -> list[float]:
    """Train one or more epochs and return the mean BCE-with-logits loss per epoch."""
    if X.ndim != 3 or y.ndim != 2 or X.shape[0] != y.shape[0]:
        raise ValueError("X must be (samples, steps, features) and y must be (samples, hazards)")
    if y.shape[1] != model.n_hazards:
        raise ValueError(f"y has {y.shape[1]} targets but model expects {model.n_hazards}")
    if epochs < 1 or batch_size < 1:
        raise ValueError("epochs and batch_size must be positive")

    optimizer = torch.optim.Adam(model.parameters(), lr=lr)
    loss_fn = nn.BCEWithLogitsLoss(pos_weight=pos_weight)
    history: list[float] = []
    model.train()
    for _ in range(epochs):
        order = torch.randperm(X.shape[0], device=X.device)
        total_loss = 0.0
        for start in range(0, len(order), batch_size):
            batch = order[start:start + batch_size]
            optimizer.zero_grad(set_to_none=True)
            loss = loss_fn(model.forward_logits(X[batch]), y[batch])
            loss.backward()
            optimizer.step()
            total_loss += loss.item() * len(batch)
        history.append(total_loss / len(order))
    return history


class TrainedRiskPredictor:
    """Load a saved checkpoint and score one normalized-length historical window."""

    def __init__(
        self,
        model: LSTMRiskNet,
        means: np.ndarray,
        scales: np.ndarray,
        metadata: dict[str, Any],
        device: torch.device,
    ) -> None:
        self.model = model.to(device).eval()
        self.means = means
        self.scales = scales
        self.metadata = metadata
        self.device = device

    def predict_proba(self, window: np.ndarray) -> dict[str, float]:
        values = np.asarray(window, dtype=np.float32)
        expected_shape = (
            int(self.metadata["window_steps"]),
            self.model.n_features,
        )
        if values.shape != expected_shape:
            raise ValueError(f"window must have shape {expected_shape}, got {values.shape}")
        if not np.isfinite(values).all():
            raise ValueError("window values must all be finite")

        continuous_count = len(self.means)
        values = values.copy()
        values[:, :continuous_count] = (
            values[:, :continuous_count] - self.means
        ) / self.scales
        with torch.no_grad():
            tensor = torch.as_tensor(values[None, ...], device=self.device)
            probabilities = self.model(tensor)[0].cpu().numpy()
        hazard_names = self.metadata.get("hazard_names")
        return {
            hazard: float(probability)
            for hazard, probability in zip(hazard_names, probabilities, strict=True)
        }


def load_predictor(
    path: str | Path,
    device: str = "cpu",
    *,
    torch_threads: int = 1,
) -> TrainedRiskPredictor:
    """Load an artifact created by ``aerosentinel.intelligence.train_risk``."""
    if torch_threads < 1:
        raise ValueError("torch_threads must be positive")
    target_device = torch.device(device)
    if target_device.type == "cpu":
        torch.set_num_threads(torch_threads)
    try:
        artifact = torch.load(path, map_location=target_device, weights_only=True)
    except (OSError, RuntimeError, ValueError) as exc:
        raise ValueError(f"Unable to load risk-model checkpoint {path}: {exc}") from exc
    if not isinstance(artifact, dict) or artifact.get("artifact_format") != "aerosentinel-risk/1":
        raise ValueError(f"{path}: unsupported risk-model artifact format")

    config = artifact.get("model_config")
    if not isinstance(config, dict):
        raise ValueError(f"{path}: checkpoint is missing model_config")
    model = LSTMRiskNet(**config)
    state_dict = artifact.get("state_dict")
    if not isinstance(state_dict, dict):
        raise ValueError(f"{path}: checkpoint is missing state_dict")
    model.load_state_dict(state_dict)

    means = np.asarray(artifact.get("feature_means"), dtype=np.float32)
    scales = np.asarray(artifact.get("feature_scales"), dtype=np.float32)
    if means.ndim != 1 or scales.shape != means.shape or not np.isfinite(means).all() or not np.isfinite(scales).all():
        raise ValueError(f"{path}: invalid feature normalization values")
    if np.any(scales <= 0):
        raise ValueError(f"{path}: feature scales must be positive")
    metadata = artifact.get("metadata")
    if not isinstance(metadata, dict) or "window_steps" not in metadata:
        raise ValueError(f"{path}: checkpoint is missing prediction metadata")
    hazard_names = metadata.get("hazard_names")
    if (
        not isinstance(hazard_names, list)
        or len(hazard_names) != model.n_hazards
        or any(not isinstance(hazard, str) or hazard not in HAZARD_NAMES for hazard in hazard_names)
        or len(set(hazard_names)) != len(hazard_names)
    ):
        raise ValueError(f"{path}: checkpoint hazard_names do not match model output")
    return TrainedRiskPredictor(model, means, scales, metadata, target_device)
