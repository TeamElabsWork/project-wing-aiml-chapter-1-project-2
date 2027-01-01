"""D1 training entry point.

Prepare Unreal images and labels with ``scripts/build_unreal_yolo_dataset.py``; its
dataset YAML uses the class taxonomy declared by the run manifests.
"""
from __future__ import annotations

import argparse
import os
from pathlib import Path
from typing import Any

_LOCAL_WEIGHTS = Path(__file__).resolve().parents[4] / "models" / "aerosentinel-yolo-synthetic.pt"


def _use_processor_fully(trainer: Any) -> None:
    """Train in bfloat16 and channels-last layout on a processor that has instructions for them.

    Ultralytics does so on NVIDIA cards only. On a Ryzen 7 8840HS a step then takes less than half as long.
    Validation and the saved weights are unaffected.
    """
    import torch

    if trainer.device.type != "cpu" or not torch.ops.mkldnn._is_mkldnn_bf16_supported():
        return
    trainer.model.to(memory_format=torch.channels_last)
    trainer.ema.ema.to(memory_format=torch.channels_last)
    trainer.amp = True  # on a processor this selects bfloat16, which needs no loss scaling
    print("Training in bfloat16; add --exact for full precision, which is slower", flush=True)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--data", required=True)
    ap.add_argument("--base", default=str(_LOCAL_WEIGHTS) if _LOCAL_WEIGHTS.is_file() else "yolov8n.yaml",
                    help="starting weights; default: this repository's synthetic model, or an untrained YOLOv8n. "
                         "Naming a model Ultralytics publishes, such as yolov8n.pt, downloads it")
    ap.add_argument("--epochs", type=int, default=50)
    ap.add_argument("--imgsz", type=int, default=640)
    ap.add_argument("--batch", type=int, default=8)
    ap.add_argument("--device", default="cpu")
    ap.add_argument("--output", type=Path, default=Path("runs/perception/detector"), help="folder for this run")
    ap.add_argument("--resume", action="store_true", help="continue the interrupted run in --output from its last finished epoch")
    ap.add_argument("--exact", action="store_true", help="train in full precision even where the processor offers a faster one")
    a = ap.parse_args()
    output = a.output.resolve()
    last = output / "weights" / "last.pt"
    if a.resume and not last.is_file():
        ap.error(f"there is nothing to continue: {last} does not exist")
    if last.is_file() and not a.resume:
        ap.error(f"{output} already holds a trained detector; add --resume to continue it, or choose another --output")
    if a.resume:
        a.base = str(last)
    if Path(a.base).is_file() or a.base.endswith(".yaml"):
        os.environ.setdefault("YOLO_OFFLINE", "true")  # nothing to download, and send no usage statistics
    if a.resume:
        import torch

        # Ultralytics would answer a finished checkpoint by training on a sample dataset that it downloads.
        if torch.load(last, map_location="cpu", weights_only=False).get("epoch", -1) < 0:
            ap.error(f"{output} is finished; to train a longer one, choose another --output and more --epochs")
    from ultralytics import YOLO

    model = YOLO(a.base)
    if not a.exact:
        model.add_callback("on_pretrain_routine_end", _use_processor_fully)
    if a.resume:
        model.train(resume=True)
        return
    model.train(data=a.data, epochs=a.epochs, imgsz=a.imgsz, batch=a.batch, device=a.device, workers=2,
                project=str(output.parent), name=output.name, exist_ok=True)


if __name__ == "__main__":
    main()
