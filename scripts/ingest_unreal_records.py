"""Forward Unreal sensor-record JSON files into the local AeroSentinel API."""
from __future__ import annotations

import argparse
import errno
import hashlib
import json
import mimetypes
import os
import sys
import tempfile
import time
from collections.abc import Iterator
from contextlib import contextmanager
from pathlib import Path
from typing import Any
from urllib.error import HTTPError, URLError
from urllib.request import Request, urlopen

# Keep the standalone stdlib uploader usable from a checkout without installing the Python package.
if __name__ == "__main__":
    sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "python" / "src"))

from aerosentinel.ingestion.unreal_records import MAX_IMAGE_SIZE_BYTES, frame_path, observation_from_record  # noqa: E402

FileSignatures = dict[str, tuple[int, int, int, str]]


def _record_entries(directory: Path, prefix: str = "") -> Iterator[tuple[str, os.DirEntry]]:
    # Windows supplies size and timestamps with the directory listing. Keep that metadata.
    with os.scandir(directory) as entries:
        for entry in sorted(entries, key=lambda item: os.path.normcase(item.name)):
            relative = prefix + entry.name
            if entry.is_dir(follow_symlinks=False):
                if entry.name.lower() != "groundtruth":
                    yield from _record_entries(Path(entry.path), relative + "/")
            elif entry.name.lower().endswith(".json") and entry.is_file():
                yield relative, entry


def _request_headers(content_type: str, api_key: str | None = None) -> dict[str, str]:
    headers = {"Content-Type": content_type}
    if api_key:
        headers["X-API-Key"] = api_key
    return headers


def _send_observation(
    api_url: str,
    observation: dict[str, Any],
    timeout: float,
    *,
    api_key: str | None = None,
) -> None:
    request = Request(
        f"{api_url.rstrip('/')}/observations",
        data=json.dumps([observation]).encode("utf-8"),
        headers=_request_headers("application/json", api_key),
        method="POST",
    )
    with urlopen(request, timeout=timeout) as response:
        body = json.loads(response.read())
    if not isinstance(body, dict) or body.get("accepted") != 1 or body.get("rejected"):
        raise RuntimeError(f"API rejected Unreal record: {body!r}")


def _send_image(
    api_url: str,
    image_key: str,
    content: bytes,
    content_type: str,
    timeout: float,
    *,
    api_key: str | None = None,
) -> str:
    request = Request(
        f"{api_url.rstrip('/')}/media/{image_key}",
        data=content,
        headers=_request_headers(content_type, api_key),
        method="PUT",
    )
    with urlopen(request, timeout=timeout) as response:
        body = json.loads(response.read())
    expected_uri = f"/media/{image_key}"
    if not isinstance(body, dict) or body.get("image_uri") != expected_uri:
        raise RuntimeError(f"API did not confirm image upload: {body!r}")
    return f"{api_url.rstrip('/')}{expected_uri}"


def _load_state(path: Path) -> dict[str, str]:
    if not path.exists():
        return {}
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise RuntimeError(f"Unable to read ingest state {path}: {exc}") from exc
    if not isinstance(data, dict) or any(not isinstance(key, str) or not isinstance(value, str)
                                         for key, value in data.items()):
        raise RuntimeError(f"Invalid ingest state file: {path}")
    return data


