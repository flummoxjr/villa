import queue
import threading
import json
from pathlib import Path

import pytest

from lasagna.scripts import download_omezarr as dl


@pytest.mark.parametrize("payload", ("", "{", "{}", "null", "[1]", '["ok", 2]'))
def test_load_noremote_ignores_malformed_or_schema_invalid_cache(tmp_path, capsys, payload):
    cache = tmp_path / ".dl_cache" / "2.noremote.json"
    cache.parent.mkdir()
    cache.write_text(payload, encoding="utf-8")

    assert dl._load_noremote(str(tmp_path), [2]) == {2: set()}
    warning = capsys.readouterr().err
    assert "ignoring invalid noremote cache for level 2" in warning
    assert str(cache) in warning


def test_load_noremote_ignores_unreadable_cache(tmp_path, monkeypatch, capsys):
    cache = tmp_path / ".dl_cache" / "1.noremote.json"
    cache.parent.mkdir()
    cache.write_text('[]\n', encoding="utf-8")
    real_open = open

    def fail_cache_open(path, *args, **kwargs):
        if Path(path) == cache:
            raise OSError("injected read failure")
        return real_open(path, *args, **kwargs)

    monkeypatch.setattr("builtins.open", fail_cache_open)
    assert dl._load_noremote(str(tmp_path), [1]) == {1: set()}
    assert "injected read failure" in capsys.readouterr().err


def test_noremote_cache_valid_load_and_atomic_empty_save(tmp_path):
    cache = tmp_path / ".dl_cache" / "0.noremote.json"
    cache.parent.mkdir()
    cache.write_text('["0.0.1", "0.0.2"]\n', encoding="utf-8")
    assert dl._load_noremote(str(tmp_path), [0]) == {0: {"0.0.1", "0.0.2"}}

    dl._save_noremote(str(tmp_path), {0: set()})
    saved = json.loads(cache.read_text(encoding="utf-8"))
    assert saved == {"schemaVersion": 2, "entries": {}}
    assert list(cache.parent.glob("0.noremote.json.tmp.*")) == []


def test_stale_legacy_noremote_cache_is_advisory_and_revalidated(
    tmp_path, monkeypatch, capsys,
):
    cache = tmp_path / ".dl_cache" / "0.noremote.json"
    cache.parent.mkdir()
    cache.write_text('["0.0.1"]\n', encoding="utf-8")
    dl.os.utime(cache, (100.0, 100.0))
    monkeypatch.setattr(dl.time, "time", lambda: 100.0 + dl._NOREMOTE_MAX_AGE_SECONDS + 1)
    assert dl._load_noremote(str(tmp_path), [0]) == {0: set()}
    assert "expired advisory noremote entries" in capsys.readouterr().err


def test_noremote_replay_does_not_renew_observation_time(tmp_path, monkeypatch, capsys):
    cache = tmp_path / ".dl_cache" / "0.noremote.json"
    monkeypatch.setattr(dl.time, "time", lambda: 100.0)
    dl._save_noremote(str(tmp_path), {0: {"0.0.1"}})
    assert json.loads(cache.read_text(encoding="utf-8"))["entries"] == {"0.0.1": 100.0}

    monkeypatch.setattr(dl.time, "time", lambda: 200.0)
    assert dl._load_noremote(str(tmp_path), [0]) == {0: {"0.0.1"}}
    dl._save_noremote(str(tmp_path), {0: {"0.0.1"}})
    assert json.loads(cache.read_text(encoding="utf-8"))["entries"] == {"0.0.1": 100.0}

    monkeypatch.setattr(
        dl.time, "time", lambda: 100.0 + dl._NOREMOTE_MAX_AGE_SECONDS + 1,
    )
    assert dl._load_noremote(str(tmp_path), [0]) == {0: set()}
    assert "expired advisory noremote entries" in capsys.readouterr().err
    # If the ensuing GET re-observes the same 404, saving that active set must
    # start a new advisory lifetime rather than retaining the expired one.
    observed_again = 100.0 + dl._NOREMOTE_MAX_AGE_SECONDS + 1
    dl._save_noremote(str(tmp_path), {0: {"0.0.1"}})
    assert json.loads(cache.read_text(encoding="utf-8"))["entries"] == {
        "0.0.1": observed_again,
    }
    assert dl._load_noremote(str(tmp_path), [0]) == {0: {"0.0.1"}}


def test_noremote_atomic_replace_failure_keeps_old_cache(tmp_path, monkeypatch, capsys):
    cache = tmp_path / ".dl_cache" / "0.noremote.json"
    cache.parent.mkdir()
    cache.write_text('["old"]\n', encoding="utf-8")

    def fail_replace(_source, _target):
        raise OSError("injected replace failure")

    monkeypatch.setattr(dl.os, "replace", fail_replace)
    dl._save_noremote(str(tmp_path), {0: {"new"}})
    assert json.loads(cache.read_text(encoding="utf-8")) == ["old"]
    assert list(cache.parent.glob("0.noremote.json.tmp.*")) == []
    assert "could not save advisory noremote cache" in capsys.readouterr().err


