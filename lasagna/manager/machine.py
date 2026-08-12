"""Versioned JSON interface consumed by VC3D's agent bridge.

The human CLI deliberately keeps its table-oriented output.  This module is
the stable automation boundary: one JSON request in, one JSON envelope out.
"""

from __future__ import annotations

from dataclasses import asdict
import json
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys
import time
from typing import Any, Sequence

from .catalog import (
    get_catalog,
    index_volumes,
    resolve_volume,
    sanitize_catalog_metadata,
    sanitize_diagnostic_text,
    sanitize_locator,
)
from .config import ManagerConfig, config_path, display_config, load_config
from .open_data import validate_portable_bundle
from .prefetch import s3_access_policy, volume_cache_root
from .runs import (
    cancel_run,
    launch_inference,
    launch_prefetch,
    launch_training,
    _runtime_python,
    reconcile_runs,
    resolve_run,
    run_payload,
)
from .snapshots import index_snapshots, resolve_snapshot


SCHEMA_VERSION = 1


class MachineError(RuntimeError):
    def __init__(self, kind: str, message: str, **details: Any) -> None:
        super().__init__(message)
        self.kind = kind
        self.details = details


def _require_string(request: dict[str, Any], name: str) -> str:
    value = request.get(name)
    if not isinstance(value, str) or not value:
        raise MachineError("invalid_params", f"{name} must be a non-empty string", param=name)
    return value


def _optional_string_list(request: dict[str, Any], name: str) -> tuple[str, ...]:
    value = request.get(name, [])
    if not isinstance(value, list) or any(not isinstance(item, str) for item in value):
        raise MachineError("invalid_params", f"{name} must be an array of strings", param=name)
    return tuple(value)


def _bbox(request: dict[str, Any]) -> tuple[int, int, int, int, int, int] | None:
    value = request.get("bboxXyzxyz")
    if value is None:
        return None
    if not isinstance(value, list) or len(value) != 6 or any(
        not isinstance(item, int) or isinstance(item, bool) for item in value
    ):
        raise MachineError(
            "invalid_params", "bboxXyzxyz must contain six integer L0 coordinates",
            param="bboxXyzxyz",
        )
    return tuple(value)  # type: ignore[return-value]


def _public_run(payload: dict[str, Any]) -> dict[str, Any]:
    payload = dict(payload)
    payload.pop("private", None)
    environment = payload.get("environment")
    if isinstance(environment, dict):
        payload["environment"] = {
            key: value for key, value in environment.items()
            if key == "CUDA_VISIBLE_DEVICES"
        }
    return _credential_safe_value(payload)


_SENSITIVE_FIELD = re.compile(
    r"(?:access[_-]?token|api[_-]?key|authorization|client[_-]?secret|"
    r"credential|password|secret|signature|token)\Z",
    re.IGNORECASE,
)


def _credential_safe_value(value: Any, *, field: str = "") -> Any:
    """Sanitize legacy records before they cross the machine/RPC boundary."""

    if _SENSITIVE_FIELD.search(field):
        return "<redacted>" if value is not None else None
    if isinstance(value, dict):
        result: dict[str, Any] = {}
        for key, item in value.items():
            key_text = str(key)
            if key_text in {"catalog_metadata", "catalogMetadata"} and isinstance(
                item, dict
            ):
                item = sanitize_catalog_metadata(item)
            result[key_text] = _credential_safe_value(item, field=key_text)
        return result
    if isinstance(value, list):
        return [_credential_safe_value(item) for item in value]
    if isinstance(value, tuple):
        return [_credential_safe_value(item) for item in value]
    if isinstance(value, str):
        return sanitize_diagnostic_text(value)
    return value


def _redacted_locator(value: str) -> str:
    """Return a stable diagnostic locator without query credentials."""

    return sanitize_locator(value, redact_all_query=True)


def _public_config(config: ManagerConfig) -> dict[str, Any]:
    result = display_config(config)
    params = result.pop("params", ())
    rclone_params = result.pop("rclone_params", ())
    result["paramsCount"] = len(params) if isinstance(params, (list, tuple)) else 0
    result["rcloneParamsCount"] = (
        len(rclone_params) if isinstance(rclone_params, (list, tuple)) else 0
    )
    for key in ("catalog_url", "open_data_bucket", "upload_staging_s3"):
        value = result.get(key)
        if isinstance(value, str):
            result[key] = _redacted_locator(value)
    return result


