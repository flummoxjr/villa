#!/usr/bin/env python3
"""End-to-end Spiral controller smoke through the real VC3D bridge.

The fixture is an authenticated HTTP API-v28 service.  It deliberately keeps
the numerical fitter out of this transport test while exercising real Qt HTTP,
controller operation/event state, bridge RPCs, and a Spiral-workspace capture.
"""
from __future__ import annotations

import argparse
import hashlib
import io
import json
import os
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlsplit

import numpy as np
from PIL import Image

from bridge_client import BridgeClient
from smoke_offscreen import create_test_project, unique_name
from vc3d_process import VC3DProcess


class Fixture:
    def __init__(self) -> None:
        self.lock = threading.RLock()
        self.token = "spiral-smoke-initial-secret"
        self.state = "Idle"
        self.generation = 1
        self.iteration = 0
        self.target = 0
        self.sequence = 0
        self.events: list[dict] = []
        self.last_run_request: dict = {}
        self.last_rebuild_request: dict = {}
        self.checkpoints = ["/fixture/checkpoint.ckpt"]
        self.artifacts: dict[str, tuple[str, dict[str, bytes]]] = {}
        self.preview_id = ""

    def event(self, text: str, kind: str = "status") -> None:
        self.sequence += 1
        self.events.append({
            "sequence": self.sequence,
            "timestamp": "2026-08-12T00:00:00.000Z",
            "kind": kind,
            "severity": "info",
            "text": text,
            "payload": {"iteration": self.iteration},
        })

    def status(self) -> dict:
        return {
            "api_version": 28,
            "state": self.state,
            "generation": self.generation,
            "session_generation": 1,
            "session_revision": 1,
            "session_id": "fixture-session",
            "iteration": self.iteration,
            "target_iteration": self.target,
            "applied_config": {},
            "session_request": {
                "paths": {},
                "run": {"z_begin": 0, "z_end": 10, "config": {}},
                "preview": {},
            },
            "preview_artifact": (
                {"id": self.preview_id} if self.preview_id else {}
            ),
            "preview_exporting": False,
            "preview_publish_error": "",
        }

    def publish(self, artifact_id: str, name: str,
                files: dict[str, bytes]) -> dict:
        self.artifacts[artifact_id] = (name, files)
        return {"id": artifact_id}

    def publish_preview(self, artifact_id: str) -> dict:
        surface_id = "preview"
        bounds = [{"row_begin": 0, "row_end": 2,
                   "column_begin": 0, "column_end": 2, "winding": 10}]
        common = {
            "winding_id_map": "winding-id-map.tif",
            "winding_bounds": bounds,
            "component_winding_ids": [10],
            "grid_shape": [2, 2],
            "output_step_vx": 20.0,
        }
        meta = {
            "scale": [0.05, 0.05], "bbox": [[0, 0, 0], [20, 20, 20]],
            "area_vx2": 400, "area_cm2": 0.0, "format": "tifxyz",
            "type": "seg", "uuid": surface_id, **common,
        }
        manifest = {
            "schema_version": 3, "kind": "spiral_combined_preview",
            "surface_path": "/fixture/output/preview", "surface_id": surface_id,
            "winding_ids": [10], "loss_maps": [], **{
                key: value for key, value in common.items()
                if key != "component_winding_ids"
            },
        }

        def tif(array: np.ndarray) -> bytes:
            stream = io.BytesIO()
            Image.fromarray(array).save(stream, format="TIFF")
            return stream.getvalue()

        z = np.array([[0, 0], [20, 20]], dtype=np.float32)
        y = np.array([[0, 20], [0, 20]], dtype=np.float32)
        x = np.zeros((2, 2), dtype=np.float32)
        files = {
            "manifest.json": json.dumps(manifest).encode(),
            f"{surface_id}/meta.json": json.dumps(meta).encode(),
            f"{surface_id}/x.tif": tif(x),
            f"{surface_id}/y.tif": tif(y),
            f"{surface_id}/z.tif": tif(z),
            "winding-id-map.tif": tif(np.full((2, 2), 10, dtype=np.int32)),
        }
        return self.publish(artifact_id, "manifest.json", files)


