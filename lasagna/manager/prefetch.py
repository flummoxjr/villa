from __future__ import annotations

from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import shutil
import tempfile
import threading
import time
from typing import Callable
from urllib.parse import urlsplit
import uuid

from .catalog import (
    VolumeRecord,
    validate_catalog_component,
    validate_downloadable_s3_prefix,
    validate_s3_locator,
)
from .config import ManagerConfig


PREFETCH_REQUEST_VERSION = 2
_LEASE_STALE_SECONDS = 120.0
_LEASE_HEARTBEAT_SECONDS = 5.0
_LEASE_PUBLISH_GRACE_SECONDS = 5.0
_PUBLIC_OPEN_DATA_BUCKET = "vesuvius-challenge-open-data"


def _canonical_s3_source(source: str) -> tuple[str, str | None]:
    """Return a downloader-compatible S3 URI and its explicit region."""
    source = source.split("#", 1)[0]
    validate_s3_locator(source)
    if source.startswith("s3://"):
        return source, None
    if source.startswith("s3+"):
        scheme_end = source.find("://")
        if scheme_end <= 3:
            raise ValueError("prefetch source has an invalid regional S3 URL")
        region = source[3:scheme_end]
        if not region or any(
            character not in "abcdefghijklmnopqrstuvwxyz0123456789-"
            for character in region
        ):
            raise ValueError("prefetch source has an invalid S3 region")
        return "s3://" + source[scheme_end + 3:], region
    raise ValueError("prefetch source must be an S3 URL")


def _s3_bucket(source: str) -> str:
    canonical, _ = _canonical_s3_source(source)
    return urlsplit(canonical).netloc


def s3_access_policy(source: str) -> tuple[str, str | None, bool]:
    """Canonicalize an S3 source and select its credential policy.

    Only the configured Vesuvius Open Data bucket is forced anonymous. Other
    buckets intentionally retain boto3's normal credential-chain behavior.
    """
    canonical, region = _canonical_s3_source(source)
    return canonical, region, _s3_bucket(canonical) == _PUBLIC_OPEN_DATA_BUCKET


def _atomic_lease_json(path: Path, value: dict[str, object]) -> None:
    descriptor, temporary = tempfile.mkstemp(prefix=f".{path.name}.", dir=path.parent)
    try:
        with os.fdopen(descriptor, "w", encoding="utf-8") as handle:
            json.dump(value, handle, sort_keys=True, separators=(",", ":"))
            handle.write("\n")
            handle.flush()
            os.fsync(handle.fileno())
        os.replace(temporary, path)
    finally:
        try:
            os.unlink(temporary)
        except FileNotFoundError:
            pass


def _process_creation_time() -> float | None:
    try:
        import psutil
        return float(psutil.Process(os.getpid()).create_time())
    except Exception:
        return None


def _lease_owner_is_alive(owner: dict[str, object]) -> bool:
    pid = owner.get("pid")
    expected_creation = owner.get("processCreationTime")
    if not isinstance(pid, int) or isinstance(pid, bool) or pid <= 0:
        return False
    try:
        import psutil
        process = psutil.Process(pid)
        if not process.is_running():
            return False
        if isinstance(expected_creation, (int, float)):
            return abs(process.create_time() - float(expected_creation)) < 0.01
        return True
    except Exception:
        try:
            os.kill(pid, 0)
            return True
        except (OSError, ValueError):
            return False


def _read_lease(path: Path) -> dict[str, object] | None:
    try:
        value = json.loads((path / "lease.json").read_text(encoding="utf-8"))
        return value if isinstance(value, dict) else None
    except (OSError, ValueError):
        return None


def _lease_is_stale(owner: dict[str, object] | None, now: float,
                    ownerless_age: float | None = None) -> bool:
    if owner is None:
        return ownerless_age is None or ownerless_age > _LEASE_PUBLISH_GRACE_SECONDS
    heartbeat = owner.get("heartbeatUnix")
    if not isinstance(heartbeat, (int, float)) or now - float(heartbeat) > _LEASE_STALE_SECONDS:
        return True
    return not _lease_owner_is_alive(owner)


