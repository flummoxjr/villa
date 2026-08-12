"""Durable Lasagna Manager, Open Data, inference, and training tools."""

from __future__ import annotations

from typing import Any, Literal, Optional

from mcp.server.fastmcp import Context

from ..core import mcp, _call, _strip_none, _wait_for_manager_run


Backend = Literal["fiber3d", "lasagna"]
QueueOrder = Literal["z", "morton", "random"]


def _durable_id(result: dict[str, Any]) -> str:
    value = result.get("run_id") or result.get("run_uuid")
    if not isinstance(value, str) or not value:
        raise RuntimeError("Lasagna Manager did not return a durable run id")
    return value


@mcp.tool()
async def vc3d_manager_status() -> dict[str, Any]:
    """Report manager availability, platform runner, catalog/cache paths, disk
    floor, and anonymous Open Data capabilities without starting work."""
    return await _call("manager.status", {})


@mcp.tool()
async def vc3d_manager_refresh_catalog() -> dict[str, Any]:
    """Conditionally revalidate the manager's Vesuvius Open Data catalog.
    Returns its hash/timestamps plus explicit stale and warning fields."""
    return await _call("manager.catalog_refresh", {}, timeout=65.0)


@mcp.tool()
async def vc3d_manager_list_volumes(
    sample_id: Optional[str] = None,
    format: Optional[str] = None,
    source_level: int = 0,
    allow_network: bool = True,
) -> dict[str, Any]:
    """List canonical remote volume identities and cached scales. Portable
    locators retain #vc-base-scale selectors; network requests never do."""
    return await _call(
        "manager.volumes",
        _strip_none(
            {
                "sampleId": sample_id,
                "format": format,
                "sourceLevel": source_level,
                "allowNetwork": allow_network,
            }
        ),
        timeout=65.0,
    )


@mcp.tool()
async def vc3d_manager_list_snapshots(
    backend: Optional[Backend] = None,
) -> dict[str, Any]:
    """Discover locally available Fiber3D and Lasagna checkpoints."""
    return await _call("manager.snapshots", _strip_none({"backend": backend}), timeout=65.0)


@mcp.tool()
async def vc3d_manager_prefetch(
    volume: str,
    scale: int,
    bbox_xyzxyz: Optional[list[int]] = None,
    workers: int = 64,
    order: QueueOrder = "z",
    remote_inventory: bool = True,
    wait: bool = False,
    ctx: Optional[Context] = None,
) -> dict[str, Any]:
    """Start a resumable durable scale or L0-XYZ-region prefetch. Completed
    compressed objects remain reusable after cancellation or disk-floor stops."""
    result = await _call(
        "manager.prefetch",
        _strip_none(
            {
                "volume": volume,
                "scale": scale,
                "bboxXyzxyz": bbox_xyzxyz,
                "workers": workers,
                "order": order,
                "remoteInventory": remote_inventory,
            }
        ),
        timeout=65.0,
    )
    return await _wait_for_manager_run(_durable_id(result), wait, result, ctx)


@mcp.tool()
async def vc3d_manager_run_inference(
    snapshot: str,
    volume: str,
    scale: int,
    source_mode: Literal["on_demand", "region_prefetch", "full_prefetch"],
    backend: Optional[Backend] = None,
    bbox_xyzxyz: Optional[list[int]] = None,
    workers: int = 64,
    order: QueueOrder = "z",
    remote_inventory: bool = True,
    legacy_config: Optional[str] = None,
    extra_args: Optional[list[str]] = None,
    wait: bool = False,
    ctx: Optional[Context] = None,
) -> dict[str, Any]:
    """Start durable Fiber3D or Lasagna inference. source_mode is mandatory so
    an agent cannot accidentally materialize a multi-terabyte scale."""
    result = await _call(
        "manager.inference_run",
        _strip_none(
            {
                "snapshot": snapshot,
                "volume": volume,
                "scale": scale,
                "backend": backend,
                "sourceMode": source_mode,
                "bboxXyzxyz": bbox_xyzxyz,
                "workers": workers,
                "order": order,
                "remoteInventory": remote_inventory,
                "legacyConfig": legacy_config,
                "extraArgs": extra_args,
            }
        ),
        timeout=65.0,
    )
    return await _wait_for_manager_run(_durable_id(result), wait, result, ctx)


@mcp.tool()
async def vc3d_manager_run_training(
    backend: Backend,
    config_path: str,
    resume_path: Optional[str] = None,
    device_ids: Optional[list[str]] = None,
    processes: int = 1,
    extra_args: Optional[list[str]] = None,
    wait: bool = False,
    ctx: Optional[Context] = None,
) -> dict[str, Any]:
    """Start durable training with an opaque backend configuration. Supports
    checkpoint resume, explicit devices, and torch.distributed.run."""
    result = await _call(
        "manager.training_run",
        _strip_none(
            {
                "backend": backend,
                "configPath": config_path,
                "resumePath": resume_path,
                "deviceIds": device_ids,
                "processes": processes,
                "extraArgs": extra_args,
            }
        ),
        timeout=65.0,
    )
    return await _wait_for_manager_run(_durable_id(result), wait, result, ctx)


@mcp.tool()
async def vc3d_manager_list_runs(
    kind: Optional[Literal["prefetch", "inference", "training"]] = None,
    backend: Optional[Backend] = None,
    status: Optional[str] = None,
    limit: int = 50,
) -> dict[str, Any]:
    """List and filter durable manager runs, including runs from prior VC3D
    sessions."""
    return await _call(
        "manager.runs",
        _strip_none(
            {"kind": kind, "backend": backend, "status": status, "limit": limit}
        ),
    )


@mcp.tool()
async def vc3d_manager_get_run(
    run_id: str, tail_lines: int = 0
) -> dict[str, Any]:
    """Return a durable run's lifecycle, transfer progress, artifacts, and a
    bounded log tail (0..200 lines)."""
    return await _call(
        "manager.run_status", {"runId": run_id, "tailLines": tail_lines}
    )


@mcp.tool()
async def vc3d_manager_cancel_run(run_id: str) -> dict[str, Any]:
    """Idempotently request process-tree and transfer cancellation. Valid cache
    objects are retained."""
    return await _call("manager.run_cancel", {"runId": run_id})


@mcp.tool()
async def vc3d_manager_validate_run(run_id: str) -> dict[str, Any]:
    """Validate completed inference artifacts and immutable coordinate/source
    provenance before attachment."""
    return await _call("manager.validate_run", {"runId": run_id}, timeout=65.0)


@mcp.tool()
async def vc3d_manager_attach_run(
    run_id: str, select: bool = True
) -> dict[str, Any]:
    """Explicitly attach a validated inference run to the active project and
    select it when requested."""
    return await _call(
        "manager.attach_run", {"runId": run_id, "select": select}, timeout=130.0
    )
