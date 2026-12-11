"""D1 training entry point.

Prepare Unreal images and labels with ``scripts/build_unreal_yolo_dataset.py``; its
dataset YAML uses the class taxonomy declared by the run manifests.
"""
from __future__ import annotations

import argparse


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--data", required=True)
    ap.add_argument("--base", default="yolov8n.pt")
    ap.add_argument("--epochs", type=int, default=50)
    ap.add_argument("--imgsz", type=int, default=640)
    a = ap.parse_args()
    from ultralytics import YOLO
    YOLO(a.base).train(data=a.data, epochs=a.epochs, imgsz=a.imgsz, project="runs/perception")


if __name__ == "__main__":
    main()
