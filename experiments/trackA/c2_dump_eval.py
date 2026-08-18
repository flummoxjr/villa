"""Cycle 2 on-pod eval: score each named final checkpoint on the val split.

Usage: python c2_dump_eval.py <ckpt_dir> <val_dir> <out_json>
Per checkpoint x 171 val cases (160^3 center crop): voxel AUC (seeded 200k
subsample per case), dice@0.5, best dice over thresholds 0.30-0.70 (note: all
models so far pick 0.30, the grid edge, so best_mean_dice is a LOWER BOUND),
chance-floor excess (chance dice = 2pf/(p+f) at the model's own calling rate).
"""
import json
import sys
from pathlib import Path

import numpy as np
import torch
import zarr

CROP = 160


def find_finals(ckpt_dir: Path):
    return sorted(ckpt_dir.rglob("*_final.pth"))


def load_model(ckpt_path):
    from vesuvius.models.build.build_network_from_config import NetworkFromConfig

    ckpt = torch.load(ckpt_path, map_location="cpu", weights_only=False)
    cfg = ckpt["model_config"]

    class Shim:
        pass

    shim = Shim()
    shim.model_config = cfg
    shim.targets = cfg.get("targets", {})
    shim.train_patch_size = tuple(cfg.get("patch_size", (128, 128, 128)))
    shim.train_batch_size = cfg.get("batch_size", 2)
    shim.autoconfigure = False
    shim.spacing = cfg.get("spacing", [1.0, 1.0, 1.0])
    shim.model_name = cfg.get("model_name", "model")
    shim.in_channels = cfg.get("in_channels", 1)
    model = NetworkFromConfig(shim)
    state = {(k[10:] if k.startswith("_orig_mod.") else k): v
             for k, v in ckpt["model"].items()}
    model.load_state_dict(state)
    return model.cuda().eval()


def center_crop(a, size):
    z, y, x = a.shape
    zs, ys, xs = (z - size) // 2, (y - size) // 2, (x - size) // 2
    return a[zs:zs + size, ys:ys + size, xs:xs + size]


def auc_subsample(prob, lab, rng, n=200_000):
    idx = rng.choice(prob.size, min(n, prob.size), replace=False)
    p, y = prob.flat[idx], lab.flat[idx]
    if y.sum() == 0 or y.sum() == len(y):
        return float("nan")
    order = np.argsort(p)
    ranks = np.empty_like(order, dtype=np.float64)
    ranks[order] = np.arange(1, len(p) + 1)
    n_pos = int(y.sum())
    u = ranks[y > 0].sum() - n_pos * (n_pos + 1) / 2
    return float(u / (n_pos * (len(y) - n_pos)))


def main():
    ckpt_dir, val_dir, out_json = Path(sys.argv[1]), Path(sys.argv[2]), sys.argv[3]
    finals = find_finals(ckpt_dir)
    print(f"{len(finals)} final checkpoints")
    cases = sorted((val_dir / "images").glob("*.zarr"))
    # s5 contributes only 2 val cases — too few to support anything, and cycle 1
    # recommended dropping it. Keep them out of the scored set.
    cases = [c for c in cases if not c.stem.startswith("s5_")]
    results = {}
    # wide sweep: cycle 2 used 0.30-0.70 and every model picked the 0.30 edge,
    # so its "best dice" was a lower bound, not an optimum.
    thresholds = np.arange(0.05, 0.91, 0.05)
    for ck in finals:
        name = ck.stem.replace("_final", "")
        model = load_model(ck)
        rng = np.random.default_rng(42)
        rows = []
        for ip in cases:
            case = ip.stem
            lp = val_dir / "labels" / f"{case}_surface.zarr"
            if not lp.exists():
                continue
            img = center_crop(np.asarray(zarr.open(str(ip), mode="r")), CROP)
            lab = center_crop((np.asarray(zarr.open(str(lp), mode="r")) > 0
                               ).astype(np.uint8), CROP)
            x = torch.from_numpy(img.astype(np.float32) / 255.0)[None, None].cuda()
            with torch.no_grad(), torch.autocast("cuda", dtype=torch.float16):
                out = model(x)
                logits = out["surface"] if isinstance(out, dict) else out
                if isinstance(logits, (list, tuple)):
                    logits = logits[0]
                prob = torch.sigmoid(logits.float())[0, 0].cpu().numpy()
            p_prev = float(lab.mean())
            dices = {}
            for t in thresholds:
                pred = prob > t
                f = float(pred.mean())
                inter = float((pred & (lab > 0)).sum())
                dice = 2 * inter / max(1.0, pred.sum() + lab.sum())
                chance = 2 * p_prev * f / max(1e-9, p_prev + f)
                dices[round(float(t), 2)] = (round(dice, 4), round(dice - chance, 4))
            rows.append(dict(case=case, prevalence=round(p_prev, 4),
                             auc=round(auc_subsample(prob, lab, rng), 4),
                             dice_by_thr=dices))
        mean_auc = float(np.nanmean([r["auc"] for r in rows]))
        mean_d05 = float(np.mean([r["dice_by_thr"][0.5][0] for r in rows]))
        mean_x05 = float(np.mean([r["dice_by_thr"][0.5][1] for r in rows]))
        best_thr, best_d = max(
            ((t, float(np.mean([r["dice_by_thr"][round(float(t), 2)][0] for r in rows])))
             for t in thresholds), key=lambda kv: kv[1])
        results[name] = dict(n=len(rows), mean_auc=round(mean_auc, 4),
                             mean_dice_05=round(mean_d05, 4),
                             mean_excess_05=round(mean_x05, 4),
                             best_thr=round(float(best_thr), 2),
                             best_mean_dice=round(best_d, 4),
                             per_case=rows)
        print(name, results[name]["mean_auc"], results[name]["mean_dice_05"],
              "excess", results[name]["mean_excess_05"], flush=True)
        del model
        torch.cuda.empty_cache()
    Path(out_json).write_text(json.dumps(results))
    print("wrote", out_json)


if __name__ == "__main__":
    main()
