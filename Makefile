.PHONY: install install-ml test lint demo demo-fire api dashboard ingest-unreal
UNREAL_DATASET_ROOT ?= unreal/AeroSentineal 5.8 - 5/Saved/DarjeelingLab
UNREAL_REGION_ID ?= darjeeling-live

install:
	pip install -e packages/schemas -e "python[dev]"
install-ml:
	pip install -e packages/schemas -e "python[ml,dev]"
test:
	python -m pytest packages/schemas/tests python/tests integration/tests -q
lint:
	ruff check packages python integration scripts
demo:
	python scripts/run_demo.py
demo-fire:
	python scripts/run_demo.py --scenario fire
api:
	uvicorn aerosentinel.api.app:app --reload --port 8000
ingest-unreal:
	python scripts/ingest_unreal_records.py --data "$(UNREAL_DATASET_ROOT)" --region-id "$(UNREAL_REGION_ID)" --watch
dashboard:
	npm --prefix dashboard run dev -- --host 127.0.0.1
