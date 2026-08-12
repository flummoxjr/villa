"""Shared Spiral controller tools."""

from __future__ import annotations

from typing import Any, Literal, Optional

from mcp.server.fastmcp import Context

from ..core import mcp, _call, _strip_none, _wait_for_spiral_operation

ConnectionMode = Literal["local", "direct", "ssh"]
CredentialSource = Literal["default", "environment", "file", "ssh_auto"]
InputKind = Literal["patch", "fiber", "pcl"]


def _operation_id(result: dict[str, Any]) -> str:
    value = result.get("operationId")
    if not isinstance(value, str) or not value.startswith("spiral-op-"):
        raise RuntimeError("VC3D did not return a Spiral operation id")
    return value


async def _launch(
    method: str,
    params: dict[str, Any],
    wait: bool,
    ctx: Optional[Context],
) -> dict[str, Any]:
    result = await _call(method, params)
    return await _wait_for_spiral_operation(
        _operation_id(result), wait, result, ctx
    )


@mcp.tool()
async def vc3d_spiral_status() -> dict[str, Any]:
    """Return sanitized Spiral connection, session, event-cursor, and
    operation diagnostics."""
    return await _call("spiral.status", {})


@mcp.tool()
async def vc3d_spiral_list_profiles() -> dict[str, Any]:
    """List saved Spiral profiles without credential values or references."""
    return await _call("spiral.profiles", {})


@mcp.tool()
async def vc3d_spiral_connect(
    profile_id: Optional[str] = None,
    mode: Optional[ConnectionMode] = None,
    endpoint: Optional[str] = None,
    ssh_destination: Optional[str] = None,
    remote_service_port: Optional[int] = None,
    dataset_root: Optional[str] = None,
    output_root: Optional[str] = None,
    cache_root: Optional[str] = None,
    local_root_prefix: Optional[str] = None,
    credential_source: CredentialSource = "default",
    credential_ref: Optional[str] = None,
    wait: bool = False,
    ctx: Optional[Context] = None,
) -> dict[str, Any]:
    """Connect through a saved profile or an ephemeral local/direct/SSH
    specification. Credentials are referenced by environment name or file;
    raw API keys are never accepted."""
    return await _launch(
        "spiral.connect",
        _strip_none({
            "profileId": profile_id,
            "mode": mode,
            "endpoint": endpoint,
            "sshDestination": ssh_destination,
            "remoteServicePort": remote_service_port,
            "datasetRoot": dataset_root,
            "outputRoot": output_root,
            "cacheRoot": cache_root,
            "localRootPrefix": local_root_prefix,
            "credentialSource": credential_source,
            "credentialRef": credential_ref,
        }),
        wait,
        ctx,
    )


@mcp.tool()
async def vc3d_spiral_disconnect(
    force: bool = False,
    wait: bool = False,
    ctx: Optional[Context] = None,
) -> dict[str, Any]:
    """Disconnect VC3D. force is required for an owned local service or when
    active operations may continue remotely."""
    return await _launch("spiral.disconnect", {"force": force}, wait, ctx)


@mcp.tool()
async def vc3d_spiral_reconnect(
    wait: bool = False, ctx: Optional[Context] = None
) -> dict[str, Any]:
    """Reconnect and re-resolve the configured credential source."""
    return await _launch("spiral.reconnect", {}, wait, ctx)


@mcp.tool()
async def vc3d_spiral_get_configuration() -> dict[str, Any]:
    """Return the service-advertised Spiral configuration catalog."""
    return await _call("spiral.configuration", {})


@mcp.tool()
async def vc3d_spiral_get_dataset() -> dict[str, Any]:
    """Return the service-advertised dataset and checkpoint inventory."""
    return await _call("spiral.dataset", {})


@mcp.tool()
async def vc3d_spiral_list_events(
    cursor: int = 0, limit: int = 100
) -> dict[str, Any]:
    """Poll structured Spiral events by controller-stable cursor."""
    return await _call("spiral.events", {"cursor": cursor, "limit": limit})


@mcp.tool()
async def vc3d_spiral_get_operation(operation_id: str) -> dict[str, Any]:
    """Get one Spiral operation record."""
    return await _call("spiral.operation_status", {"operationId": operation_id})


@mcp.tool()
async def vc3d_spiral_cancel_operation(operation_id: str) -> dict[str, Any]:
    """Idempotently cancel a cancellable Spiral operation."""
    return await _call("spiral.operation_cancel", {"operationId": operation_id})


