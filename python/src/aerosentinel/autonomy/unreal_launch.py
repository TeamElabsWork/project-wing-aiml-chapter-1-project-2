"""Start a private Unreal simulation for training or data collection, and stop it afterwards."""
from __future__ import annotations

import os
import socket
import subprocess
import sys
import tempfile
import time
from collections.abc import Iterator
from contextlib import contextmanager
from dataclasses import dataclass
from pathlib import Path

REPOSITORY = Path(__file__).resolve().parents[4]
PROJECT = REPOSITORY / "unreal" / "AeroSentineal 5.8 - 5" / "AeroSentineal.uproject"
LEVEL = "/Game/AeroSentinel/World/Levels/L_Gangtok"
_EDITOR = Path("Engine/Binaries/Win64/UnrealEditor-Cmd.exe")


@dataclass(frozen=True)
class Simulation:
    bridge_directory: Path
    port: int
    process: subprocess.Popen[bytes]
    log: Path


def find_editor(engine: Path | None = None) -> Path:
    """Find UE 5.8: the given folder, AEROSENTINEL_ENGINE, the Epic launcher's registry entry, or usual folders."""
    candidates = [engine] if engine else []
    if not engine:
        if os.environ.get("AEROSENTINEL_ENGINE"):
            candidates.append(Path(os.environ["AEROSENTINEL_ENGINE"]))
        if sys.platform == "win32":
            import winreg

            try:
                with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"SOFTWARE\EpicGames\Unreal Engine\5.8") as key:
                    candidates.append(Path(winreg.QueryValueEx(key, "InstalledDirectory")[0]))
            except OSError:
                pass
        candidates += [Path(os.environ.get("ProgramFiles", "C:/Program Files")) / "Epic Games/UE_5.8"]
        candidates += [Path(f"{drive}:/{folder}UE_5.8") for drive in "CDEF" for folder in ("", "Epic Games/")]
    for candidate in candidates:
        if (candidate / _EDITOR).is_file():
            return candidate / _EDITOR
    raise FileNotFoundError(
        "Unreal Engine 5.8 was not found. Pass --engine with the folder that contains Engine/, "
        "or set AEROSENTINEL_ENGINE"
    )


def _free_port() -> int:
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return int(probe.getsockname()[1])


def simulation_command(
    editor: Path, bridge_directory: Path, port: int, log: Path, *, records: Path | None, render: bool
) -> list[str]:
    commands = ["t.MaxFPS 0", "t.IdleWhenNotForeground 0", f"aero.CameraFrames {int(render)}"]
    if render:
        # Lighting affects what a detector learns, so only the costliest effects are lowered.
        commands += ["r.RayTracing.Enable 0", "r.VolumetricCloud 0", "sg.GlobalIlluminationQuality 1",
                     "sg.ReflectionQuality 1", "sg.ShadowQuality 1"]
    settings = "-ini:Game:[/Script/AeroSentineal.AeroSimSettings]"
    return [
        str(editor), str(PROJECT), LEVEL, "-game", "-NoLiveCoding", "-nosound", "-unattended", "-NoVSync",
        *(["-RenderOffscreen", "-ResX=320", "-ResY=180"] if render else ["-nullrhi"]),
        f"-AeroBridgeDir={bridge_directory}", f"-AeroBridgePort={port}", f"-abslog={log}",
        f"-ExecCmds={','.join(commands)}",
        *([f"{settings}:DatasetRootDirectory={records.as_posix()}"] if records else ["-AeroNoRecords"]),
    ]


def _stop_with_this_process(process: subprocess.Popen[bytes]) -> object:
    """Have Windows stop ``process`` when the returned handle closes, which also happens if Python is killed."""
    if sys.platform != "win32":
        return None
    import ctypes
    from ctypes import wintypes

    class Limits(ctypes.Structure):  # JOBOBJECT_EXTENDED_LIMIT_INFORMATION
        _fields_ = [
            ("times", ctypes.c_int64 * 2), ("flags", wintypes.DWORD), ("working_set", ctypes.c_size_t * 2),
            ("active_processes", wintypes.DWORD), ("affinity", ctypes.c_size_t), ("classes", wintypes.DWORD * 2),
            ("io", ctypes.c_uint64 * 6), ("memory", ctypes.c_size_t * 4),
        ]

    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.CreateJobObjectW.restype = wintypes.HANDLE
    kernel.CreateJobObjectW.argtypes = [ctypes.c_void_p, wintypes.LPCWSTR]
    kernel.SetInformationJobObject.argtypes = [wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD]
    kernel.AssignProcessToJobObject.argtypes = [wintypes.HANDLE, wintypes.HANDLE]
    job = kernel.CreateJobObjectW(None, None)
    limits = Limits(flags=0x2000)  # JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
    if not (
        job
        and kernel.SetInformationJobObject(job, 9, ctypes.byref(limits), ctypes.sizeof(limits))
        and kernel.AssignProcessToJobObject(job, int(process._handle))  # type: ignore[attr-defined]
    ):
        print("Note: close the simulation yourself if this window is closed while it runs", flush=True)
    return job


@contextmanager
def running_simulation(
    *, engine: Path | None = None, records: Path | None = None, render: bool = False, startup_seconds: float = 300.0
) -> Iterator[Simulation]:
    """Run one simulation that nothing else shares, and stop that process, and only that one, on exit."""
    editor = find_editor(engine)
    with tempfile.TemporaryDirectory(prefix="aerosentinel-", ignore_cleanup_errors=True) as directory:
        bridge = Path(directory)
        log = PROJECT.parent / "Saved" / "Logs" / f"Training-{bridge.name}.log"
        port = _free_port()
        command = simulation_command(editor, bridge, port, log, records=records, render=render)
        print(f"Starting the Unreal simulation (log: {log})", flush=True)
        # Its own process group: Ctrl+C stops the trainer first, which then closes the simulation in order.
        flags = subprocess.CREATE_NEW_PROCESS_GROUP if sys.platform == "win32" else 0
        process = subprocess.Popen(
            command, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            creationflags=flags,
        )
        job = _stop_with_this_process(process)  # held open until this process ends
        try:
            deadline = time.monotonic() + startup_seconds
            while not (bridge / "status.json").exists():
                if process.poll() is not None:
                    raise RuntimeError(f"The Unreal simulation stopped while starting; see {log}")
                if time.monotonic() > deadline:
                    raise TimeoutError(f"The Unreal simulation was not ready in {startup_seconds:g} s; see {log}")
                time.sleep(0.5)
            print("Simulation ready", flush=True)
            yield Simulation(bridge, port, process, log)
        finally:
            if process.poll() is None:
                process.terminate()
            process.wait(timeout=30)
            del job