def make_handler(fixture: Fixture):
    class Handler(BaseHTTPRequestHandler):
        server_version = "SpiralFixture/28"

        def log_message(self, *_args) -> None:
            return

        def body(self) -> dict:
            size = int(self.headers.get("Content-Length", "0"))
            return json.loads(self.rfile.read(size) or b"{}")

        def send_json(self, value: dict, status: int = 200) -> None:
            data = json.dumps(value, separators=(",", ":")).encode()
            self.send_response(status)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

        def authorized(self) -> bool:
            if self.headers.get("Authorization") == f"Bearer {fixture.token}":
                return True
            self.send_json({"error": "unauthorized"}, 401)
            return False

        def do_GET(self) -> None:  # noqa: N802
            if not self.authorized():
                return
            parsed = urlsplit(self.path)
            with fixture.lock:
                if parsed.path == "/health":
                    if not fixture.events:
                        # Deliberately hostile diagnostic: the client must
                        # redact a credential even when a service echoes it in
                        # an otherwise ordinary structured event.
                        fixture.event(f"credential={fixture.token}", "log")
                    self.send_json({"api_version": 28, "service_name": "fixture",
                                    "session_name": "smoke"})
                elif parsed.path == "/configuration":
                    self.send_json({"api_version": 28, "defaults": {}, "groups": []})
                elif parsed.path == "/dataset":
                    self.send_json({
                        "api_version": 28,
                        "root": "/fixture/dataset",
                        "resolved": {"output_directory": "/fixture/output",
                                     "cache_directory": "/fixture/cache"},
                        "session_checkpoints": fixture.checkpoints,
                        "detected_checkpoints": [],
                    })
                elif parsed.path == "/session/status":
                    self.send_json(fixture.status())
                elif parsed.path == "/events":
                    cursor = int(parse_qs(parsed.query).get("cursor", ["0"])[0])
                    values = [event for event in fixture.events
                              if event["sequence"] > cursor]
                    self.send_json({"events": values,
                                    "next_cursor": fixture.sequence,
                                    "latest_cursor": fixture.sequence,
                                    "dropped": 0, "cursor_reset": False})
                elif parsed.path.startswith("/artifacts/"):
                    parts = parsed.path.split("/")
                    artifact_id = parts[2]
                    item = fixture.artifacts.get(artifact_id)
                    if not item:
                        self.send_json({"error": "not found"}, 404)
                        return
                    name, files = item
                    if parts[-1] == "manifest":
                        self.send_json({
                            "schema_version": 1,
                            "kind": ("spiral-preview" if artifact_id.startswith("preview")
                                     else "spiral-checkpoint"),
                            "entry_point": name,
                            "files": [
                                {"name": path, "size": len(data),
                                 "sha256": hashlib.sha256(data).hexdigest()}
                                for path, data in sorted(files.items())
                            ],
                        })
                    else:
                        relative = parsed.path.split("/files/", 1)[1]
                        data = files.get(relative)
                        if data is None:
                            self.send_json({"error": "not found"}, 404)
                            return
                        self.send_response(200)
                        self.send_header("Content-Length", str(len(data)))
                        self.end_headers()
                        self.wfile.write(data)
                else:
                    self.send_json({"error": "not found"}, 404)

        def do_POST(self) -> None:  # noqa: N802
            if not self.authorized():
                return
            request = self.body()
            with fixture.lock:
                if self.path == "/session/run":
                    fixture.last_run_request = request
                    fixture.state = "Running"
                    fixture.target = fixture.iteration + request["iterations"]
                    fixture.generation += 1
                    fixture.event("run accepted", "run")
                    response = fixture.status()
                    if request["iterations"] <= 3:
                        def finish() -> None:
                            time.sleep(1.0)
                            with fixture.lock:
                                fixture.iteration = fixture.target
                                fixture.state = "Idle"
                                fixture.generation += 1
                                fixture.event("run completed", "run")
                        threading.Thread(target=finish, daemon=True).start()
                    self.send_json(response)
                elif self.path == "/session/stop":
                    fixture.state = "Idle"
                    fixture.generation += 1
                    fixture.event("stop after iteration", "run")
                    self.send_json(fixture.status())
                elif self.path == "/session/rebuild":
                    fixture.last_rebuild_request = request
                    fixture.generation += 1
                    fixture.event("rebuild complete", "configuration")
                    self.send_json(fixture.status())
                elif self.path == "/session/export-preview":
                    fixture.preview_id = f"preview-{fixture.generation + 1}"
                    fixture.publish_preview(fixture.preview_id)
                    fixture.generation += 1
                    fixture.event("preview published", "artifact")
                    self.send_json(fixture.status())
                elif self.path == "/session/save-checkpoint":
                    fixture.generation += 1
                    fixture.event("checkpoint saved", "checkpoint")
                    response = fixture.status()
                    response["checkpoint_path"] = fixture.checkpoints[0]
                    self.send_json(response)
                elif self.path == "/session/load-checkpoint":
                    fixture.generation += 1
                    fixture.event("checkpoint loaded", "checkpoint")
                    response = fixture.status()
                    response.update({"checkpoint_path": fixture.checkpoints[0],
                                     "restored_iteration": fixture.iteration})
                    self.send_json(response)
                elif self.path == "/session/download-checkpoint":
                    ref = fixture.publish("checkpoint-1", "checkpoint.ckpt",
                                          {"checkpoint.ckpt":
                                           b"PK\x03\x04fixture-checkpoint"})
                    self.send_json({"checkpoint_artifact": ref,
                                    "session_id": "fixture-session"})
                elif self.path == "/session/inputs":
                    self.send_json({"upload_id": "upload-1"})
                elif self.path.endswith("/finalize"):
                    self.send_json({"input": {"path": "/fixture/input.json"}})
                elif self.path == "/session/commit-inputs":
                    response = fixture.status()
                    response["committed"] = ["fiber-1"]
                    self.send_json(response)
                else:
                    self.send_json({"error": "not found"}, 404)

        def do_PUT(self) -> None:  # noqa: N802
            if not self.authorized():
                return
            size = int(self.headers.get("Content-Length", "0"))
            self.rfile.read(size)
            self.send_json({})

        def do_DELETE(self) -> None:  # noqa: N802
            if not self.authorized():
                return
            self.send_json({"removed": True})

    return Handler


