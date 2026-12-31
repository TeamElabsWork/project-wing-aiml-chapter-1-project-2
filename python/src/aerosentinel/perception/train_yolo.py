"""D1 training entry point.

Prepare Unreal images and labels with ``scripts/build_unreal_yolo_dataset.py``; its
dataset YAML uses the class taxonomy declared by the run manifests.
"""
from __future__ import annotations

import argparse
import os
from pathlib import Path

_LOCAL_WEIGHTS = Path(__file__).resolve().parents[4] / "models" / "aerosentinel-yolo-synthetic.pt"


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
    a = ap.parse_args()
    if Path(a.base).is_file() or a.base.endswith(".yaml"):
        os.environ.setdefault("YOLO_OFFLINE", "true")  # nothing to download, and send no usage statistics
    from ultralytics import YOLO

    output = a.output.resolve()
    YOLO(a.base).train(data=a.data, epochs=a.epochs, imgsz=a.imgsz, batch=a.batch, device=a.device, workers=2,
                       project=str(output.parent), name=output.name)


if __name__ == "__main__":
    main()
