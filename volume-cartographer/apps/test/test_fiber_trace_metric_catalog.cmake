if(NOT DEFINED CLI OR NOT DEFINED TEST_ROOT)
    message(FATAL_ERROR "CLI and TEST_ROOT are required")
endif()

file(REMOVE_RECURSE "${TEST_ROOT}")
file(MAKE_DIRECTORY "${TEST_ROOT}")

set(_host "vesuvius-challenge-open-data.s3.us-east-1.amazonaws.com")
set(_fiber_rel "PHerc1299/representations/predictions/fibers/run/fiber.lasagna.json")
set(_normal_rel "PHerc1299/representations/predictions/normals/run/normal.lasagna.json")
set(_fiber_url "https://${_host}/${_fiber_rel}")
set(_normal_url "https://${_host}/${_normal_rel}")

set(_cache "${TEST_ROOT}/cache")
set(_fiber_cache "${_cache}/remote_sources/https/${_host}/${_fiber_rel}")
set(_normal_cache "${_cache}/remote_sources/https/${_host}/${_normal_rel}")
get_filename_component(_fiber_parent "${_fiber_cache}" DIRECTORY)
get_filename_component(_normal_parent "${_normal_cache}" DIRECTORY)
file(MAKE_DIRECTORY "${_fiber_parent}" "${_normal_parent}")

# Published manifests intentionally omit embedded vc_open_data_* fields. The
# CLI must obtain those identities from the cached catalog. The normal's
# non-dyadic source_to_base then provides a deterministic pre-Zarr failure,
# proving catalog provenance was accepted without making a network request.
file(WRITE "${_fiber_cache}" [=[{
  "version":2,"source_to_base":1.0,
  "groups":{"prediction":{"zarr":"unused-prediction.zarr","scaledown":2,
    "channels":["presence","nx","ny"]}}
}]=])
file(WRITE "${_normal_cache}" [=[{
  "version":2,"source_to_base":3.0,
  "groups":{"normal":{"zarr":"unused-normal.zarr","scaledown":2,
    "channels":["grad_mag","nx","ny"]}}
}]=])
file(SIZE "${_fiber_cache}" _fiber_size)
file(SIZE "${_normal_cache}" _normal_size)
file(WRITE "${_fiber_cache}.vc-remote-file.json"
    "{\"version\":3,\"source\":\"${_fiber_url}\",\"size\":${_fiber_size},\"accounting\":\"unmanaged\"}")
file(WRITE "${_normal_cache}.vc-remote-file.json"
    "{\"version\":3,\"source\":\"${_normal_url}\",\"size\":${_normal_size},\"accounting\":\"unmanaged\"}")

set(_catalog "${TEST_ROOT}/metadata.json")
file(WRITE "${_catalog}" [=[{
  "metadata":{"samples":{"PHerc1299":{"volumes":{"20260309130042":{
    "suffix":"PHerc1299-20260309130042-volume.zarr",
    "properties":{"pixel_size_um":7.91,"shape":[8,8,8]},
    "data":[
      {"type":"zarr","origins":[{"path":"PHerc1299/volumes/PHerc1299-20260309130042-volume.zarr","access_roots":[{
        "type":"https","url":"https://vesuvius-challenge-open-data.s3.us-east-1.amazonaws.com/","usage":"public-read"
      }]}]},
      {"type":"lasagna","parameters":{"level":1},"origins":[{"path":"PHerc1299/representations/predictions/fibers/run/","access_roots":[{
        "type":"https","url":"https://vesuvius-challenge-open-data.s3.us-east-1.amazonaws.com/","usage":"public-read"
      }]}]},
      {"type":"lasagna","parameters":{"level":2},"origins":[{"path":"PHerc1299/representations/predictions/normals/run/","access_roots":[{
        "type":"https","url":"https://vesuvius-challenge-open-data.s3.us-east-1.amazonaws.com/","usage":"public-read"
      }]}]}
    ]
  }}}}}
}]=])

set(_fiber_json "${TEST_ROOT}/fiber.json")
file(WRITE "${_fiber_json}" [=[{
  "type":"vc3d_fiber","version":1,
  "line_points":[[0,0,0],[1,0,0],[2,0,0]],
  "control_points":[[0,0,0],[2,0,0]]
}]=])

set(_fiber_json_rel "PHerc1299/representations/predictions/fibers/run/fiber.json")
set(_fiber_json_url "https://${_host}/${_fiber_json_rel}")
set(_fiber_json_cache "${_cache}/remote_sources/https/${_host}/${_fiber_json_rel}")
get_filename_component(_fiber_json_parent "${_fiber_json_cache}" DIRECTORY)
file(MAKE_DIRECTORY "${_fiber_json_parent}")
file(WRITE "${_fiber_json_cache}" [=[{
  "type":"vc3d_fiber","version":1,
  "vc_open_data_coordinate_space":"PHerc1299/20260309130042@L0",
  "vc_open_data_source_path":"s3://vesuvius-challenge-open-data/PHerc1299/volumes/PHerc1299-20260309130042-volume.zarr",
  "vc_open_data_source_coordinate_level":0,
  "vc_open_data_source_coordinate_scale_factor":1,
  "vc_open_data_source_original_resolution":7.91,
  "line_points":[[0,0,0],[1,0,0],[2,0,0]],
  "control_points":[[0,0,0],[2,0,0]]
}]=])
file(SIZE "${_fiber_json_cache}" _fiber_json_size)
file(WRITE "${_fiber_json_cache}.vc-remote-file.json"
    "{\"version\":3,\"source\":\"${_fiber_json_url}\",\"size\":${_fiber_json_size},\"accounting\":\"unmanaged\"}")