def _save_state(path: Path, state: dict[str, str]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    descriptor, name = tempfile.mkstemp(dir=path.parent, prefix=f"{path.name}.", suffix=".tmp")
    temporary = Path(name)
    try:
        with os.fdopen(descriptor, "w", encoding="utf-8") as output:
            json.dump(state, output, sort_keys=True)
        for attempt in range(6):
            try:
                temporary.replace(path)
                return
            except PermissionError as exc:
                if getattr(exc, "winerror", None) not in {5, 32, 33} or attempt == 5:
                    raise
                time.sleep(0.05 * 2**attempt)
    finally:
        temporary.unlink(missing_ok=True)


@contextmanager
def _claim_checkpoint(path: Path) -> Iterator[None]:
    path.parent.mkdir(parents=True, exist_ok=True)
    # Keep the sidecar in place. Closing its handle releases the lock, including on process exit.
    with path.with_name(path.name + ".lock").open("a+b") as lock:
        try:
            if os.name == "nt":
                import msvcrt

                lock.seek(0)
                msvcrt.locking(lock.fileno(), msvcrt.LK_NBLCK, 1)
            else:
                import fcntl

                fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError as exc:
            if exc.errno not in {errno.EACCES, errno.EAGAIN, errno.EDEADLK}:
                raise
            raise RuntimeError(f"Another sensor watcher is using checkpoint {path}. Use the running watcher.") from exc
        yield


def ingest_once(
    data_root: Path,
    *,
    api_url: str,
    region_id: str,
    state_path: Path,
    timeout: float = 10.0,
    known_files: FileSignatures | None = None,
    api_key: str | None = None,
) -> tuple[int, int]:
    root = data_root.resolve()
    if not root.is_dir():
        raise ValueError(f"Unreal dataset directory does not exist: {root}")
    state = _load_state(state_path)
    checkpoint = state_path.resolve()
    processed = 0
    deferred = 0
    for relative, entry in _record_entries(root):
        path = Path(entry.path)
        if path == checkpoint:
            continue
        meta = entry.stat()
        signature = (meta.st_size, meta.st_mtime_ns, meta.st_ctime_ns)
        previous = state.get(relative)
        if known_files is not None and known_files.get(relative) == (*signature, previous):
            continue
        content = path.read_bytes()
        digest = hashlib.sha256(content).hexdigest()
        if previous == digest:
            if known_files is not None:
                known_files[relative] = (*signature, digest)
            continue
        try:
            record = json.loads(content)
        except json.JSONDecodeError as exc:
            deferred += 1
            print(f"Waiting for complete Unreal record {relative}: {exc}", file=sys.stderr)
            continue
        if not isinstance(record, dict):
            raise ValueError(f"{path}: sensor record must be a JSON object")
        observation = observation_from_record(record, path, region_id=region_id)
        auth_kwargs = {"api_key": api_key} if api_key else {}
        image_path = frame_path(record, path)
        if image_path is not None:
            if not image_path.is_file():
                deferred += 1
                continue
            image_size = image_path.stat().st_size
            if image_size > MAX_IMAGE_SIZE_BYTES:
                raise ValueError(f"{image_path}: image exceeds the 10 MiB upload limit")
            content_type, _ = mimetypes.guess_type(image_path.name)
            if content_type not in {"image/jpeg", "image/png", "image/webp"}:
                raise ValueError(f"{image_path}: unsupported image format")
            image_key = f"{observation['id']}{image_path.suffix.lower()}"
            observation["image_uri"] = _send_image(
                api_url,
                image_key,
                image_path.read_bytes(),
                content_type,
                timeout,
                **auth_kwargs,
            )
        _send_observation(api_url, observation, timeout, **auth_kwargs)
        state[relative] = digest
        _save_state(state_path, state)
        if known_files is not None:
            known_files[relative] = (*signature, digest)
        processed += 1
    return processed, deferred


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    default_data_root = os.getenv("UNREAL_DATASET_ROOT")
    parser.add_argument(
        "--data",
        type=Path,
        default=default_data_root,
        required=default_data_root is None,
        help="Directory containing exported Unreal sensor records (or UNREAL_DATASET_ROOT)",
    )
    parser.add_argument("--api-url", default="http://127.0.0.1:8000")
    parser.add_argument(
        "--api-key",
        default=os.getenv("AEROSENTINEL_API_KEY"),
        help="Optional X-API-Key header value (or AEROSENTINEL_API_KEY)",
    )
    parser.add_argument(
        "--region-id",
        default=os.getenv("UNREAL_REGION_ID") or "darjeeling-live",
        help="AeroSentinel region ID (or UNREAL_REGION_ID); defaults to darjeeling-live",
    )
    parser.add_argument("--state-file", type=Path)
    parser.add_argument("--poll-seconds", type=float, default=2.0)
    parser.add_argument("--watch", action="store_true", help="continue polling for new sensor records")
    parser.add_argument("--timeout", type=float, default=10.0)
    args = parser.parse_args()
    if args.poll_seconds <= 0 or args.timeout <= 0:
        parser.error("--poll-seconds and --timeout must be positive")
    state_path = (args.state_file or args.data / ".aerosentinel-ingest-state").resolve()
    known_files: FileSignatures = {}
    next_audit = time.monotonic() + 600
    try:
        with _claim_checkpoint(state_path):
            while True:
                # A full rehash also catches external edits that preserved file size and timestamps.
                if time.monotonic() >= next_audit:
                    known_files.clear()
                    next_audit = time.monotonic() + 600
                try:
                    processed, deferred = ingest_once(
                        args.data,
                        api_url=args.api_url,
                        region_id=args.region_id,
                        state_path=state_path,
                        timeout=args.timeout,
                        known_files=known_files if args.watch else None,
                        api_key=args.api_key,
                    )
                    print(f"Forwarded {processed} record(s); waiting on {deferred} incomplete record(s).")
                except (URLError, ConnectionError, TimeoutError) as exc:
                    if not args.watch or (isinstance(exc, HTTPError) and exc.code < 500 and exc.code != 429):
                        raise
                    print(f"Sensor upload interrupted ({exc}). Retrying from the checkpoint.", file=sys.stderr)
                if not args.watch:
                    break
                time.sleep(args.poll_seconds)
    except (OSError, RuntimeError, ValueError) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()