@mcp.tool()
async def vc3d_spiral_rebuild(
    confirm: bool,
    defaults: Optional[bool] = None,
    request: Optional[dict[str, Any]] = None,
    wait: bool = False,
    ctx: Optional[Context] = None,
) -> dict[str, Any]:
    """Rebuild the resident Spiral session. Requires confirm=true and exactly
    one of defaults=true or an opaque request object."""
    return await _launch(
        "spiral.rebuild",
        _strip_none({"confirm": confirm, "defaults": defaults, "request": request}),
        wait,
        ctx,
    )


@mcp.tool()
async def vc3d_spiral_run(
    iterations: int,
    influence_config: Optional[dict[str, Any]] = None,
    run_config: Optional[dict[str, Any]] = None,
    inputs: Optional[dict[str, Any]] = None,
    wait: bool = False,
    ctx: Optional[Context] = None,
) -> dict[str, Any]:
    """Run positive Spiral iterations while preserving opaque configuration,
    influence, input, and unknown future fields."""
    return await _launch(
        "spiral.run",
        _strip_none({
            "iterations": iterations,
            "influenceConfig": influence_config,
            "runConfig": run_config,
            "inputs": inputs,
        }),
        wait,
        ctx,
    )


@mcp.tool()
async def vc3d_spiral_stop(
    wait: bool = False, ctx: Optional[Context] = None
) -> dict[str, Any]:
    """Request stop-after-iteration for the current Spiral run."""
    return await _launch("spiral.stop", {}, wait, ctx)


@mcp.tool()
async def vc3d_spiral_export_preview(
    wait: bool = False, ctx: Optional[Context] = None
) -> dict[str, Any]:
    """Export, download, validate, and cache a Spiral preview artifact."""
    return await _launch("spiral.preview_export", {}, wait, ctx)


@mcp.tool()
async def vc3d_spiral_save_checkpoint(
    name: str,
    wait: bool = False,
    ctx: Optional[Context] = None,
) -> dict[str, Any]:
    """Save a named checkpoint on the service host."""
    return await _launch("spiral.checkpoint_save", {"name": name}, wait, ctx)


@mcp.tool()
async def vc3d_spiral_download_checkpoint(
    local_path: str,
    wait: bool = False,
    ctx: Optional[Context] = None,
) -> dict[str, Any]:
    """Create and atomically download a checkpoint to an absolute local path."""
    return await _launch(
        "spiral.checkpoint_download", {"localPath": local_path}, wait, ctx
    )


@mcp.tool()
async def vc3d_spiral_load_checkpoint(
    host_path: Optional[str] = None,
    local_path: Optional[str] = None,
    allow_rebuild: bool = False,
    wait: bool = False,
    ctx: Optional[Context] = None,
) -> dict[str, Any]:
    """Load exactly one service-advertised host checkpoint or existing local
    checkpoint. Rebuild permission is always explicit."""
    return await _launch(
        "spiral.checkpoint_load",
        _strip_none({
            "hostPath": host_path,
            "localPath": local_path,
            "allowRebuild": allow_rebuild,
        }),
        wait,
        ctx,
    )


@mcp.tool()
async def vc3d_spiral_upload_input(
    kind: InputKind,
    local_path: str,
    input_id: str,
    role: Optional[str] = None,
    wait: bool = False,
    ctx: Optional[Context] = None,
) -> dict[str, Any]:
    """Hash and upload a local patch directory, fiber JSON, or PCL input.
    role is accepted only for PCL input."""
    return await _launch(
        "spiral.input_upload",
        _strip_none({
            "kind": kind,
            "localPath": local_path,
            "inputId": input_id,
            "role": role,
        }),
        wait,
        ctx,
    )


@mcp.tool()
async def vc3d_spiral_remove_input(
    kind: InputKind,
    input_id: str,
    wait: bool = False,
    ctx: Optional[Context] = None,
) -> dict[str, Any]:
    """Remove an ephemeral Spiral input that has not been committed."""
    return await _launch(
        "spiral.input_remove", {"kind": kind, "inputId": input_id}, wait, ctx
    )


@mcp.tool()
async def vc3d_spiral_commit_inputs(
    wait: bool = False, ctx: Optional[Context] = None
) -> dict[str, Any]:
    """Commit all uploaded ephemeral inputs into the resident fit."""
    return await _launch("spiral.inputs_commit", {}, wait, ctx)