execute_process(
    COMMAND "${CLI}" "${_fiber_url}" "${_fiber_json_url}"
        --normal-manifest "${_normal_url}"
        --remote-cache-dir "${_cache}"
        --open-data-catalog "${_catalog}"
        --quiet
    RESULT_VARIABLE _result
    OUTPUT_VARIABLE _stdout
    ERROR_VARIABLE _stderr
    TIMEOUT 15)

if(_result EQUAL 0)
    message(FATAL_ERROR "expected deterministic transform validation failure")
endif()
if(NOT _stderr MATCHES "normal manifest source_to_base is not a verified dyadic transform")
    message(FATAL_ERROR "CLI did not resolve cached catalog provenance: ${_stderr}")
endif()
if(_stderr MATCHES "unambiguous Open Data coordinate provenance")
    message(FATAL_ERROR "CLI incorrectly required absent embedded provenance: ${_stderr}")
endif()

# Embedded provenance remains a portable fallback when no cached catalog is
# available. Re-publish the two cached manifests with complete identities and
# repeat without --open-data-catalog.
file(WRITE "${_fiber_cache}" [=[{
  "version":2,"source_to_base":1.0,
  "vc_open_data_coordinate_space":"PHerc1299/20260309130042@L1",
  "vc_open_data_source_path":"s3://vesuvius-challenge-open-data/PHerc1299/volumes/PHerc1299-20260309130042-volume.zarr",
  "vc_open_data_source_coordinate_level":1,
  "vc_open_data_source_coordinate_scale_factor":2,
  "vc_open_data_source_original_resolution":7.91,
  "groups":{"prediction":{"zarr":"unused-prediction.zarr","scaledown":2,
    "channels":["presence","nx","ny"]}}
}]=])
file(WRITE "${_normal_cache}" [=[{
  "version":2,"source_to_base":3.0,
  "vc_open_data_coordinate_space":"PHerc1299/20260309130042@L2",
  "vc_open_data_source_path":"s3://vesuvius-challenge-open-data/PHerc1299/volumes/PHerc1299-20260309130042-volume.zarr",
  "vc_open_data_source_coordinate_level":2,
  "vc_open_data_source_coordinate_scale_factor":4,
  "vc_open_data_source_original_resolution":7.91,
  "groups":{"normal":{"zarr":"unused-normal.zarr","scaledown":2,
    "channels":["grad_mag","nx","ny"]}}
}]=])
file(SIZE "${_fiber_cache}" _fiber_size)
file(SIZE "${_normal_cache}" _normal_size)
file(WRITE "${_fiber_cache}.vc-remote-file.json"
    "{\"version\":3,\"source\":\"${_fiber_url}\",\"size\":${_fiber_size},\"accounting\":\"unmanaged\"}")
file(WRITE "${_normal_cache}.vc-remote-file.json"
    "{\"version\":3,\"source\":\"${_normal_url}\",\"size\":${_normal_size},\"accounting\":\"unmanaged\"}")

execute_process(
    COMMAND "${CLI}" "${_fiber_url}" "${_fiber_json}"
        --normal-manifest "${_normal_url}"
        --remote-cache-dir "${_cache}"
        --quiet
    RESULT_VARIABLE _embedded_result
    OUTPUT_VARIABLE _embedded_stdout
    ERROR_VARIABLE _embedded_stderr
    TIMEOUT 15)
if(_embedded_result EQUAL 0 OR
   NOT _embedded_stderr MATCHES "normal manifest source_to_base is not a verified dyadic transform")
    message(FATAL_ERROR "CLI did not accept embedded remote provenance without a catalog: ${_embedded_stderr}")
endif()

# A readable but scoped/stale catalog which has no matching artifact must not
# override complete embedded provenance. Ambiguous (multiple) matches remain a
# hard error in the CLI before the core opens any Zarr arrays.
set(_unrelated_catalog "${TEST_ROOT}/unrelated-metadata.json")
file(WRITE "${_unrelated_catalog}" [=[{
  "metadata":{"samples":{"PHerc0332":{"volumes":{"unrelated":{
    "suffix":"PHerc0332-unrelated-volume.zarr",
    "properties":{"pixel_size_um":7.91,"shape":[8,8,8]},
    "data":[
      {"type":"zarr","origins":[{"path":"PHerc0332/volumes/PHerc0332-unrelated-volume.zarr","access_roots":[{
        "type":"https","url":"https://vesuvius-challenge-open-data.s3.us-east-1.amazonaws.com/","usage":"public-read"
      }]}]},
      {"type":"lasagna","parameters":{"level":1},"origins":[{"path":"PHerc0332/representations/predictions/fibers/unrelated/","access_roots":[{
        "type":"https","url":"https://vesuvius-challenge-open-data.s3.us-east-1.amazonaws.com/","usage":"public-read"
      }]}]}
    ]
  }}}}}
}]=])

execute_process(
    COMMAND "${CLI}" "${_fiber_url}" "${_fiber_json}"
        --normal-manifest "${_normal_url}"
        --remote-cache-dir "${_cache}"
        --open-data-catalog "${_unrelated_catalog}"
        --quiet
    RESULT_VARIABLE _unrelated_result
    OUTPUT_VARIABLE _unrelated_stdout
    ERROR_VARIABLE _unrelated_stderr
    TIMEOUT 15)
if(_unrelated_result EQUAL 0 OR
   NOT _unrelated_stderr MATCHES "normal manifest source_to_base is not a verified dyadic transform")
    message(FATAL_ERROR
        "CLI let an unrelated cached catalog override embedded provenance: ${_unrelated_stderr}")
endif()