def _cached_scales(config: ManagerConfig, volume: Any) -> list[int]:
    root = volume_cache_root(config, volume)
    if not root.is_dir():
        return []
    return sorted(
        int(child.name) for child in root.iterdir()
        if child.name.isdigit() and child.is_dir()
        and ((child / ".zarray").is_file() or (child / "zarr.json").is_file())
        and any(entry.name not in {".zarray", ".zattrs", "zarr.json"}
                for entry in child.iterdir())
    )


def _volume_payload(config: ManagerConfig, volume: Any, source_level: int) -> dict[str, Any]:
    source = volume.source_locator or volume.s3_url
    anonymous = s3_access_policy(source)[2] if source else False
    payload = volume.coordinate_identity(source_level)
    payload.update({
        "selector": volume.selector,
        "shapeZyx": list(volume.shape),
        "format": volume.data_format,
        "license": volume.license,
        "origin": volume.selected_origin,
        "catalogSha256": volume.catalog_sha256,
        "catalogFetchedAt": volume.catalog_fetched_at,
        "cachedScales": _cached_scales(config, volume),
        "cacheRoot": str(volume_cache_root(config, volume)),
        "anonymous": anonymous,
    })
    return _credential_safe_value(payload)


def _validated_run_source(
    record: dict[str, Any], provenance: dict[str, Any]
) -> dict[str, Any]:
    durable = record.get("source")
    if not isinstance(durable, dict):
        raise MachineError("invalid_state", "durable run has no source provenance")
    coordinate = durable.get("coordinate")
    if not isinstance(coordinate, dict):
        raise MachineError("invalid_state", "durable run has no coordinate identity")
    source = provenance.get("source")
    if not isinstance(source, dict):
        raise MachineError("invalid_state", "portable provenance has no source identity")
    durable_volume = durable.get("volume")
    if not isinstance(durable_volume, dict):
        durable_volume = {}
    expected = {
        "sample_id": coordinate.get("sampleId"),
        "volume_id": coordinate.get("volumeId"),
        "long_id": coordinate.get("longId"),
        "requested_group": coordinate.get("sourceLevel"),
    }
    for key, value in expected.items():
        if value is not None and source.get(key) != value:
            raise MachineError(
                "invalid_state",
                f"portable source {key} does not match the durable run",
                field=key,
            )
    if provenance.get("run_uuid") != record.get("run_uuid"):
        raise MachineError(
            "invalid_state", "portable run UUID does not match the durable run"
        )
    portable_coordinate = source.get("coordinate")
    if not isinstance(portable_coordinate, dict):
        raise MachineError(
            "invalid_state", "portable source has no canonical coordinate identity"
        )
    for key in (
        "sampleId", "volumeId", "longId", "sourceLocator", "sourceLevel",
        "portableLocator", "coordinateSpace", "coordinateScaleFactor",
        "originalVoxelSizeUm", "effectiveVoxelSizeUm",
    ):
        if portable_coordinate.get(key) != coordinate.get(key):
            raise MachineError(
                "invalid_state",
                f"portable coordinate field {key} differs from the durable run",
                field=key,
            )
    scale = provenance.get("source_scale")
    if isinstance(scale, dict):
        if scale.get("requested_group") != coordinate.get("sourceLevel"):
            raise MachineError(
                "invalid_state", "observed source group differs from the requested group"
            )
        observed_factor = scale.get("source_to_base_factor")
        expected_factor = coordinate.get("coordinateScaleFactor")
        if observed_factor is not None and observed_factor != expected_factor:
            raise MachineError(
                "invalid_state",
                "observed source-to-base factor differs from the coordinate identity",
            )
    return {
        "coordinate": coordinate,
        "mode": durable.get("mode"),
        "bboxXyzxyz": durable.get("bbox_xyzxyz"),
        "catalogSha256": durable_volume.get("catalog_sha256"),
    }


