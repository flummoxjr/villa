#!/usr/bin/env bash
# RunPod bootstrap for Vesuvius Track A training (Linux, CUDA pod).
# Usage on a fresh pod (e.g. runpod/pytorch template, 4090/A40/L40S):
#   curl -sL <raw-url-of-this-file> | bash -s -- v1_sheetcomp
# or paste the file and: bash bootstrap.sh v0_baseline
#
# Differences vs the Windows laptop: triton exists here, so torch.compile is
# ON (no --compile flags needed; the has_triton guard passes) — expect
# 1.3-2x faster steps than local eager mode.
set -euo pipefail
VARIANT="${1:-v0_baseline}"
WORK=/workspace
cd "$WORK"

echo "=== deps ==="
curl -LsSf https://astral.sh/uv/install.sh | sh
export PATH="$HOME/.local/bin:$PATH"

echo "=== code ==="
if [ ! -d villa ]; then
  git clone --depth 1 --branch trackA-experiments https://github.com/flummoxjr/villa.git
fi
uv python install 3.14
uv venv "$WORK/venv" --python 3.14
source "$WORK/venv/bin/activate"
uv pip install torch --index-url https://download.pytorch.org/whl/cu128
uv pip install -e villa/vesuvius accelerate pytorch-lightning pytorch-optimizer monai \
  huggingface-hub timm dynamic-network-architectures numba batchgenerators einops \
  fft-conv-pytorch fvcore scikit-image scipy connected-components-3d pandas \
  tensorstore tqdm typed-argument-parser wandb psutil nest-asyncio aiohttp blosc2 \
  dask dask-image lxml opencv-python-headless tifffile imagecodecs \
  -e villa/segmentation/models/arch/nnunet -e villa/segmentation/models/batchgeneratorsv2

echo "=== data (Dataset059, ~17GB) ==="
mkdir -p data/Dataset059/imagesTr data/Dataset059/labelsTr
BASE="https://dl.ash2txt.org/community-uploads/bruniss/nnunet_models/nnUNet_raw/Dataset059_s1_s4_s5_patches_frangiedt"
python - <<'PY'
import concurrent.futures as cf, pathlib, re, requests, time
BASE = "https://dl.ash2txt.org/community-uploads/bruniss/nnunet_models/nnUNet_raw/Dataset059_s1_s4_s5_patches_frangiedt"
def listing(sub):
    r = requests.get(f"{BASE}/{sub}/", timeout=60)
    return re.findall(r'href="([^"?/][^"/]*\.tif)"', r.text)
def get(sub, n):
    p = pathlib.Path(f"data/Dataset059/{sub}/{n}")
    if p.exists() and p.stat().st_size > 0: return
    for a in range(6):
        try:
            r = requests.get(f"{BASE}/{sub}/{n}", timeout=180)
            r.raise_for_status(); p.write_bytes(r.content); return
        except Exception: time.sleep(2**a)
for sub in ("imagesTr","labelsTr"):
    names = listing(sub)
    with cf.ThreadPoolExecutor(8) as ex: list(ex.map(lambda n: get(sub,n), names))
    print(sub, "done", len(names))
PY

echo "=== convert to zarr train/val ==="
python villa_convert.py 2>/dev/null || python - <<'PY'
import hashlib, pathlib, numpy as np, tifffile, zarr
SRC = pathlib.Path("data/Dataset059"); DST = pathlib.Path("data/ds059_zarr")
def split_of(c): return "val" if int(hashlib.sha1(c.encode()).hexdigest(),16)%10==0 else "train"
for s in ("train","val"):
    (DST/s/"images").mkdir(parents=True, exist_ok=True); (DST/s/"labels").mkdir(parents=True, exist_ok=True)
for img in sorted((SRC/"imagesTr").glob("*_0000.tif")):
    case = img.name[:-len("_0000.tif")]
    lbl = SRC/"labelsTr"/f"{case}.tif"
    if not lbl.exists(): continue
    s = split_of(case)
    di, dl = DST/s/"images"/f"{case}.zarr", DST/s/"labels"/f"{case}_surface.zarr"
    if not di.exists():
        a = tifffile.imread(img); z = zarr.open(str(di), mode="w", shape=a.shape, chunks=(150,150,150), dtype=a.dtype, zarr_format=2); z[:] = a
    if not dl.exists():
        a = (tifffile.imread(lbl)>0).astype(np.uint8); z = zarr.open(str(dl), mode="w", shape=a.shape, chunks=(150,150,150), dtype=a.dtype, zarr_format=2); z[:] = a
print("converted")
PY

echo "=== train $VARIANT ==="
mkdir -p ckpt logs
vesuvius.train --config "villa/experiments/trackA/$VARIANT.yaml" \
  -i data/ds059_zarr/train --val-dir data/ds059_zarr/val -o ckpt \
  --max-epoch 50 --max-steps-per-epoch 150 --max-val-steps-per-epoch 30 \
  --val-every-n 5 2>&1 | tee "logs/$VARIANT.log"
echo "DONE $VARIANT — checkpoints in $WORK/ckpt"
