from __future__ import annotations

import json
import os
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
import signal
import subprocess
import sys
import time
import traceback

from .prefetch import execute_prefetch_request
from .runs import atomic_json, utc_now


class _RunInterrupted(BaseException):
    pass


class _TeeText:
    """Write authoritative output to a log and best-effort output to a pane."""

    def __init__(self, log, pane) -> None:
        self.log = log
        self.pane = pane
        self.encoding = getattr(pane, "encoding", None) or "utf-8"

    def write(self, value: str) -> int:
        written = self.log.write(value)
        self.log.flush()
        try:
            self.pane.write(value)
            self.pane.flush()
        except (BrokenPipeError, OSError):
            pass
        return written

    def flush(self) -> None:
        self.log.flush()
        try:
            self.pane.flush()
        except (BrokenPipeError, OSError):
            pass

    def isatty(self) -> bool:
        return bool(getattr(self.pane, "isatty", lambda: False)())

    def fileno(self) -> int:
        return self.pane.fileno()


def _load_completed_provenance(path: Path) -> tuple[list[object], str | None]:
    if not path.is_file():
        return [], f"portable provenance was not created: {path.name}"
    try:
        value = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as error:
        return [], f"portable provenance is unreadable: {error}"
    if not isinstance(value, dict):
        return [], "portable provenance must contain a JSON object"
    artifacts = value.get("artifacts")
    inventory = list(artifacts) if isinstance(artifacts, list) else []
    if value.get("status") != "completed":
        return inventory, f"portable provenance status is {value.get('status')!r}, expected 'completed'"
    if not isinstance(artifacts, list):
        return [], "portable provenance has no artifact inventory"
    return inventory, None


def _process_start_time(pid: int) -> str | None:
    try:
        import psutil
        return f"{psutil.Process(pid).create_time():.6f}"
    except Exception:
        pass
    try:
        return Path(f"/proc/{pid}/stat").read_text().split()[21]
    except (OSError, IndexError):
        return None