def _status(config: ManagerConfig | None, config_error: str | None) -> dict[str, Any]:
    capabilities = {
        "schemaVersion": SCHEMA_VERSION,
        "runRecordSchemaVersion": 2,
        "platformRunner": "windows-process-group" if os.name == "nt" else "posix-session",
        "sourceModes": ["on_demand", "region_prefetch", "full_prefetch"],
        "trainingBackends": ["fiber3d", "lasagna"],
        "anonymousOpenData": True,
        "tmuxOptional": True,
    }
    diagnostics: dict[str, Any] = {
        "config": {"available": config is not None, "error": config_error},
    }
    result: dict[str, Any] = {
        "available": False,
        "configPath": str(config_path()),
        "configError": config_error,
        "python": sys.executable,
        "platform": platform.platform(),
        "capabilities": capabilities,
        "diagnostics": diagnostics,
    }
    if config is not None:
        result["config"] = _public_config(config)

        def path_diagnostic(name: str) -> dict[str, Any]:
            path = config.resolved_path(name)
            if path is None:
                return {"configured": False, "writable": False}
            probe = path
            while not probe.exists() and probe != probe.parent:
                probe = probe.parent
            return {
                "configured": True,
                "path": str(path),
                "writable": probe.is_dir() and os.access(probe, os.W_OK),
            }

        diagnostics["paths"] = {
            "cache": path_diagnostic("cache_dir"),
            "output": path_diagnostic("output_dir"),
        }
        cache = config.resolved_path("cache_dir")
        if cache is not None:
            probe = cache
            while not probe.exists() and probe != probe.parent:
                probe = probe.parent
            try:
                usage = shutil.disk_usage(probe)
                result["cache"] = {
                    "path": str(cache),
                    "freeBytes": usage.free,
                    "minFreeGiB": config.cache_min_free_gib,
                }
            except OSError as error:
                result["cache"] = {"path": str(cache), "error": str(error)}

        runtime: dict[str, Any]
        modules = (
            "psutil", "boto3", "torch",
            "vesuvius.neural_tracing.fiber_trace_3d.infer",
            "vesuvius.neural_tracing.fiber_trace_3d.train",
            "preprocess_cos_omezarr", "train_tifxyz",
        )
        try:
            python = _runtime_python(config)
            script = (
                "import importlib.util,json\n"
                f"names={list(modules)!r}\n"
                "out={}\n"
                "for name in names:\n"
                "    try:\n"
                "        out[name]=importlib.util.find_spec(name) is not None\n"
                "    except (ImportError,AttributeError,ValueError):\n"
                "        out[name]=False\n"
                "print(json.dumps(out))\n"
            )
            completed = subprocess.run(
                [str(python), "-c", script], check=True, text=True,
                stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=10,
            )
            found = json.loads(completed.stdout)
            if not isinstance(found, dict):
                raise ValueError("runtime dependency probe returned a non-object")
            runtime = {"available": True, "python": str(python), "modules": found}
        except (FileNotFoundError, OSError, ValueError, subprocess.SubprocessError) as error:
            found = {name: False for name in modules}
            runtime = {
                "available": False,
                "error": f"{type(error).__name__}: {error}",
                "modules": found,
            }
        diagnostics["runtime"] = runtime
        try:
            cached = get_catalog(config, allow_network=False)
            validated_unix = float(cached.metadata.get("validated_unix", 0.0))
            diagnostics["catalog"] = {
                "cached": True,
                "stale": time.time() - validated_unix >= config.catalog_max_age_seconds,
                "sha256": cached.metadata.get("sha256"),
                "fetchedAt": cached.metadata.get("fetched_at"),
                "validatedAt": cached.metadata.get("validated_at"),
            }
        except (FileNotFoundError, OSError, RuntimeError, ValueError) as error:
            diagnostics["catalog"] = {"cached": False, "stale": True, "warning": str(error)}

        def has(*names: str) -> bool:
            return runtime.get("available") is True and all(found.get(name) is True for name in names)

        capability_availability = {
            "prefetch": {"available": has("psutil", "boto3")},
            "fiber3dInference": {
                "available": has("torch", "vesuvius.neural_tracing.fiber_trace_3d.infer"),
            },
            "fiber3dTraining": {
                "available": has("torch", "vesuvius.neural_tracing.fiber_trace_3d.train"),
            },
            "lasagnaInference": {"available": has("torch", "preprocess_cos_omezarr")},
            "lasagnaTraining": {"available": has("torch", "train_tifxyz")},
        }
        for capability, value in capability_availability.items():
            if not value["available"]:
                value["reason"] = "required runtime modules are unavailable"
        capabilities["availability"] = capability_availability
        paths_ready = all(
            value.get("writable") is True for value in diagnostics["paths"].values()
        )
        result["available"] = has("psutil", "boto3") and paths_ready
    return result


