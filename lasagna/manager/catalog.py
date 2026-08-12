from __future__ import annotations

from dataclasses import dataclass
from datetime import datetime, timezone
import gzip
import hashlib
import json
import os
from pathlib import Path
import re
import tempfile
import time
from typing import Any, Iterable
from urllib.error import HTTPError
from urllib.parse import unquote_plus, urlsplit, urlunsplit
from urllib.request import Request, urlopen

from .config import ManagerConfig


_SAFE_COMPONENT = re.compile(r"[A-Za-z0-9][A-Za-z0-9._-]*\Z")
_SENSITIVE_QUERY_NAMES = {
    "access_token", "api_key", "apikey", "authorization", "awsaccesskeyid",
    "client_secret", "credential", "password", "secret", "signature", "token",
    "x-amz-credential",
    "x-amz-security-token", "x-amz-signature",
}
_REMOTE_URL_IN_TEXT = re.compile(
    r"(?i)\b(?:https?|s3(?:\+[a-z0-9-]+)?)://[^\s<>\"']+"
)
_SENSITIVE_ASSIGNMENT = re.compile(
    r"(?i)\b(authorization|access[_-]?token|api[_-]?key|client[_-]?secret|"
    r"credential|password|secret|signature|token)\s*[:=]\s*"
    r"(?:bearer\s+)?[^,;\s]+"
)


def _sensitive_query_name(value: str) -> bool:
    normalized = unquote_plus(value).strip().lower()
    return normalized in _SENSITIVE_QUERY_NAMES or normalized.endswith(
        ("_api_key", "_credential", "_password", "_secret", "_signature", "_token")
    )


def sanitize_locator(locator: str, *, redact_all_query: bool = False) -> str:
    """Remove URL credentials while retaining non-secret selectors by default."""

    parsed = urlsplit(locator.split("#", 1)[0])
    if not parsed.scheme or not parsed.netloc:
        return locator.split("#", 1)[0]
    host = parsed.hostname
    if host is None:
        netloc = "<redacted>"
    else:
        host_text = f"[{host}]" if ":" in host and not host.startswith("[") else host
        try:
            port = parsed.port
        except ValueError:
            port = None
        netloc = host_text + (f":{port}" if port is not None else "")
    query = parsed.query
    if query and redact_all_query:
        query = "<redacted>"
    elif query:
        fields: list[str] = []
        for field in query.split("&"):
            name, separator, value = field.partition("=")
            if _sensitive_query_name(name):
                fields.append(name + "=<redacted>")
            else:
                fields.append(name + (separator + value if separator else ""))
        query = "&".join(fields)
    return urlunsplit((parsed.scheme, netloc, parsed.path, query, ""))


def sanitize_diagnostic_text(value: str, *, redact_all_query: bool = False) -> str:
    """Redact credential-bearing URLs embedded in an error or warning."""

    sanitized = _REMOTE_URL_IN_TEXT.sub(
        lambda match: sanitize_locator(
            match.group(0), redact_all_query=redact_all_query,
        ),
        value,
    )
    return _SENSITIVE_ASSIGNMENT.sub(
        lambda match: f"{match.group(1)}=<redacted>", sanitized,
    )


def sanitize_catalog_metadata(metadata: dict[str, Any]) -> dict[str, Any]:
    """Make current and legacy catalog cache metadata safe to expose."""

    result = dict(metadata)
    url = result.get("url")
    if isinstance(url, str):
        result["url"] = sanitize_locator(url, redact_all_query=True)
    error = result.get("last_refresh_error")
    if isinstance(error, str):
        result["last_refresh_error"] = sanitize_diagnostic_text(
            error, redact_all_query=True,
        )
    return result


def validate_catalog_component(value: str, field: str) -> str:
    """Require a portable, single filesystem path component."""
    if not _SAFE_COMPONENT.fullmatch(value) or value in {".", ".."}:
        raise ValueError(f"catalog {field} must be a safe single path component")
    return value