@pytest.mark.parametrize("failure_stage", ("open", "dump"))
def test_noremote_atomic_write_failure_keeps_old_cache(
    tmp_path, monkeypatch, capsys, failure_stage,
):
    cache = tmp_path / ".dl_cache" / "0.noremote.json"
    cache.parent.mkdir()
    cache.write_text('["old"]\n', encoding="utf-8")
    if failure_stage == "open":
        real_open = open

        def fail_temp_open(path, *args, **kwargs):
            if ".tmp." in str(path):
                raise OSError("injected temp open failure")
            return real_open(path, *args, **kwargs)

        monkeypatch.setattr("builtins.open", fail_temp_open)
    else:
        monkeypatch.setattr(
            dl.json, "dump",
            lambda *_args, **_kwargs: (_ for _ in ()).throw(ValueError("injected dump failure")),
        )

    dl._save_noremote(str(tmp_path), {0: {"new"}})
    assert json.loads(cache.read_text(encoding="utf-8")) == ["old"]
    assert list(cache.parent.glob("0.noremote.json.tmp.*")) == []
    assert "could not save advisory noremote cache" in capsys.readouterr().err


def test_download_rejects_non_positive_worker_count():
    with pytest.raises(ValueError, match="workers must be a positive integer"):
        dl.download("s3://bucket/volume.zarr", "volume.zarr", workers=0)


@pytest.mark.parametrize(
    "query",
    ("versionId=a%2Fb&order=1+2", "X-Amz-Signature=must-not-appear"),
)
def test_s3_query_is_rejected_without_entering_keys_or_errors(query):
    with pytest.raises(ValueError, match="unsupported") as raised:
        dl._parse_s3_uri(f"s3://bucket/path/volume.zarr?{query}")
    assert query not in str(raised.value)


def test_download_source_rejects_query_before_persisting_metadata(tmp_path):
    query = "versionId=must-not-be-ignored"
    with pytest.raises(ValueError, match="unsupported") as raised:
        dl.initialize_download_source(
            str(tmp_path), f"s3://bucket/volume.zarr?{query}", True,
        )
    assert query not in str(raised.value)
    assert not (tmp_path / ".zattrs").exists()


def test_regional_s3_reaches_metadata_inventory_and_download_workers(
    tmp_path, monkeypatch,
):
    region = "eu-west-2"
    root_attrs = {
        "multiscales": [{
            "datasets": [{
                "path": "0",
                "coordinateTransformations": [{"type": "scale", "scale": [1, 1, 1]}],
            }],
        }],
    }
    objects = {
        "vol.zarr/.zgroup": json.dumps({"zarr_format": 2}).encode(),
        "vol.zarr/.zattrs": json.dumps(root_attrs).encode(),
        "vol.zarr/0/.zarray": json.dumps({
            "shape": [1, 1, 1], "chunks": [1, 1, 1],
            "dimension_separator": ".",
        }).encode(),
        "vol.zarr/0/.zattrs": b"{}",
        "vol.zarr/0/0.0.0": b"chunk",
    }
    client_calls: list[tuple[str, bool, str | None]] = []

    class Body:
        def __init__(self, value):
            self.value = value

        def read(self):
            return self.value

    class Paginator:
        def paginate(self, *, Bucket, Prefix, Delimiter=None):
            assert Bucket == "regional-bucket"
            if Delimiter == "/":
                return [{"CommonPrefixes": [{"Prefix": "vol.zarr/0/"}]}]
            return [{
                "Contents": [
                    {"Key": key} for key in objects
                    if key.startswith(Prefix)
                ],
            }]

    class Client:
        def get_object(self, *, Bucket, Key):
            assert Bucket == "regional-bucket"
            return {"Body": Body(objects[Key])}

        def head_object(self, *, Bucket, Key):
            assert Bucket == "regional-bucket"
            assert Key in objects
            return {}

        def get_paginator(self, name):
            assert name == "list_objects_v2"
            return Paginator()

    client = Client()

    def get_client(anon, region=None):
        client_calls.append((threading.current_thread().name, anon, region))
        return client

    monkeypatch.setattr(dl, "_get_s3_client", get_client)
    destination = tmp_path / "regional.zarr"
    assert dl.download(
        "s3://regional-bucket/vol.zarr", str(destination),
        scales=[0], bbox_xyzxyz=(0, 0, 0, 1, 1, 1), workers=1,
        anon=False, region=region,
    ) == 0
    assert (destination / "0" / "0.0.0").read_bytes() == b"chunk"
    assert {value for _thread, _anon, value in client_calls} == {region}
    thread_names = {thread for thread, _anon, _region in client_calls}
    assert "MainThread" in thread_names
    assert any("_scanner" in name for name in thread_names)
    assert any("ThreadPoolExecutor" in name for name in thread_names)