def wait_operation(client: BridgeClient, operation_id: str,
                   timeout: float = 20.0) -> dict:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        result, _ = client.call("spiral.operation_status",
                                {"operationId": operation_id})
        if result.get("state") != "running":
            return result
        time.sleep(0.05)
    raise TimeoutError(operation_id)


def launch_operation(client: BridgeClient, method: str, params: dict | None = None,
                     expected: str = "succeeded") -> dict:
    launched, _ = client.call(method, params or {})
    finished = wait_operation(client, launched["operationId"])
    if finished.get("state") != expected:
        raise AssertionError(f"{method}: {finished}")
    return finished


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--vc3d", required=True)
    parser.add_argument("--screenshot", required=True)
    args = parser.parse_args()
    fixture = Fixture()
    server = ThreadingHTTPServer(("127.0.0.1", 0), make_handler(fixture))
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    proc = None
    client = None
    try:
        with tempfile.TemporaryDirectory(prefix="vc3d-spiral-smoke-") as temporary:
            root = Path(temporary)
            project = create_test_project(root)
            credential = root / "spiral.key"
            credential.write_text(fixture.token + "\n")
            fiber = root / "fiber.json"
            fiber.write_text("{}")
            name = unique_name("spiral")
            proc = VC3DProcess(
                args.vc3d,
                ["--agent-bridge", "--agent-bridge-name", name,
                 "--volpkg", str(project)],
                env_overrides={"QT_QPA_PLATFORM": "offscreen",
                               "XDG_CONFIG_HOME": str(root / "config")},
            )
            client = BridgeClient(proc.wait_for_handshake())
            connect = launch_operation(client, "spiral.connect", {
                "mode": "direct",
                "endpoint": f"http://127.0.0.1:{server.server_port}",
                "credentialSource": "file",
                "credentialRef": str(credential),
            })
            status, _ = client.call("spiral.status", {})
            assert status["ready"] and status["apiVersion"] == 28
            assert (client.call("spiral.configuration", {})[0]["available"]
                    and client.call("spiral.dataset", {})[0]["available"])

            future = {"future_run_field": {"nested": [1, True, "kept"]}}
            launch_operation(client, "spiral.run", {
                "iterations": 3,
                "influenceConfig": {"future_influence": 7},
                "runConfig": future,
                "inputs": {"future_input": {"enabled": True}},
            })
            assert fixture.last_run_request["configuration"]["future_run_field"] == future["future_run_field"]
            assert fixture.last_run_request["influence"]["future_influence"] == 7
            assert fixture.last_run_request["inputs"]["future_input"]["enabled"]

            long_run, _ = client.call("spiral.run", {
                "iterations": 100, "influenceConfig": {},
                "runConfig": {}, "inputs": {},
            })
            deadline = time.monotonic() + 10
            while time.monotonic() < deadline:
                observed, _ = client.call(
                    "spiral.operation_status",
                    {"operationId": long_run["operationId"]})
                if observed.get("progress", {}).get("serviceState") == "Running":
                    break
                time.sleep(0.05)
            else:
                raise TimeoutError("long Spiral run was never observed running")
            launch_operation(client, "spiral.stop")
            assert wait_operation(client, long_run["operationId"])["state"] == "succeeded"

            opaque = {"run": {"z_begin": 0, "z_end": 10,
                                "future_rebuild_field": ["unchanged", 3]}}
            launch_operation(client, "spiral.rebuild",
                             {"confirm": True, "request": opaque})
            assert fixture.last_rebuild_request["run"]["future_rebuild_field"] == ["unchanged", 3]
            launch_operation(client, "spiral.preview_export")
            launch_operation(client, "spiral.checkpoint_save", {"name": "smoke"})
            checkpoint = root / "downloaded.ckpt"
            launch_operation(client, "spiral.checkpoint_download",
                             {"localPath": str(checkpoint)})
            assert checkpoint.read_bytes() == b"PK\x03\x04fixture-checkpoint"
            launch_operation(client, "spiral.checkpoint_load",
                             {"hostPath": fixture.checkpoints[0],
                              "allowRebuild": False})
            launch_operation(client, "spiral.input_upload",
                             {"kind": "fiber", "localPath": str(fiber),
                              "inputId": "fiber-1"})
            launch_operation(client, "spiral.input_remove",
                             {"kind": "fiber", "inputId": "fiber-1"})
            launch_operation(client, "spiral.inputs_commit")

            events, _ = client.call("spiral.events", {"cursor": 0, "limit": 200})
            assert events["events"] and events["latestCursor"] >= events["nextCursor"]
            assert any(item.get("serviceSequence") for item in events["events"])
            assert any("<redacted>" in item.get("text", "")
                       for item in events["events"])

            new_secret = "spiral-smoke-rotated-secret"
            credential.write_text(new_secret + "\n")
            with fixture.lock:
                fixture.token = new_secret
            launch_operation(client, "spiral.reconnect")
            reconnected, _ = client.call("spiral.status", {})
            assert reconnected["ready"] and reconnected["connectionEpoch"] > status["connectionEpoch"]

            client.call("workspace.switch", {"name": "spiral"})
            screenshot = str(Path(args.screenshot).resolve())
            captured, _ = client.call("screenshot.capture", {
                "target": "window", "filePath": screenshot,
                "waitForRender": False, "maxDim": 1600,
            })
            assert captured["width"] >= 8 and captured["height"] >= 8
            assert Path(screenshot).is_file()
            exposed = json.dumps({"connect": connect, "status": status,
                                  "events": events}) + "\n".join(proc.tail_log(500))
            assert "spiral-smoke-initial-secret" not in exposed
            assert new_secret not in exposed
            print(json.dumps({"ok": True, "methods": 20,
                              "eventCount": len(events["events"]),
                              "connectionEpoch": reconnected["connectionEpoch"],
                              "screenshot": screenshot}, sort_keys=True))
        return 0
    finally:
        if client:
            client.close()
        if proc:
            proc.terminate()
        server.shutdown()
        server.server_close()
        thread.join(5)


if __name__ == "__main__":
    raise SystemExit(main())