def validate_s3_locator(locator: str) -> None:
    """Reject secret-bearing S3 locators without reflecting their contents."""
    parsed = urlsplit(locator.split("#", 1)[0])
    regional = parsed.scheme.startswith("s3+") and bool(parsed.scheme[3:])
    if parsed.scheme != "s3" and not regional:
        raise ValueError("catalog S3 locator is invalid")
    if not parsed.netloc or "@" in parsed.netloc:
        raise ValueError("catalog S3 locator is invalid")
    for field in parsed.query.split("&") if parsed.query else ():
        name = field.partition("=")[0]
        if _sensitive_query_name(name):
            raise ValueError("catalog S3 locator contains credential-like query data")


def validate_downloadable_s3_prefix(locator: str) -> None:
    """Reject selectors the prefix downloader cannot faithfully honor."""
    validate_s3_locator(locator)
    if urlsplit(locator.split("#", 1)[0]).query:
        raise ValueError(
            "S3 query parameters are unsupported for OME-Zarr prefix access"
        )


@dataclass(frozen=True)
class CatalogCache:
    document: dict[str, Any]
    metadata: dict[str, Any]
    warning: str | None = None


@dataclass(frozen=True)
class VolumeRecord:
    sample_id: str
    volume_id: str
    long_id: str
    shape: tuple[int, ...]
    pixel_size_um: float | None
    data_format: str | None
    license: dict[str, Any] | None
    origins: tuple[dict[str, Any], ...]
    selected_origin: dict[str, Any] | None
    catalog_sha256: str
    catalog_fetched_at: str | None
    catalog_metadata: dict[str, Any]
    raw: dict[str, Any]

    @property
    def selector(self) -> str:
        return f"{self.sample_id}/{self.long_id}"

    @property
    def s3_url(self) -> str | None:
        if self.selected_origin is None:
            return None
        for root in self.selected_origin.get("access_roots") or ():
            if root.get("type") == "s3" and root.get("url"):
                root_url = str(root["url"]).split("#", 1)[0]
                validate_s3_locator(root_url)
                base, separator, query = root_url.partition("?")
                joined = base.rstrip("/") + "/" + self.selected_origin.get("path", "").lstrip("/")
                locator = joined + (separator + query if separator else "")
                validate_s3_locator(locator)
                return locator
        return None

    @property
    def source_locator(self) -> str | None:
        """Canonical, fragment-free source used for network requests."""
        value = self.s3_url
        if value is None:
            return None
        value = value.split("#", 1)[0]
        path, separator, query = value.partition("?")
        return path.rstrip("/") + (separator + query if separator else "")

    def portable_locator(self, source_level: int) -> str | None:
        if source_level < 0:
            raise ValueError("source level must be non-negative")
        source = self.source_locator
        if source is None:
            return None
        if source_level == 0:
            return source
        path, separator, query = source.partition("?")
        base = path + (separator + query if separator else "")
        return f"{base}#vc-base-scale={source_level}"

    def coordinate_identity(self, source_level: int) -> dict[str, Any]:
        if source_level < 0:
            raise ValueError("source level must be non-negative")
        factor = 1 << source_level
        return {
            "sampleId": self.sample_id,
            "volumeId": self.volume_id,
            "longId": self.long_id,
            "sourceLocator": self.source_locator,
            "sourceLevel": source_level,
            "portableLocator": self.portable_locator(source_level),
            "coordinateSpace": f"{self.sample_id}/{self.volume_id}@L{source_level}",
            "coordinateScaleFactor": factor,
            "originalVoxelSizeUm": self.pixel_size_um,
            "effectiveVoxelSizeUm": (
                None if self.pixel_size_um is None else self.pixel_size_um * factor
            ),
        }


def cache_paths(config: ManagerConfig) -> tuple[Path, Path]:
    root = config.resolved_path("cache_dir", required=True)
    assert root is not None
    return root / "catalog" / "metadata.json", root / "catalog" / "metadata.cache.json"


