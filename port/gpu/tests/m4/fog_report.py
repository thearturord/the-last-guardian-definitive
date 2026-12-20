"""M4 fog: use only paired, settled windows. Never mix loading totals with cave timers.

python3 -B tests/m4/fog_report.py ../../../../testdata/gbuffer-own/{fogown1,fogbench1,fogbench2}
"""
import json
import sys
from pathlib import Path
from statistics import mean

STEPS = ("volume", "rasterize", "aberration")
ARMS = ("game", "ours")


def windows(path, timed):
    rows = json.loads((path / "windows.json").read_text())
    counts = {arm: 0 for arm in ARMS}
    for w in rows:
        arm = w["arm"]
        counts[arm] += 1
        other = "game" if arm == "ours" else "ours"
        fog = w["fog"]
        # Snapshots can straddle the command that completes the current fog.
        n = fog[arm + "_whole"]
        if not (w["settled"] and w["as_asked"] and w["passes"]["ok"] and n > 0
                and abs(n - fog["frames"]) <= 1 and abs(3*n - fog[arm]) <= 2
                and not (fog["ours_part"] or fog[other] or fog[other + "_whole"]
                         or fog["dropped"] or fog["refused"])):
            raise ValueError(f"{path}: mixed or incomplete {arm} window")
        for step in STEPS:
            gpu = w["fog_gpu"][step]
            if gpu[other + "_n"] or gpu[other + "_ns"]:
                raise ValueError(f"{path}: mixed GPU samples")
            samples = gpu[arm + "_n"]
            ns = gpu[arm + "_ns"]
            if (timed and (samples <= 0 or ns <= 0)) or (not timed and (samples or ns)):
                raise ValueError(f"{path}: wrong timing mode or missing {step}")
    if not counts["game"] or counts["game"] != counts["ours"]:
        raise ValueError(f"{path}: unpaired windows")
    return rows


def report(timers, benchmarks):
    stamps = windows(timers, True)
    rows = [w for path in benchmarks for w in windows(path, False)]
    for arm in ARMS:
        print(arm, "GPU microseconds per dispatch (window samples)")
        for step in STEPS:
            samples = [w["fog_gpu"][step] for w in stamps if w["arm"] == arm]
            n = sum(p[arm + "_n"] for p in samples)
            print(f"  {step}: {sum(p[arm + '_ns'] for p in samples) / (1000*n):.3f} ({n})")
        selected = [w for w in rows if w["arm"] == arm]
        print(f"  {len(selected)} unstamped windows, means",
              *(f"{field}={mean(w[field] for w in selected):.2f}" for field in ("fps", "median_ms", "p95_ms", "p99_ms")))


if __name__ == "__main__":
    if len(sys.argv) < 3:
        sys.exit("fog_report.py STAMPED_RUN BENCHMARK_RUN [...]")
    report(Path(sys.argv[1]), list(map(Path, sys.argv[2:])))