@contextmanager
def _transfer_lease(
    destination: Path,
    source: str,
    scale: int,
    *,
    progress: Callable[[dict[str, object]], None] | None = None,
    cancelled: Callable[[], bool] | None = None,
):
    lease_root = destination / ".manager-leases"
    lease_root.mkdir(parents=True, exist_ok=True)
    lease_id = hashlib.sha256(f"{source}\n{scale}".encode("utf-8")).hexdigest()[:24]
    lease_path = lease_root / f"scale-{scale}-{lease_id}.lock"
    owner_uuid = str(uuid.uuid4())
    owner = {
        "schemaVersion": 1,
        "uuid": owner_uuid,
        "pid": os.getpid(),
        "processCreationTime": _process_creation_time(),
        "createdUnix": time.time(),
        "heartbeatUnix": time.time(),
        "sourceHash": hashlib.sha256(source.encode("utf-8")).hexdigest(),
        "scale": scale,
    }
    last_wait_report = 0.0
    while True:
        if cancelled is not None and cancelled():
            raise RuntimeError("prefetch cancelled while waiting for the shared transfer lease")
        try:
            lease_path.mkdir()
        except FileExistsError:
            now = time.time()
            existing = _read_lease(lease_path)
            try:
                ownerless_age = max(0.0, now - lease_path.stat().st_mtime)
            except OSError:
                continue
            if _lease_is_stale(existing, now, ownerless_age):
                stale_path = lease_root / f".{lease_path.name}.stale.{uuid.uuid4()}"
                try:
                    os.replace(lease_path, stale_path)
                except (FileNotFoundError, OSError):
                    continue
                shutil.rmtree(stale_path, ignore_errors=True)
                continue
            if progress is not None and now - last_wait_report >= 2.0:
                progress({
                    "phase": "lease",
                    "state": "waiting",
                    "scale": scale,
                    "ownerPid": existing.get("pid") if existing else None,
                })
                last_wait_report = now
            time.sleep(1.0)
            continue
        _atomic_lease_json(lease_path / "lease.json", owner)
        break

    stop_heartbeat = threading.Event()

    def heartbeat() -> None:
        while not stop_heartbeat.wait(_LEASE_HEARTBEAT_SECONDS):
            current = _read_lease(lease_path)
            if current is None or current.get("uuid") != owner_uuid:
                return
            owner["heartbeatUnix"] = time.time()
            try:
                _atomic_lease_json(lease_path / "lease.json", owner)
            except OSError:
                return

    heartbeat_thread = threading.Thread(target=heartbeat, daemon=True)
    heartbeat_thread.start()
    try:
        if progress is not None:
            progress({"phase": "lease", "state": "acquired", "scale": scale})
        yield
    finally:
        stop_heartbeat.set()
        heartbeat_thread.join(timeout=_LEASE_HEARTBEAT_SECONDS + 1.0)
        current = _read_lease(lease_path)
        if current is not None and current.get("uuid") == owner_uuid:
            retired_path = lease_root / f".{lease_path.name}.released.{owner_uuid}"
            try:
                os.replace(lease_path, retired_path)
            except (FileNotFoundError, OSError):
                pass
            else:
                shutil.rmtree(retired_path, ignore_errors=True)


