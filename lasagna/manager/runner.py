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
from .runs import atomic_json, run_state_lock, utc_now


class _RunCancelled(RuntimeError):
    pass


def _read_object(path: Path) -> dict:
    try:
        value = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {}
    return value if isinstance(value, dict) else {}


def _cancellation_time(run_dir: Path, current: dict) -> str | None:
    marker = _read_object(run_dir / "cancel.json")
    requested = current.get("cancel_requested_at") or marker.get("requested_at")
    if marker or current.get("status") in {"cancel_requested", "cancelled"}:
        return str(requested or utc_now())
    return None


def _cancellation_requested(run_dir: Path, metadata_path: Path) -> bool:
    return _cancellation_time(run_dir, _read_object(metadata_path)) is not None


def _finalize_cancelled_locked(
    metadata_path: Path, metadata: dict, kind: str, current: dict,
) -> None:
    requested_at = _cancellation_time(metadata_path.parent, current)
    if requested_at is not None:
        metadata["cancel_requested_at"] = requested_at
    metadata.update(status="cancelled", ended_at=utc_now(), exit_code=130)
    metadata.setdefault("lifecycle", {})[kind] = "cancelled"
    metadata["progress"] = {"phase": kind, "state": "cancelled"}
    atomic_json(metadata_path, metadata)


def _finalize_cancelled(
    metadata_path: Path, metadata: dict, kind: str,
) -> None:
    # Preserve the runner's freshest progress/artifacts while merging only the
    # durable cancellation fields.  Copying the whole on-disk record here
    # would regress work computed after the request was accepted.
    with run_state_lock(metadata_path.parent):
        _finalize_cancelled_locked(
            metadata_path, metadata, kind, _read_object(metadata_path),
        )


def _publish_metadata(metadata_path: Path, metadata: dict, kind: str) -> bool:
    """Publish a lifecycle update unless cancellation already linearized.

    Returns False after atomically finalizing the record as cancelled.
    """

    with run_state_lock(metadata_path.parent):
        current = _read_object(metadata_path)
        if _cancellation_time(metadata_path.parent, current) is not None:
            _finalize_cancelled_locked(metadata_path, metadata, kind, current)
            return False
        atomic_json(metadata_path, metadata)
        return True


