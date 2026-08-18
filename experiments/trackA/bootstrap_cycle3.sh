#!/usr/bin/env bash
# Cycle-2 pod bootstrap. Arg: comma-separated variant:seed list,
# e.g.  bash bootstrap_cycle2.sh "c2_base:0,c2_base:1,c2_sheetcomp:0"
# Trains each with the fixed loss + repaired transform (cycle2 branch),
# evaluates all finals, then serves /workspace/out on port 8000.
set -uo pipefail
RUNS="${1:-c2_base:0}"
WORK=/workspace
OUT=$WORK/out
mkdir -p "$OUT"
cd "$WORK"
echo "RUNS=$RUNS" | tee "$OUT/status.txt"
# serve status/results from the start so progress is observable via the proxy
(cd "$OUT" && python3 -m http.server 8000 >/dev/null 2>&1) &

curl -LsSf https://astral.sh/uv/install.sh | sh
export PATH="$HOME/.local/bin:$PATH"

# GitHub can be transiently unavailable; a failed clone silently breaks every
# later step (editable install -> no deps -> no trainer), so retry and verify.
for attempt in 1 2 3 4 5 6; do
  [ -f villa/vesuvius/pyproject.toml ] && break
  rm -rf villa
  git clone --depth 1 --branch cycle3 https://github.com/flummoxjr/villa.git \
    && [ -f villa/vesuvius/pyproject.toml ] && break
  echo "clone attempt $attempt failed; retrying" | tee -a "$OUT/status.txt"
  sleep $((attempt * 20))
done
if [ ! -f villa/vesuvius/pyproject.toml ]; then
  echo "ABORT: could not clone villa" | tee -a "$OUT/status.txt"
  wait
fi
uv python install 3.14
uv venv "$WORK/venv" --python 3.14
source "$WORK/venv/bin/activate"
uv pip install torch torchvision --index-url https://download.pytorch.org/whl/cu128
uv pip install -e villa/vesuvius accelerate pytorch-lightning pytorch-optimizer monai \
  huggingface-hub timm dynamic-network-architectures numba batchgenerators einops \
  fft-conv-pytorch fvcore scikit-image scipy connected-components-3d pandas \
  tensorstore tqdm typed-argument-parser wandb psutil nest-asyncio aiohttp blosc2 \
  dask dask-image lxml opencv-python-headless tifffile imagecodecs \
  -e villa/segmentation/models/arch/nnunet -e villa/segmentation/models/batchgeneratorsv2 \
  2>&1 | tail -2 | tee -a "$OUT/status.txt"

# fail fast and loudly if the environment did not come up
python -c "import vesuvius, tifffile, requests, zarr" 2>&1 | tail -1 | tee -a "$OUT/status.txt"
if ! python -c "import vesuvius, tifffile, requests, zarr" >/dev/null 2>&1; then
  echo "ABORT: environment incomplete" | tee -a "$OUT/status.txt"
  wait
fi

echo "DATA DOWNLOAD" | tee -a "$OUT/status.txt"
mkdir -p data/Dataset059/imagesTr data/Dataset059/labelsTr
python - <<'PY' 2>&1 | tee -a /workspace/out/status.txt
import concurrent.futures as cf, pathlib, re, requests, time
BASE = "https://dl.ash2txt.org/community-uploads/bruniss/nnunet_models/nnUNet_raw/Dataset059_s1_s4_s5_patches_frangiedt"
def listing(sub):
    r = requests.get(f"{BASE}/{sub}/", timeout=60); r.raise_for_status()
    return re.findall(r'href="([^"?/][^"/]*\.tif)"', r.text)
def get(sub, n):
    p = pathlib.Path(f"data/Dataset059/{sub}/{n}")
    if p.exists() and p.stat().st_size > 0: return
    for a in range(7):
        try:
            r = requests.get(f"{BASE}/{sub}/{n}", timeout=180); r.raise_for_status()
            p.write_bytes(r.content); return
        except Exception: time.sleep(2 ** a)
for sub in ("imagesTr", "labelsTr"):
    names = listing(sub)
    with cf.ThreadPoolExecutor(8) as ex: list(ex.map(lambda n: get(sub, n), names))
    print(sub, "done", len(names), flush=True)
PY

echo "CONVERT" | tee -a "$OUT/status.txt"
python - <<'PY' 2>&1 | tail -1 | tee -a /workspace/out/status.txt
import hashlib, pathlib, numpy as np, tifffile, zarr
SRC = pathlib.Path("data/Dataset059"); DST = pathlib.Path("data/ds059_zarr")
def split_of(c): return "val" if int(hashlib.sha1(c.encode()).hexdigest(), 16) % 10 == 0 else "train"
for s in ("train", "val"):
    (DST/s/"images").mkdir(parents=True, exist_ok=True); (DST/s/"labels").mkdir(parents=True, exist_ok=True)
n = 0
for img in sorted((SRC/"imagesTr").glob("*_0000.tif")):
    case = img.name[:-len("_0000.tif")]
    lbl = SRC/"labelsTr"/f"{case}.tif"
    if not lbl.exists(): continue
    s = split_of(case)
    di, dl = DST/s/"images"/f"{case}.zarr", DST/s/"labels"/f"{case}_surface.zarr"
    if not di.exists():
        a = tifffile.imread(img); z = zarr.open(str(di), mode="w", shape=a.shape, chunks=(150,150,150), dtype=a.dtype, zarr_format=2); z[:] = a
    if not dl.exists():
        a = (tifffile.imread(lbl) > 0).astype(np.uint8); z = zarr.open(str(dl), mode="w", shape=a.shape, chunks=(150,150,150), dtype=a.dtype, zarr_format=2); z[:] = a
    n += 1
print("converted", n, flush=True)
PY

mkdir -p ckpt "$OUT/logs"
IFS=',' read -ra RUNLIST <<< "$RUNS"
for spec in "${RUNLIST[@]}"; do
  variant="${spec%%:*}"; seed="${spec##*:}"
  name="${variant}_s${seed}"
  echo "TRAIN $name start $(date -Is)" | tee -a "$OUT/status.txt"
  # model_name override keeps checkpoints distinct per seed
  sed "s/model_name: .*/model_name: $name/" "villa/experiments/trackA/$variant.yaml" > "/tmp/$name.yaml"
  vesuvius.train --config "/tmp/$name.yaml" \
    -i data/ds059_zarr/train --val-dir data/ds059_zarr/val -o ckpt \
    --max-epoch 100 --max-steps-per-epoch 150 --max-val-steps-per-epoch 30 \
    --val-every-n 5 --seed "$seed" > "$OUT/logs/$name.log" 2>&1
  echo "TRAIN $name exit=$? $(date -Is)" | tee -a "$OUT/status.txt"
done

echo "EVAL start" | tee -a "$OUT/status.txt"
python villa/experiments/trackA/c2_dump_eval.py ckpt data/ds059_zarr/val "$OUT/results.json" \
  > "$OUT/logs/eval.log" 2>&1
echo "EVAL exit=$? ALL DONE $(date -Is)" | tee -a "$OUT/status.txt"
cp -r ckpt "$OUT/ckpt" 2>/dev/null || true

# keep the pod (and its early-started server) alive for retrieval
wait