def main(argv: list[str] | None = None) -> int:
    values = sys.argv[1:] if argv is None else argv
    if len(values) != 1:
        raise SystemExit("usage: python -m lasagna.manager.runner RUN_DIR")
    run_dir = Path(values[0]).resolve()
    metadata_path = run_dir / "metadata.json"
    metadata = json.loads(metadata_path.read_text(encoding="utf-8"))
    # New tmux launches reserve the window and then persist its atomically
    # returned ID.  Do not race that parent write with our first lifecycle
    # update.  Legacy command records omit the key and start immediately.
    launcher = metadata.get("launcher")
    legacy_tmux_launch = launcher is None and bool(metadata.get("tmux_session"))
    if (launcher == "tmux" or legacy_tmux_launch) and metadata.get("tmux_window_id") is None:
        for _attempt in range(100):
            time.sleep(0.05)
            metadata = json.loads(metadata_path.read_text(encoding="utf-8"))
            if metadata.get("tmux_window_id") is not None:
                break
    if metadata.get("launcher") == "detached" and metadata.get("runner_pid") is None:
        for _attempt in range(100):
            time.sleep(0.05)
            metadata = json.loads(metadata_path.read_text(encoding="utf-8"))
            if metadata.get("runner_pid") is not None:
                break
    command_record = json.loads((run_dir / "command.json").read_text(encoding="utf-8"))
    command = command_record["resolved_argv"]
    prefetch_request = command_record.get("prefetch")
    log = (run_dir / "run.log").open("a", encoding="utf-8", buffering=1)
    pane_stdout = _TeeText(log, sys.stdout)
    pane_stderr = _TeeText(log, sys.stderr)
    interrupted = False
    child: subprocess.Popen[bytes] | None = None

    def forward(signum, _frame):
        nonlocal interrupted
        interrupted = True
        if child is None:
            raise _RunInterrupted()
        try:
            if os.name != "nt":
                os.killpg(child.pid, signum)
            else:
                import psutil
                process = psutil.Process(child.pid)
                for descendant in process.children(recursive=True):
                    descendant.terminate()
                process.terminate()
        except (ProcessLookupError, OSError):
            pass

    signal.signal(signal.SIGINT, forward)
    signal.signal(signal.SIGTERM, forward)
    if (run_dir / "cancel.json").is_file():
        kind = str(metadata.get("kind") or "inference")
        metadata.update(status="cancelled", ended_at=utc_now(), exit_code=130)
        metadata.setdefault("lifecycle", {})[kind] = "cancelled"
        metadata["progress"] = {"phase": kind, "state": "cancelled"}
        atomic_json(metadata_path, metadata)
        log.close()
        return 130
    metadata.update(
        status="running", started_at=metadata.get("started_at") or utc_now(),
        pid=os.getpid(), runner_pid=os.getpid(),
        process_start_time=_process_start_time(os.getpid()),
    )
    lifecycle = metadata.setdefault("lifecycle", {})
    kind = str(metadata.get("kind") or "inference")
    prefetch_details = metadata.setdefault(
        "prefetch", {"started_at": None, "ended_at": None, "error": None},
    )
    if prefetch_request is None:
        lifecycle["prefetch"] = "skipped"
    else:
        lifecycle["prefetch"] = "running"
        prefetch_details["started_at"] = utc_now()
    atomic_json(metadata_path, metadata)

    if prefetch_request is not None:
        def report_prefetch(value: dict[str, object]) -> None:
            metadata["progress"] = value
            metadata["transfer_progress"] = value
            atomic_json(metadata_path, metadata)

        try:
            with redirect_stdout(pane_stdout), redirect_stderr(pane_stderr):
                print("[las_manager] prefetch started", flush=True)
                prefetched = execute_prefetch_request(
                    prefetch_request,
                    progress=report_prefetch,
                    cancelled=lambda: interrupted or (run_dir / "cancel.json").is_file(),
                )
                print(f"[las_manager] prefetch completed: {prefetched}", flush=True)
        except _RunInterrupted:
            cancelled = (run_dir / "cancel.json").is_file()
            status = "cancelled" if cancelled else "interrupted"
            lifecycle["prefetch"] = status
            prefetch_details["ended_at"] = utc_now()
            metadata.update(status=status, ended_at=utc_now(), exit_code=130 if cancelled else 128 + signal.SIGTERM)
            metadata["progress"] = {"phase": "prefetch", "state": status}
            atomic_json(metadata_path, metadata)
            log.close()
            return 130 if cancelled else 128 + signal.SIGTERM
        except BaseException as error:
            cancelled = interrupted or (run_dir / "cancel.json").is_file()
            with redirect_stderr(pane_stderr):
                print(
                    "[las_manager] prefetch cancelled" if cancelled else "[las_manager] prefetch failed",
                    file=sys.stderr,
                    flush=True,
                )
                if not cancelled:
                    traceback.print_exc()
            lifecycle["prefetch"] = "cancelled" if cancelled else "failed"
            prefetch_details.update(ended_at=utc_now(), error=f"{type(error).__name__}: {error}")
            metadata.update(
                status="cancelled" if cancelled else "failed",
                ended_at=utc_now(),
                exit_code=130 if cancelled else 1,
            )
            atomic_json(metadata_path, metadata)
            log.close()
            return 130 if cancelled else 1
        lifecycle["prefetch"] = "completed"
        prefetch_details["ended_at"] = utc_now()
        metadata["progress"] = {"phase": "prefetch", "state": "completed"}
        atomic_json(metadata_path, metadata)
    if not command:
        metadata.update(status="completed", ended_at=utc_now(), exit_code=0)
        lifecycle[kind] = "completed"
        metadata["progress"] = {"phase": kind, "state": "completed"}
        atomic_json(metadata_path, metadata)
        log.close()
        return 0
    child_environment = os.environ.copy()
    environment_overlay = command_record.get("environment")
    if isinstance(environment_overlay, dict):
        child_environment.update({str(key): str(value) for key, value in environment_overlay.items()})
    popen_kwargs = {
        "cwd": run_dir,
        "stdout": subprocess.PIPE,
        "stderr": subprocess.STDOUT,
        "env": child_environment,
    }
    if os.name == "nt":
        popen_kwargs["creationflags"] = getattr(subprocess, "CREATE_NEW_PROCESS_GROUP", 0)
    else:
        popen_kwargs["start_new_session"] = True
    try:
        child = subprocess.Popen(command, **popen_kwargs)
    except Exception:
        metadata.update(status="failed", ended_at=utc_now(), exit_code=None)
        metadata["lifecycle"][kind] = "failed"
        atomic_json(metadata_path, metadata)
        log.close()
        raise
    metadata.update(status="running", pid=child.pid, process_start_time=_process_start_time(child.pid))
    metadata["lifecycle"][kind] = "running"
    metadata["progress"] = {"phase": kind, "state": "running"}
    atomic_json(metadata_path, metadata)
    assert child.stdout is not None
    log.flush()
    while True:
        chunk = child.stdout.read1(64 * 1024)
        if not chunk:
            break
        log.buffer.write(chunk)
        log.buffer.flush()
        try:
            sys.stdout.buffer.write(chunk)
            sys.stdout.buffer.flush()
        except (BrokenPipeError, OSError):
            # Logging remains authoritative if the pane/client output closes.
            pass
    returncode = child.wait()
    cancelled = interrupted or (run_dir / "cancel.json").is_file()
    status = "cancelled" if cancelled else "completed" if returncode == 0 else "failed"
    metadata.update(status=status, ended_at=utc_now(), exit_code=returncode)
    metadata["lifecycle"][kind] = status
    if kind == "inference":
        provenance_path = run_dir / metadata.get("artifacts", {}).get("provenance", "artifacts/inference.json")
        inventory, provenance_error = _load_completed_provenance(provenance_path)
        metadata.setdefault("artifacts", {})["inventory"] = inventory
        if returncode == 0 and not cancelled and provenance_error:
            status = "failed"
            metadata.update(status=status)
            metadata["completion_error"] = provenance_error
        elif provenance_error:
            metadata["provenance_error"] = provenance_error
        metadata["lifecycle"][kind] = status
    metadata["progress"] = {"phase": kind, "state": status}
    atomic_json(metadata_path, metadata)
    log.close()
    return returncode


if __name__ == "__main__":
    raise SystemExit(main())