def _stop_child(child: subprocess.Popen[bytes]) -> None:
    if os.name != "nt":
        try:
            os.killpg(child.pid, signal.SIGTERM)
        except (ProcessLookupError, OSError):
            return
        try:
            child.wait(timeout=3.0)
        except subprocess.TimeoutExpired:
            try:
                os.killpg(child.pid, signal.SIGKILL)
            except (ProcessLookupError, OSError):
                pass
        except (ProcessLookupError, OSError):
            pass
        return

    targets = []
    try:
        import psutil
        process = psutil.Process(child.pid)
        targets = [*process.children(recursive=True), process]
        for target in targets:
            try:
                target.terminate()
            except psutil.Error:
                pass
        _gone, alive = psutil.wait_procs(targets, timeout=3.0)
        for target in alive:
            try:
                target.kill()
            except psutil.Error:
                pass
        if alive:
            psutil.wait_procs(alive, timeout=1.0)
    except Exception:
        # Keep a bounded process-group fallback even if discovery fails.
        try:
            child.terminate()
            child.wait(timeout=3.0)
        except Exception:
            try:
                child.kill()
            except (ProcessLookupError, OSError):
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
            return
        _stop_child(child)

    signal.signal(signal.SIGINT, forward)
    signal.signal(signal.SIGTERM, forward)
    kind = str(metadata.get("kind") or "inference")
    if _cancellation_requested(run_dir, metadata_path):
        _finalize_cancelled(metadata_path, metadata, kind)
        log.close()
        return 130
    runner_start_time = _process_start_time(os.getpid())
    metadata.update(
        status="running", started_at=metadata.get("started_at") or utc_now(),
        runner_pid=os.getpid(),
        runner_process_start_time=runner_start_time,
    )
    lifecycle = metadata.setdefault("lifecycle", {})
    prefetch_details = metadata.setdefault(
        "prefetch", {"started_at": None, "ended_at": None, "error": None},
    )
    if prefetch_request is None:
        lifecycle["prefetch"] = "skipped"
    else:
        lifecycle["prefetch"] = "running"
        prefetch_details["started_at"] = utc_now()
    if not _publish_metadata(metadata_path, metadata, kind):
        log.close()
        return 130

    if prefetch_request is not None:
        def report_prefetch(value: dict[str, object]) -> None:
            metadata["progress"] = value
            metadata["transfer_progress"] = value
            if not _publish_metadata(metadata_path, metadata, kind):
                raise _RunCancelled("prefetch cancelled")

        try:
            with redirect_stdout(pane_stdout), redirect_stderr(pane_stderr):
                print("[las_manager] prefetch started", flush=True)
                prefetched = execute_prefetch_request(
                    prefetch_request,
                    progress=report_prefetch,
                    cancelled=lambda: interrupted or _cancellation_requested(
                        run_dir, metadata_path,
                    ),
                )
                print(f"[las_manager] prefetch completed: {prefetched}", flush=True)
        except BaseException as error:
            cancelled = interrupted or _cancellation_requested(run_dir, metadata_path)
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
            if cancelled:
                _finalize_cancelled(metadata_path, metadata, kind)
            else:
                _publish_metadata(metadata_path, metadata, kind)
            log.close()
            return 130 if cancelled else 1
        lifecycle["prefetch"] = "completed"
        prefetch_details["ended_at"] = utc_now()
        metadata["progress"] = {"phase": "prefetch", "state": "completed"}
        if not _publish_metadata(metadata_path, metadata, kind):
            log.close()
            return 130
    if interrupted or _cancellation_requested(run_dir, metadata_path):
        _finalize_cancelled(metadata_path, metadata, kind)
        log.close()
        return 130
    if not command:
        metadata.update(status="completed", ended_at=utc_now(), exit_code=0)
        lifecycle[kind] = "completed"
        metadata["progress"] = {"phase": kind, "state": "completed"}
        if not _publish_metadata(metadata_path, metadata, kind):
            log.close()
            return 130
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
    # This second durable check closes the practical pre-start race: requests
    # written after runner initialization or prefetch completion never reach
    # backend Popen. A request concurrent with Popen is caught immediately
    # afterwards and the just-created process group is stopped.
    if interrupted or _cancellation_requested(run_dir, metadata_path):
        _finalize_cancelled(metadata_path, metadata, kind)
        log.close()
        return 130
    try:
        child = subprocess.Popen(command, **popen_kwargs)
    except Exception:
        if interrupted or _cancellation_requested(run_dir, metadata_path):
            _finalize_cancelled(metadata_path, metadata, kind)
            log.close()
            return 130
        metadata.update(status="failed", ended_at=utc_now(), exit_code=None)
        metadata["lifecycle"][kind] = "failed"
        if not _publish_metadata(metadata_path, metadata, kind):
            log.close()
            return 130
        log.close()
        raise
    if interrupted or _cancellation_requested(run_dir, metadata_path):
        _stop_child(child)
        _finalize_cancelled(metadata_path, metadata, kind)
        log.close()
        return 130
    metadata.update(status="running", pid=child.pid, process_start_time=_process_start_time(child.pid))
    metadata["lifecycle"][kind] = "running"
    metadata["progress"] = {"phase": kind, "state": "running"}
    if not _publish_metadata(metadata_path, metadata, kind):
        _stop_child(child)
        log.close()
        return 130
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
    if interrupted:
        _finalize_cancelled(metadata_path, metadata, kind)
        log.close()
        return 130
    if not _publish_metadata(metadata_path, metadata, kind):
        log.close()
        return 130
    log.close()
    return returncode


if __name__ == "__main__":
    raise SystemExit(main())