def volume_cache_root(config: ManagerConfig, volume: VolumeRecord) -> Path:
    cache = config.resolved_path("cache_dir", required=True)
    assert cache is not None
    sample_id = validate_catalog_component(volume.sample_id, "sample ID")
    long_id = validate_catalog_component(volume.long_id, "volume long ID")
    validate_catalog_component(volume.volume_id, "volume ID")
    source = volume.source_locator or volume.s3_url or volume.selector
    source_hash = hashlib.sha256(source.encode("utf-8")).hexdigest()[:16]
    cache_root = cache.resolve()
    volumes_root = (cache_root / "volumes").resolve()
    try:
        volumes_root.relative_to(cache_root)
    except ValueError as error:
        raise ValueError("resolved volumes directory escapes the cache root") from error
    modern = (volumes_root / sample_id / long_id / source_hash).resolve()
    try:
        modern.relative_to(volumes_root)
    except ValueError as error:
        raise ValueError("resolved volume cache target escapes the cache root") from error

    # A pre-v2 cache remains safe to reuse only when its source sidecar proves
    # that it contains the same origin.  Never mix a changed catalog origin
    # into an unversioned directory.
    legacy = (volumes_root / sample_id / long_id).resolve()
    try:
        legacy.relative_to(volumes_root)
    except ValueError as error:
        raise ValueError("resolved legacy volume cache target escapes the cache root") from error
    attrs = legacy / ".zattrs"
    if attrs.is_file():
        try:
            import json
            value = json.loads(attrs.read_text(encoding="utf-8"))
            if value.get("_download", {}).get("source", "").rstrip("/") == source.rstrip("/"):
                return legacy
        except (OSError, ValueError, AttributeError):
            pass
    return modern


def prefetch_volume(
    config: ManagerConfig,
    volume: VolumeRecord,
    scale: int,
    *,
    workers: int = 64,
    remote_inventory: bool = True,
    bbox_xyzxyz: tuple[int, int, int, int, int, int] | None = None,
    order: str = "z",
    min_free_gib: float | None = None,
) -> Path:
    if scale < 0:
        raise ValueError("scale must be a non-negative OME-Zarr group index")
    if workers <= 0:
        raise ValueError("workers must be a positive integer")
    if not volume.s3_url:
        raise ValueError(f"volume {volume.selector!r} has no supported S3 origin")
    destination = volume_cache_root(config, volume)
    request = build_prefetch_request(
        volume, destination, scale, workers=workers,
        remote_inventory=remote_inventory, bbox_xyzxyz=bbox_xyzxyz,
        order=order,
        min_free_gib=config.cache_min_free_gib if min_free_gib is None else min_free_gib,
    )
    return execute_prefetch_request(request)


def build_prefetch_request(
    volume: VolumeRecord,
    destination: Path,
    scale: int,
    *,
    workers: int = 64,
    remote_inventory: bool = True,
    bbox_xyzxyz: tuple[int, int, int, int, int, int] | None = None,
    order: str = "z",
    min_free_gib: float = 0.0,
) -> dict[str, object]:
    if scale < 0:
        raise ValueError("scale must be a non-negative OME-Zarr group index")
    if workers <= 0:
        raise ValueError("workers must be a positive integer")
    if not volume.s3_url:
        raise ValueError(f"volume {volume.selector!r} has no supported S3 origin")
    if order not in {"z", "morton", "random"}:
        raise ValueError("prefetch order must be one of: z, morton, random")
    if min_free_gib < 0:
        raise ValueError("min_free_gib must be non-negative")
    if bbox_xyzxyz is not None:
        if len(bbox_xyzxyz) != 6 or any(
            not isinstance(value, int) or isinstance(value, bool)
            for value in bbox_xyzxyz
        ):
            raise ValueError("bbox_xyzxyz must contain six integer L0 coordinates")
        if any(bbox_xyzxyz[index] >= bbox_xyzxyz[index + 3] for index in range(3)):
            raise ValueError("bbox_xyzxyz minima must be smaller than maxima")
    source, region, anon = s3_access_policy(volume.source_locator or volume.s3_url)
    validate_downloadable_s3_prefix(source)
    return {
        "version": PREFETCH_REQUEST_VERSION,
        "source": source,
        "region": region,
        "destination": str(destination),
        "scale": int(scale),
        "workers": int(workers),
        "anon": anon,
        "remote_inventory": bool(remote_inventory),
        "bbox_xyzxyz": list(bbox_xyzxyz) if bbox_xyzxyz is not None else None,
        "order": order,
        "min_free_gib": float(min_free_gib),
    }


