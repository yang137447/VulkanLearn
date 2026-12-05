"""Check Sponza receiver scheduling and compare full-only, all-coarse, and view-gated modes."""

import argparse
import json
import math
from pathlib import Path
import re
import runpy


ZONES = runpy.run_path(str(Path(__file__).with_name("validate-sponza-zones.py")))
UPSTAIRS = "camera pose " + " ".join(map(str, ZONES["POSES"][3]))
LOOK_AWAY = "camera pose -2000 150 24 -3000 150 24"
BATCH = re.compile(r"state=batch block=([0-3]) quality=(\w+) cursor=(\d+) cameraY=([-.\d]+)")
BAKED = re.compile(r"state=baked block=([0-3]) bytes=(\d+) clearance=4(?: quality=(\w+) receivers=(\d+))?")
UPLOAD = re.compile(r"state=upload block=([0-3]) bytes=(\d+) epoch=(\d+) quality=(\w+)")
PUBLISH = re.compile(r"state=published block=([0-3]) completedEpoch=(\d+) elapsedMs=(\d+) quality=(\w+)")
FULL_SLICE = re.compile(r"state=upload block=([0-3]) bytes=(\d+) epoch=(\d+) quality=full firstRow=(\d+)")
YIELD = re.compile(r"state=upload-yield block=([0-3]) to=([0-3]) savedRows=(\d+)")


def published(log):
    return {(int(block), quality): {"epoch": int(epoch), "sinceBakeStartMs": int(elapsed)}
            for block, epoch, elapsed, quality in PUBLISH.findall(log)}


def verify_uploads(log, mode):
    packed = {(int(block), quality or "full"): int(size)
              for block, size, quality, _ in BAKED.findall(log)}
    full = {(block, "full") for block in range(4)}
    coarse = {(block, "coarse") for block in range(4)}
    skipped = {(int(block), "coarse") for block in re.findall(r"state=coarse-skipped block=([0-3])", log)}
    expected = set(packed) - skipped
    ready = published(log)
    if (set(ready) != expected or not full <= expected or not skipped <= set(packed)
            or len(PUBLISH.findall(log)) != len(expected)
            or (mode == "0" and set(packed) != full)
            or (mode == "all" and expected != full | coarse)):
        raise ValueError(f"Unexpected publications: {ready}")
    uploaded = dict.fromkeys(expected, 0)
    previous_epoch = 0
    for block, size, epoch, quality in UPLOAD.findall(log):
        key = (int(block), quality)
        size, epoch = int(size), int(epoch)
        if not (0 < size <= 65536 and previous_epoch < epoch <= ready[key]["epoch"]):
            raise ValueError(f"Invalid upload size/order/fence: {key} {size} {epoch}")
        previous_epoch = epoch
        uploaded[key] += size
    if uploaded != {key: packed[key] for key in expected}:
        raise ValueError(f"Upload totals do not match baked payloads: {uploaded}")
    for block, quality in expected & coarse:
        key = (block, quality)
        refined = (block, "full")
        if packed[key] >= packed[refined] or ready[key]["epoch"] >= ready[refined]["epoch"]:
            raise ValueError(f"Expected a smaller, earlier result for block {block}")
    return {f"{block}-{quality}": uploaded[(block, quality)] for block, quality in sorted(expected)}


def cpu_samples(log):
    frames = [json.loads(payload) for payload in re.findall(r"\[CPU_RAW\] (\{[^\r\n]*\})", log)]
    return [frame for frame in frames if frame.get("worldGeneration") == 1 and frame.get("acquiredReady")]


def timing(log, mode):
    turn = re.search(r"Camera pose set: .*", log)
    if not turn:
        raise ValueError("The upstairs camera command did not run")
    frames = cpu_samples(log)
    turn_frame = cpu_samples(log[turn.end():])[0]
    upstairs = {}
    for publication in PUBLISH.finditer(log):
        block, epoch, elapsed, quality = publication.groups()
        if block != "3":
            continue
        publication_frame = cpu_samples(log[:publication.start()])[-1]
        upstairs[quality] = {
            "completedEpoch": int(epoch), "renderFrame": publication_frame["renderFrame"],
            "sinceBakeStartMs": int(elapsed),
            "relativeToTurnMs": round((publication_frame["sampleMonotonicNs"] -
                                      turn_frame["sampleMonotonicNs"]) / 1e6, 3),
        }
    intervals = sorted(frame["renderFrameIntervalMs"] for frame in frames
                       if 6 <= frame["renderFrame"] < 166)
    if len(intervals) < 120:
        raise ValueError("Insufficient CPU frame intervals for comparison")
    return {"upstairs": upstairs, "samples": len(intervals),
            "cpuFrameP95Ms": intervals[math.ceil(.95 * len(intervals)) - 1],
            "cpuFrameP99Ms": intervals[math.ceil(.99 * len(intervals)) - 1],
            "uploadedBytes": verify_uploads(log, mode)}