def execute(action: str, request: dict[str, Any], config: ManagerConfig) -> dict[str, Any]:
    if action == "catalog-refresh":
        cache = get_catalog(config, force_refresh=True)
        return {
            "sha256": cache.metadata.get("sha256"),
            "fetchedAt": cache.metadata.get("fetched_at"),
            "validatedAt": cache.metadata.get("validated_at"),
            "sampleCount": len(cache.document.get("samples", {})),
            "stale": cache.warning is not None,
            "warning": cache.warning,
        }

    if action == "volumes":
        source_level = request.get("sourceLevel", 0)
        if not isinstance(source_level, int) or isinstance(source_level, bool) or source_level < 0 or source_level > 5:
            raise MachineError("invalid_params", "sourceLevel must be an integer from 0 through 5", param="sourceLevel")
        cache = get_catalog(config, allow_network=request.get("allowNetwork", True) is not False)
        records = index_volumes(cache)
        sample = request.get("sampleId")
        data_format = request.get("format")
        if sample is not None:
            records = [record for record in records if record.sample_id == sample]
        if data_format is not None:
            records = [record for record in records if record.data_format == data_format]
        return {
            "volumes": [_volume_payload(config, record, source_level) for record in records],
            "catalogSha256": cache.metadata.get("sha256"),
            "stale": cache.warning is not None,
            "warning": cache.warning,
        }

    if action == "snapshots":
        backend = request.get("backend")
        if backend not in {None, "fiber3d", "lasagna"}:
            raise MachineError("invalid_params", "backend must be fiber3d or lasagna", param="backend")
        records = index_snapshots(config)
        if backend:
            records = [record for record in records if record.backend == backend]
        return {"snapshots": [asdict(record) for record in records]}

    if action in {"prefetch", "inference-run"}:
        catalog = get_catalog(config)
        volume = resolve_volume(index_volumes(catalog), _require_string(request, "volume"))
        scale = request.get("scale")
        if not isinstance(scale, int) or isinstance(scale, bool) or scale < 0:
            raise MachineError("invalid_params", "scale must be a non-negative integer", param="scale")
        workers = request.get("workers", 64)
        if not isinstance(workers, int) or isinstance(workers, bool) or workers < 1:
            raise MachineError("invalid_params", "workers must be a positive integer", param="workers")
        bbox = _bbox(request)
        remote_inventory = request.get("remoteInventory", True)
        if not isinstance(remote_inventory, bool):
            raise MachineError("invalid_params", "remoteInventory must be boolean", param="remoteInventory")
        order = request.get("order", "z")
        if action == "prefetch":
            run_dir = launch_prefetch(
                config, volume, scale, bbox_xyzxyz=bbox, workers=workers,
                remote_inventory=remote_inventory, order=order,
            )
        else:
            source_mode = _require_string(request, "sourceMode")
            snapshots = index_snapshots(config)
            backend = request.get("backend")
            if backend:
                snapshots = [record for record in snapshots if record.backend == backend]
            snapshot = resolve_snapshot(snapshots, _require_string(request, "snapshot"))
            run_dir = launch_inference(
                config, snapshot, volume, scale,
                original_argv=["machine", action],
                extra_args=_optional_string_list(request, "extraArgs"),
                legacy_config=request.get("legacyConfig"),
                source_mode=source_mode,
                bbox_xyzxyz=bbox,
                download_workers=workers,
                remote_inventory=remote_inventory,
                download_order=order,
                launcher="detached",
            )
        _path, record = resolve_run(config, run_dir.name)
        return _public_run(run_payload(run_dir, record))

    if action == "training-run":
        processes = request.get("processes", 1)
        if not isinstance(processes, int) or isinstance(processes, bool):
            raise MachineError("invalid_params", "processes must be an integer", param="processes")
        run_dir = launch_training(
            config,
            _require_string(request, "backend"),
            _require_string(request, "configPath"),
            resume=request.get("resumePath"),
            device_ids=_optional_string_list(request, "deviceIds"),
            processes=processes,
            extra_args=_optional_string_list(request, "extraArgs"),
        )
        _path, record = resolve_run(config, run_dir.name)
        return _public_run(run_payload(run_dir, record))

    if action == "runs":
        records = reconcile_runs(config)
        kind = request.get("kind")
        backend = request.get("backend")
        status = request.get("status")
        limit = request.get("limit", 50)
        if not isinstance(limit, int) or isinstance(limit, bool) or not 1 <= limit <= 200:
            raise MachineError("invalid_params", "limit must be from 1 through 200", param="limit")
        values = []
        for path, record in records:
            if kind is not None and (record.get("kind") or "inference") != kind:
                continue
            if backend is not None and record.get("backend") != backend:
                continue
            if status is not None and record.get("status") != status:
                continue
            values.append(_public_run(run_payload(path, record)))
        return {"runs": values[:limit]}

    if action == "run-status":
        run_dir, record = resolve_run(config, _require_string(request, "runId"))
        reconcile_runs(config)
        run_dir, record = resolve_run(config, _require_string(request, "runId"))
        tail_lines = request.get("tailLines", 0)
        if not isinstance(tail_lines, int) or isinstance(tail_lines, bool):
            raise MachineError("invalid_params", "tailLines must be an integer", param="tailLines")
        return _public_run(run_payload(run_dir, record, tail_lines=tail_lines))

    if action == "run-cancel":
        return _public_run(cancel_run(config, _require_string(request, "runId")))

    if action == "validate-run":
        run_dir, record = resolve_run(config, _require_string(request, "runId"))
        if (record.get("kind") or "inference") != "inference" or record.get("status") != "completed":
            raise MachineError("invalid_state", "only completed inference runs can be validated")
        bundle = run_dir / str(record.get("artifacts", {}).get("root", "artifacts"))
        provenance = validate_portable_bundle(bundle)
        source_identity = _validated_run_source(record, provenance)
        manifest = record.get("artifacts", {}).get("manifest")
        manifest_path = run_dir / str(manifest) if manifest else None
        if manifest_path is None or not manifest_path.is_file():
            raise MachineError("artifact_missing", "inference manifest is missing", runId=record.get("run_uuid"))
        try:
            manifest_document = json.loads(manifest_path.read_text(encoding="utf-8"))
        except (OSError, ValueError) as error:
            raise MachineError(
                "artifact_missing", f"inference manifest is unreadable: {error}"
            ) from error
        if not isinstance(manifest_document, dict):
            raise MachineError("invalid_state", "inference manifest must be an object")
        source_scale = provenance.get("source_scale")
        if isinstance(source_scale, dict):
            observed_base = source_scale.get("base_shape_zyx")
            manifest_base = manifest_document.get("base_shape_zyx")
            if observed_base is not None and manifest_base != observed_base:
                raise MachineError(
                    "invalid_state",
                    "manifest base shape differs from observed source-to-base provenance",
                )
        product = provenance.get("product")
        if isinstance(product, dict):
            for field in ("source_to_base", "base_shape_zyx"):
                if field in product and product.get(field) != manifest_document.get(field):
                    raise MachineError(
                        "invalid_state",
                        f"manifest {field} differs from portable product provenance",
                    )
        return {
            "valid": True,
            "runId": record.get("run_uuid"),
            "artifactKind": provenance.get("artifact_kind"),
            "manifestLocation": str(manifest_path),
            "provenance": provenance,
            "source": source_identity,
        }

    raise MachineError("unknown_action", f"unknown machine action: {action}")