def execute_prefetch_request(
    request: dict[str, object],
    *,
    progress: Callable[[dict[str, object]], None] | None = None,
    cancelled: Callable[[], bool] | None = None,
) -> Path:
    if request.get("version") not in {1, PREFETCH_REQUEST_VERSION}:
        raise ValueError(f"unsupported prefetch request version: {request.get('version')!r}")
    source = request.get("source")
    destination_value = request.get("destination")
    scale = request.get("scale")
    workers = request.get("workers")
    anon = request.get("anon")
    region = request.get("region")
    remote_inventory = request.get("remote_inventory")
    bbox_value = request.get("bbox_xyzxyz")
    order = request.get("order", "z")
    min_free_gib = request.get("min_free_gib", 0.0)
    if not isinstance(source, str):
        raise ValueError("prefetch source must be an S3 URL")
    source, source_region = _canonical_s3_source(source)
    validate_downloadable_s3_prefix(source)
    if region is None:
        region = source_region
    if region is not None and (not isinstance(region, str) or not region):
        raise ValueError("prefetch region must be a non-empty string when supplied")
    if not isinstance(destination_value, str) or not destination_value:
        raise ValueError("prefetch destination must be a non-empty path")
    if not isinstance(scale, int) or isinstance(scale, bool) or scale < 0:
        raise ValueError("prefetch scale must be a non-negative integer")
    if not isinstance(workers, int) or isinstance(workers, bool) or workers <= 0:
        raise ValueError("prefetch workers must be a positive integer")
    if not isinstance(anon, bool):
        raise ValueError("prefetch anon must be boolean")
    if _s3_bucket(source) == _PUBLIC_OPEN_DATA_BUCKET and not anon:
        raise ValueError("public Open Data prefetch must use anonymous S3 access")
    if not isinstance(remote_inventory, bool):
        raise ValueError("prefetch remote_inventory must be boolean")
    if bbox_value is not None and (
        not isinstance(bbox_value, list) or len(bbox_value) != 6
        or any(not isinstance(value, int) or isinstance(value, bool) for value in bbox_value)
    ):
        raise ValueError("prefetch bbox_xyzxyz must contain six integers")
    if order not in {"z", "morton", "random"}:
        raise ValueError("prefetch order must be one of: z, morton, random")
    if not isinstance(min_free_gib, (int, float)) or isinstance(min_free_gib, bool) or min_free_gib < 0:
        raise ValueError("prefetch min_free_gib must be non-negative")
    destination = Path(destination_value)
    destination.mkdir(parents=True, exist_ok=True)
    free_bytes = shutil.disk_usage(destination).free
    required_free = int(float(min_free_gib) * 1024 * 1024 * 1024)
    if free_bytes < required_free:
        raise RuntimeError(
            f"prefetch requires {float(min_free_gib):g} GiB free; "
            f"only {free_bytes / (1024 ** 3):.2f} GiB is available"
        )
    if progress:
        progress({"phase": "prefetch", "state": "starting", "source": source,
                  "scale": scale, "bboxXyzxyz": bbox_value})
    from lasagna.scripts.download_omezarr import download

    latest_transfer: dict[str, object] = {}

    def report_transfer(value: dict[str, object]) -> None:
        latest_transfer.clear()
        latest_transfer.update(value)
        if progress:
            progress(value)

    with _transfer_lease(
        destination, source, scale, progress=progress, cancelled=cancelled,
    ):
        result = download(
            source=source,
            dest=str(destination),
            scales=[scale],
            bbox_xyzxyz=tuple(bbox_value) if bbox_value is not None else None,
            workers=workers,
            anon=anon,
            region=region,
            remote_inventory=remote_inventory,
            order=str(order),
            progress_callback=report_transfer if progress else None,
            cancel_check=cancelled,
            min_free_bytes=required_free,
        )
    if result != 0:
        raise RuntimeError(f"volume download failed with exit status {result}")
    if progress:
        completed = {
            key: value for key, value in latest_transfer.items()
            if key not in {"phase", "state"}
        }
        completed.update({"phase": "prefetch", "state": "completed", "scale": scale})
        progress(completed)
    return destination / str(scale)