def verify_upload_yield(log):
    ready = published(log)
    slices = [tuple(map(int, row)) for row in FULL_SLICE.findall(log)]
    cursors = dict.fromkeys(range(4), 0)
    for block, size, _, first_row in slices:
        if first_row != cursors[block] or size % 4096 != 0:
            raise ValueError(f"Missing or repeated rows for block {block}: {slices}")
        cursors[block] += size // 4096
    for old, new, saved_rows in (tuple(map(int, row)) for row in YIELD.findall(log)):
        if new != 3 or saved_rows == 0:
            continue
        resume = next((epoch for block, _, epoch, first_row in slices
                       if block == old and first_row == saved_rows), None)
        if resume is not None and resume > ready[(new, "full")]["epoch"]:
            return {"pausedBlock": old, "focusBlock": new, "savedRows": saved_rows, "resumedEpoch": resume,
                    "sliceCount": len(slices)}
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-directory", default="build-surfel")
    parser.add_argument("--output", default="artifacts/sponza-progressive")
    parser.add_argument("--only", choices=("yield", "gated", "ab", "switch", "upload-ab",
                                          "upload-check", "upload-switch"))
    parser.add_argument("--repeats", type=int, default=3)
    args = parser.parse_args()
    if args.repeats < 1:
        parser.error("--repeats must be positive")
    repository = Path(__file__).resolve().parents[3]
    output = repository / args.output
    output.mkdir(parents=True, exist_ok=True)
    game = repository / args.build_directory / "bin/main_game.exe"
    run_game = ZONES["run_game"]
    result = {}
    if args.only in (None, "yield"):
        log = run_game(repository, game, output, "yield", (UPSTAIRS,), 35, 1600, 0, 2,
                       progressive="all", startup_delay=1200, batch_delay=150)
        batches = [(int(block), quality, int(cursor), float(camera_y))
                   for block, quality, cursor, camera_y in BATCH.findall(log)]
        if not (len(batches) >= 3 and batches[0][0] != 3 and batches[1][:3] == (3, "coarse", 0)
                and batches[1][3] > 400 and
                any(block == batches[0][0] and quality == "coarse" and cursor > 0
                    for block, quality, cursor, _ in batches[2:])):
            raise ValueError(f"Did not witness an interrupted and resumed coarse batch: {batches}")
        result["yield"] = {"batches": batches, "uploadedBytes": verify_uploads(log, "all")}
        print(f"Coarse block {batches[0][0]} yielded to the upstairs block and resumed", flush=True)
    if args.only in (None, "gated"):
        log = run_game(repository, game, output, "gated-turn", (UPSTAIRS,), 35, 1400, 0, 2,
                       progressive="1", startup_delay=1200, batch_delay=150)
        uploaded = verify_uploads(log, "1")
        coarse_baked = {int(block) for block, _, quality, _ in BAKED.findall(log) if quality == "coarse"}
        if (not coarse_baked <= {1, 3} or "3-coarse" not in uploaded
                or not re.search(r"state=batch block=3 quality=coarse cursor=0 cameraY=4\d\d\.\d+ focus=3", log)):
            raise ValueError(f"Coarse work escaped the focus gate, or missed the upstairs turn: {coarse_baked}")
        away = run_game(repository, game, output, "gated-away", (LOOK_AWAY,), 1, 200, 0, 2,
                        progressive="1", startup_delay=1800)
        away_uploaded = verify_uploads(away, "1")
        if any(quality == "coarse" for _, _, quality, _ in BAKED.findall(away)) or " focus=4" not in away:
            raise ValueError("The away-facing camera admitted sparse receivers")
        result["gated"] = {"turnUploadedBytes": uploaded, "awayUploadedBytes": away_uploaded}
        print("Upstairs received sparse GI; looking away baked only full results", flush=True)
    if args.only in (None, "ab"):
        result["ab"] = []
        for repeat in range(args.repeats):
            pair = {}
            labels = [("baseline", "0"), ("all", "all"), ("visible", "1")]
            for label, mode in labels[repeat % len(labels):] + labels[:repeat % len(labels)]:
                log = run_game(repository, game, output, f"{label}-{repeat}", (UPSTAIRS,), 5, 200,
                               0, 2, progressive=mode, validation=False, frame_limit=0)
                pair[label] = timing(log, mode)
            if any(pair["baseline"]["uploadedBytes"][f"{block}-full"] !=
                   pair[label]["uploadedBytes"][f"{block}-full"]
                   for block in range(4) for label in ("all", "visible")):
                raise ValueError("Progressive full results changed baseline payload sizes")
            result["ab"].append(pair)
            print(f"A/B {repeat + 1}: {pair}", flush=True)
    if args.only in (None, "switch"):
        log = run_game(repository, game, output, "switch", (f"loadworld {ZONES['ORDINARY']}",),
                       65, 135, 0, 2, progressive="1", batch_delay=150)
        switch_at = log.index(f"loadworld {ZONES['ORDINARY']}")
        old_ready = PUBLISH.findall(log[:switch_at])
        if (not any(quality == "coarse" for _, _, _, quality in old_ready)
                or len(old_ready) >= 8 or PUBLISH.search(log[switch_at:]) or "state=superseded" not in log):
            raise ValueError(f"No cancellation witnessed after an early publication: {old_ready}")
        result["switch"] = {"publishedBeforeSwitch": len(old_ready), "stalePublications": 0}
        print("World switch canceled outstanding receiver work", flush=True)
    if args.only == "upload-ab":
        result["uploadAb"] = []
        modes = ("ordered", "priority", "yield")
        shift = 0
        for repeat in range(args.repeats):
            pair = {}
            for mode in modes[shift:] + modes[:shift]:
                log = run_game(repository, game, output, f"upload-{mode}-{repeat}", (UPSTAIRS,), 5, 200,
                               0, 2, upload_scheduler=mode, validation=False, frame_limit=0)
                pair[mode] = timing(log, "0")
                if mode == "yield":
                    pair[mode]["yieldWitness"] = verify_upload_yield(log)
                elif YIELD.search(log):
                    raise ValueError(f"{mode} unexpectedly interrupted an upload")
            if any(pair[mode]["uploadedBytes"] != pair["ordered"]["uploadedBytes"] for mode in modes):
                raise ValueError("The upload scheduler changed the full payload size")
            result["uploadAb"].append(pair)
            print(f"Upload A/B {repeat + 1}: {pair}", flush=True)
            shift = (shift + 1) % len(modes)
        if not any(pair["yield"]["yieldWitness"] for pair in result["uploadAb"]):
            raise ValueError("No mid-upload yield/resume witnessed on the route")
    if args.only == "upload-check":
        log = run_game(repository, game, output, "upload-check", (UPSTAIRS,), 5, 125, 0, 2,
                       upload_scheduler="yield")
        witness = verify_upload_yield(log)
        if not witness:
            raise ValueError("No mid-upload yield/resume witnessed with Vulkan validation")
        result["uploadCheck"] = {"witness": witness, "uploadedBytes": verify_uploads(log, "0")}
        print(f"Validated upload yield and resume: {witness}", flush=True)
    if args.only == "upload-switch":
        switch = f"loadworld {ZONES['ORDINARY']}"
        commands = (UPSTAIRS, *("camera get" for _ in range(4)), switch)
        log = run_game(repository, game, output, "upload-switch", commands, 5, 130, 0, 2,
                       upload_scheduler="yield")
        before, after = log.split("World/graph transaction committed: generation=2,", maxsplit=1)
        interrupted = YIELD.search(before)
        obsolete = set(re.findall(r"state=superseded-upload block=([0-3])", after))
        if (not interrupted or not set(interrupted.groups()[:2]) <= obsolete
                or PUBLISH.search(after) or FULL_SLICE.search(after)):
            raise ValueError(f"Switch did not discard both partial uploads: {obsolete}")
        result["uploadSwitch"] = {"discardedBlocks": sorted(map(int, obsolete)), "stalePublications": 0}
        print(f"World switch discarded both partial uploads: {obsolete}", flush=True)
    (output / (f"{args.only}.json" if args.only else "validation.json")).write_text(
        json.dumps(result, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