def test_stats_snapshots_noremote_sets_by_value():
    stats = dl.Stats()
    stats.noremote_keys = {0: {"0.0.0"}}
    snapshot = stats.snapshot_noremote()
    stats.add_noremote(0, "0.0.1")
    assert snapshot == {0: {"0.0.0"}}


def test_structured_progress_exposes_inventory_fallback_and_rates():
    stats = dl.Stats()
    stats.inc(
        total_chunks=8, scanned=5, local=2, remote=3, downloaded=1,
        bytes_downloaded=4096, inventory_total=2, inventory_done=1,
        inventory_objects=7, inventory_failed=1,
    )
    stats.set_inventory_prefix("volume/0/4.")
    payload = dl._structured_progress(stats.snapshot())
    assert payload["phase"] == "inventory"
    assert payload["objectsTotal"] == 8
    assert payload["objectsCached"] == 2
    assert payload["objectsDownloaded"] == 1
    assert payload["bytesDownloaded"] == 4096
    assert payload["inventoryFallback"] is True
    assert payload["activePrefix"] == "volume/0/4."


def _drain_chunk_keys(q: queue.Queue) -> list[str]:
    keys: list[str] = []
    while not q.empty():
        item = q.get_nowait()
        keys.append(item[3])
    return keys


def test_scanner_remote_inventory_filters_missing_chunks(tmp_path, monkeypatch):
    local_root = tmp_path / "vol.zarr"
    local_level = local_root / "0"
    local_level.mkdir(parents=True)
    (local_level / "0.0.0").write_bytes(b"cached")

    levels_meta = {0: {"shape": (4, 4, 4), "chunks": (2, 2, 2), "dim_sep": "."}}
    local_keys = {0: dl._list_local_chunk_keys(str(local_level), ".")}
    stats = dl.Stats()
    q: queue.Queue = queue.Queue()
    listed_prefixes: list[str] = []

    def fake_iter(_bucket, prefix, _anon, _region=None):
        listed_prefixes.append(prefix)
        if prefix.endswith("/0."):
            yield "vol.zarr/0/0.0.1"
            assert q.qsize() == 1
            assert list(q.queue)[0][3] == "0.0.1"
            yield "vol.zarr/0/0.1.0"

    monkeypatch.setattr(dl, "_s3_iter_objects", fake_iter)

    dl._scanner(
        "bucket",
        "vol.zarr",
        str(local_root),
        levels_meta,
        None,
        {0: [1.0, 1.0, 1.0]},
        local_keys,
        True,
        True,
        "z",
        q,
        stats,
        threading.Event(),
    )

    snap = stats.snapshot()
    assert snap["total"] == 8
    assert snap["scanned"] == 8
    assert snap["local"] == 1
    assert snap["remote"] == 2
    assert snap["missing_remote"] == 5
    assert snap["inventory_total"] == 2
    assert snap["inventory_done"] == 2
    assert snap["inventory_objects"] == 2
    assert _drain_chunk_keys(q) == ["0.0.1", "0.1.0"]
    assert listed_prefixes == ["vol.zarr/0/0.", "vol.zarr/0/1."]


def test_scanner_skips_remote_inventory_when_all_chunks_accounted(tmp_path, monkeypatch):
    local_root = tmp_path / "vol.zarr"
    local_level = local_root / "0"
    local_level.mkdir(parents=True)
    (local_level / "0.0.0").write_bytes(b"cached")

    def fail_iter(*_args, **_kwargs):
        raise AssertionError("remote inventory should be skipped")

    monkeypatch.setattr(dl, "_s3_iter_objects", fail_iter)

    levels_meta = {0: {"shape": (2, 4, 4), "chunks": (2, 2, 2), "dim_sep": "."}}
    stats = dl.Stats()
    stats.noremote_keys = {0: {"0.0.1", "0.1.0", "0.1.1"}}
    q: queue.Queue = queue.Queue()

    dl._scanner(
        "bucket",
        "vol.zarr",
        str(local_root),
        levels_meta,
        None,
        {0: [1.0, 1.0, 1.0]},
        {0: dl._list_local_chunk_keys(str(local_level), ".")},
        True,
        True,
        "z",
        q,
        stats,
        threading.Event(),
    )

    snap = stats.snapshot()
    assert snap["inventory_total"] == 0
    assert snap["local"] == 1
    assert snap["missing_remote"] == 3
    assert q.empty()