def envelope(action: str, request: dict[str, Any]) -> dict[str, Any]:
    if action == "status":
        try:
            config = load_config()
            result = _status(config, None)
        except (FileNotFoundError, ValueError, OSError) as error:
            result = _status(None, str(error))
        return {"schemaVersion": SCHEMA_VERSION, "ok": True, "data": result}
    try:
        result = execute(action, request, load_config())
        return {"schemaVersion": SCHEMA_VERSION, "ok": True, "data": result}
    except MachineError as error:
        return {
            "schemaVersion": SCHEMA_VERSION,
            "ok": False,
            "error": {"kind": error.kind, "message": str(error), "details": error.details},
        }
    except (FileExistsError, FileNotFoundError, RuntimeError, ValueError, OSError) as error:
        return {
            "schemaVersion": SCHEMA_VERSION,
            "ok": False,
            "error": {"kind": type(error).__name__, "message": str(error), "details": {}},
        }


def main(argv: Sequence[str] | None = None) -> int:
    values = list(sys.argv[1:] if argv is None else argv)
    if not values:
        result = {
            "schemaVersion": SCHEMA_VERSION,
            "ok": False,
            "error": {"kind": "invalid_params", "message": "machine action is required", "details": {}},
        }
    else:
        action = values[0]
        raw = values[1] if len(values) > 1 else "{}"
        try:
            request = json.loads(raw)
            if not isinstance(request, dict):
                raise ValueError("request JSON must be an object")
            result = envelope(action, request)
        except (ValueError, json.JSONDecodeError) as error:
            result = {
                "schemaVersion": SCHEMA_VERSION,
                "ok": False,
                "error": {"kind": "invalid_json", "message": str(error), "details": {}},
            }
    sys.stdout.write(json.dumps(result, separators=(",", ":"), sort_keys=True) + "\n")
    return 0