def _atomic_bytes(path: Path, data: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, temporary = tempfile.mkstemp(prefix=f".{path.name}.", dir=path.parent)
    try:
        with os.fdopen(fd, "wb") as handle:
            handle.write(data)
            handle.flush()
            os.fsync(handle.fileno())
        os.replace(temporary, path)
    finally:
        try:
            os.unlink(temporary)
        except FileNotFoundError:
            pass


def _read_cache(config: ManagerConfig) -> CatalogCache | None:
    document_path, metadata_path = cache_paths(config)
    if not document_path.is_file() or not metadata_path.is_file():
        return None
    try:
        raw = document_path.read_bytes()
        document = json.loads(raw)
        metadata = json.loads(metadata_path.read_text(encoding="utf-8"))
        if not isinstance(document, dict) or not isinstance(metadata, dict):
            return None
        if hashlib.sha256(raw).hexdigest() != metadata.get("sha256"):
            return None
        sanitized = sanitize_catalog_metadata(metadata)
        if sanitized != metadata:
            try:
                _atomic_bytes(
                    metadata_path,
                    (json.dumps(sanitized, indent=2, sort_keys=True) + "\n").encode(),
                )
            except OSError:
                pass
        metadata = sanitized
        return CatalogCache(document, metadata)
    except (OSError, ValueError, json.JSONDecodeError):
        return None


def _utc_now() -> str:
    return datetime.now(timezone.utc).isoformat().replace("+00:00", "Z")


def get_catalog(
    config: ManagerConfig,
    *,
    force_refresh: bool = False,
    allow_network: bool = True,
    now: float | None = None,
    timeout: float = 30.0,
) -> CatalogCache:
    cached = _read_cache(config)
    now = time.time() if now is None else now
    validated = float((cached.metadata if cached else {}).get("validated_unix", 0.0))
    stale = cached is None or now - validated >= config.catalog_max_age_seconds
    if not force_refresh and not stale:
        if cached is None:
            raise FileNotFoundError("catalog is not cached; run 'las_manager fetch'")
        return cached
    if not allow_network:
        if cached is None:
            raise FileNotFoundError("catalog is not cached; run 'las_manager fetch'")
        reason = (
            "catalog cache is stale and network refresh is disabled"
            if stale else
            "catalog refresh was requested but network refresh is disabled"
        )
        return CatalogCache(cached.document, cached.metadata, reason)
    headers = {"Accept-Encoding": "gzip", "User-Agent": "las_manager/0.1"}
    if cached:
        if cached.metadata.get("etag"):
            headers["If-None-Match"] = cached.metadata["etag"]
        if cached.metadata.get("last_modified"):
            headers["If-Modified-Since"] = cached.metadata["last_modified"]
    try:
        try:
            response = urlopen(Request(config.catalog_url, headers=headers), timeout=timeout)
        except HTTPError as error:
            if error.code != 304 or cached is None:
                raise
            metadata = dict(cached.metadata)
            metadata.update(validated_at=_utc_now(), validated_unix=now, last_refresh_error=None)
            _atomic_bytes(cache_paths(config)[1], (json.dumps(metadata, indent=2, sort_keys=True) + "\n").encode())
            return CatalogCache(cached.document, metadata)
        with response:
            raw = response.read()
            if response.headers.get("Content-Encoding", "").lower() == "gzip" or raw[:2] == b"\x1f\x8b":
                raw = gzip.decompress(raw)
            document = json.loads(raw)
            if not isinstance(document, dict) or not isinstance(document.get("samples"), dict):
                raise ValueError("catalog root must contain an object-valued 'samples' field")
            canonical = json.dumps(document, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
            metadata = {
                "schema_version": 1,
                "url": sanitize_locator(config.catalog_url, redact_all_query=True),
                "fetched_at": _utc_now(),
                "validated_at": _utc_now(),
                "validated_unix": now,
                "sha256": hashlib.sha256(canonical).hexdigest(),
                "etag": response.headers.get("ETag"),
                "last_modified": response.headers.get("Last-Modified"),
                "last_refresh_error": None,
            }
            document_path, metadata_path = cache_paths(config)
            _atomic_bytes(document_path, canonical)
            _atomic_bytes(metadata_path, (json.dumps(metadata, indent=2, sort_keys=True) + "\n").encode())
            return CatalogCache(document, metadata)
    except Exception as error:
        error_text = str(error).replace(
            config.catalog_url,
            sanitize_locator(config.catalog_url, redact_all_query=True),
        )
        error_text = sanitize_diagnostic_text(error_text, redact_all_query=True)
        if cached is None:
            raise RuntimeError(
                f"catalog refresh failed and no valid cache exists: {error_text}"
            ) from error
        warning = f"catalog refresh failed; using cached catalog: {error_text}"
        metadata = dict(cached.metadata)
        metadata["last_refresh_error"] = error_text
        try:
            _atomic_bytes(cache_paths(config)[1], (json.dumps(metadata, indent=2, sort_keys=True) + "\n").encode())
        except OSError:
            pass
        return CatalogCache(cached.document, metadata, warning)


def _iter_values(value: Any) -> Iterable[dict[str, Any]]:
    values = value.values() if isinstance(value, dict) else value if isinstance(value, list) else ()
    return (item for item in values if isinstance(item, dict))


def index_volumes(cache: CatalogCache) -> list[VolumeRecord]:
    records: list[VolumeRecord] = []
    for sample_key, sample_entry in sorted(cache.document.get("samples", {}).items()):
        if not isinstance(sample_entry, dict):
            continue
        sample_meta = sample_entry.get("sample") if isinstance(sample_entry.get("sample"), dict) else {}
        sample_id = validate_catalog_component(
            str(sample_meta.get("id") or sample_key), "sample ID",
        )
        for volume in _iter_values(sample_entry.get("volumes")):
            data_entries = list(_iter_values(volume.get("data")))
            ome_entries = [entry for entry in data_entries if entry.get("type") == "ome-zarr"]
            origins = tuple(
                origin
                for entry in ome_entries
                for origin in _iter_values(entry.get("origins"))
            )
            selected = next((origin for origin in origins if any(root.get("type") == "s3" for root in _iter_values(origin.get("access_roots")))), None)
            properties = volume.get("properties") if isinstance(volume.get("properties"), dict) else {}
            license_value = properties.get("license")
            shape_value = properties.get("shape")
            shape_values = shape_value if isinstance(shape_value, (list, tuple)) else ()
            record_sample_id = validate_catalog_component(
                str(volume.get("sample_id") or sample_id), "volume sample ID",
            )
            volume_id = validate_catalog_component(
                str(volume.get("id") or ""), "volume ID",
            )
            long_id = validate_catalog_component(
                str(volume.get("long_id") or volume.get("id") or ""),
                "volume long ID",
            )
            for origin in origins:
                for root in _iter_values(origin.get("access_roots")):
                    if root.get("type") == "s3" and root.get("url"):
                        validate_s3_locator(str(root["url"]))
            record = VolumeRecord(
                sample_id=record_sample_id,
                volume_id=volume_id,
                long_id=long_id,
                shape=tuple(int(v) for v in shape_values if isinstance(v, (int, float))),
                pixel_size_um=float(properties["pixel_size_um"]) if properties.get("pixel_size_um") is not None else None,
                data_format=str(properties["data_format"]) if properties.get("data_format") is not None else None,
                license=dict(license_value) if isinstance(license_value, dict) else None,
                origins=origins,
                selected_origin=selected,
                catalog_sha256=str(cache.metadata.get("sha256", "")),
                catalog_fetched_at=cache.metadata.get("fetched_at"),
                catalog_metadata=sanitize_catalog_metadata(cache.metadata),
                raw=volume,
            )
            # Validate the fully joined prefix too: a catalog origin path can
            # introduce a query even when the access-root URL itself is clean.
            _ = record.s3_url
            records.append(record)
    return sorted(records, key=lambda record: (record.sample_id, record.long_id))


def resolve_volume(records: list[VolumeRecord], selector: str) -> VolumeRecord:
    candidates: dict[str, list[VolumeRecord]] = {}
    for record in records:
        for value in (record.selector, record.long_id, record.volume_id):
            candidates.setdefault(value, []).append(record)
    exact = candidates.get(selector, [])
    if len(exact) == 1:
        return exact[0]
    if len(exact) > 1:
        raise ValueError(_ambiguity("volume", selector, exact))
    matches = {record.selector: record for key, values in candidates.items() if key.startswith(selector) for record in values}
    if len(matches) == 1:
        return next(iter(matches.values()))
    if not matches:
        raise ValueError(f"no volume matches {selector!r}")
    raise ValueError(_ambiguity("volume", selector, matches.values()))


def _ambiguity(kind: str, selector: str, records: Iterable[VolumeRecord]) -> str:
    choices = ", ".join(sorted({record.selector for record in records}))
    return f"ambiguous {kind} selector {selector!r}; matches: {choices}"