def test_scanner_uses_cached_missing_only_without_remote_inventory(tmp_path):
    local_root = tmp_path / "vol.zarr"
    local_level = local_root / "0"
    local_level.mkdir(parents=True)

    levels_meta = {0: {"shape": (4, 4, 4), "chunks": (2, 2, 2), "dim_sep": "."}}
    stats = dl.Stats()
    stats.noremote_keys = {0: {"0.0.1"}}
    q: queue.Queue = queue.Queue()

    dl._scanner(
        "bucket",
        "vol.zarr",
        str(local_root),
        levels_meta,
        None,
        {0: [1.0, 1.0, 1.0]},
        {0: set()},
        True,
        False,
        "z",
        q,
        stats,
        threading.Event(),
    )

    snap = stats.snapshot()
    assert snap["remote"] == 7
    assert snap["missing_remote"] == 1
    assert "0.0.1" not in _drain_chunk_keys(q)


def test_scanner_failure_is_terminal_and_cannot_strand_queue_drain(
    tmp_path, monkeypatch, capsys,
):
    stats = dl.Stats()
    work: queue.Queue = queue.Queue()
    stop = threading.Event()
    monkeypatch.setattr(
        dl, "_scanner_impl",
        lambda *_args, **_kwargs: (_ for _ in ()).throw(
            RuntimeError("injected scanner failure")
        ),
    )
    scanner = threading.Thread(
        target=dl._scanner,
        args=(
            "bucket", "volume.zarr", str(tmp_path), {}, None, {}, {}, True,
            True, "z", work, stats, stop,
        ),
    )
    scanner.start()
    scanner.join(timeout=1.0)
    assert not scanner.is_alive()
    snapshot = stats.snapshot()
    assert snapshot["scan_done"] is True
    assert snapshot["failed"] == 1
    assert snapshot["inventory_failed"] == 1
    assert work.empty()
    assert "remote inventory scanner failed (RuntimeError)" in capsys.readouterr().err


def test_non_botocore_inventory_error_falls_back_to_get_discovery(
    tmp_path, monkeypatch,
):
    stats = dl.Stats()
    work: queue.Queue = queue.Queue()

    def fail_listing(*_args, **_kwargs):
        raise OSError("temporary resolver failure")
        yield  # pragma: no cover - keep this a generator

    monkeypatch.setattr(dl, "_s3_iter_objects", fail_listing)
    dl._scanner(
        "bucket", "volume.zarr", str(tmp_path),
        {0: {"shape": (1, 1, 1), "chunks": (1, 1, 1), "dim_sep": "."}},
        None, {0: [1.0, 1.0, 1.0]}, {0: set()}, True, True, "z",
        work, stats, threading.Event(),
    )
    snapshot = stats.snapshot()
    assert snapshot["scan_done"] is True
    assert snapshot["inventory_failed"] == 1
    assert snapshot["remote"] == 1
    assert _drain_chunk_keys(work) == ["0.0.0"]


def test_remaining_download_estimate_counts_queued_404s_as_resolved():
    remaining, estimated = dl._remaining_download_estimate(
        {
            "scan_done": True,
            "total": 10,
            "scanned": 10,
            "remote": 5,
            "downloaded": 2,
            "download_missing": 2,
            "failed": 0,
        }
    )

    assert remaining == 1
    assert estimated is False


def test_remote_chunk_listing_ignores_metadata_and_non_chunk_keys(monkeypatch):
    def fake_list(_bucket, _prefix, _anon, _region=None):
        return [
            "root/0/.zarray",
            "root/0/.zattrs",
            "root/0/0.0.0",
            "root/0/0.0.1.tmp",
            "root/0/1.2.3",
        ]

    monkeypatch.setattr(dl, "_s3_list_objects", fake_list)

    assert dl._list_remote_chunk_keys("bucket", "root/0", ".", True) == {
        "0.0.0",
        "1.2.3",
    }


def test_remote_chunk_listing_can_be_limited_to_expected_z_prefixes(monkeypatch):
    calls: list[str] = []

    def fake_list(_bucket, prefix, _anon, _region=None):
        calls.append(prefix)
        if prefix.endswith("/1."):
            return ["root/0/1.0.0", "root/0/1.9.9"]
        if prefix.endswith("/3."):
            return ["root/0/3.0.0"]
        return []

    monkeypatch.setattr(dl, "_s3_list_objects", fake_list)

    assert dl._list_remote_chunk_keys(
        "bucket",
        "root/0",
        ".",
        True,
        expected_indices=[(1, 0, 0), (3, 0, 0)],
    ) == {
        "1.0.0",
        "3.0.0",
    }
    assert calls == ["root/0/1.", "root/0/3."]
