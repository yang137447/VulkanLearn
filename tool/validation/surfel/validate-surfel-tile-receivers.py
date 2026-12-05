"""Exercise bounded screen-tile receiver nomination against synthetic GBuffer frames."""

import argparse
from collections import Counter, defaultdict
from itertools import product
import json
from math import floor
from pathlib import Path


WIDTH, HEIGHT = 96, 64
TILE = 16
PROBE_STEP = 4
TILE_CAP = 2
FRAME_CAP = 24
POOL_CAP = 192
CELL_CAP = 8
CELL_CM = 38.0
PLANE_CM = 0.1
RECEIVE_CM = 38.0
MERGE_CM = 25.0
NORMAL_DOT = 0.98
MIN_RETURN_LAYER_COVERAGE = 0.98
PITCH_CM = 4
OFFSETS = tuple(product((-1, 0, 1), repeat=3))
ROUTE = (-96, -48, 0, 48, 96)
SURFACES = ((-260, 260, -125, 125, 112), (-84, 12, -61, 93, 100))


def dot(first, second):
    return sum(left * right for left, right in zip(first, second))


def delta(first, second):
    return tuple(left - right for left, right in zip(first, second))


def same_plane(first, second):
    position, normal = first
    other_position, other_normal = second
    separation = delta(position, other_position)
    return (dot(normal, other_normal) >= NORMAL_DOT and
            max(abs(dot(separation, normal)), abs(dot(separation, other_normal))) <= PLANE_CM)


def triangles(divisions):
    for xmin, xmax, ymin, ymax, depth in SURFACES:
        for row, column in product(range(divisions), repeat=2):
            left = xmin + (xmax - xmin) * column / divisions
            right = xmin + (xmax - xmin) * (column + 1) / divisions
            bottom = ymin + (ymax - ymin) * row / divisions
            top = ymin + (ymax - ymin) * (row + 1) / divisions
            yield ((left, bottom), (left, top), (right, top)), depth
            yield ((left, bottom), (right, top), (right, bottom)), depth


def edge(start, end, point):
    return ((end[0] - start[0]) * (point[1] - start[1]) -
            (end[1] - start[1]) * (point[0] - start[0]))


def rasterize(mesh, camera_x):
    pixels = {}
    for triangle, depth in mesh:
        projected = tuple(((xpos - camera_x) / PITCH_CM + WIDTH / 2,
                           HEIGHT / 2 - ypos / PITCH_CM) for xpos, ypos in triangle)
        left, right = (operation(vertex[0] for vertex in projected) for operation in (min, max))
        top, bottom = (operation(vertex[1] for vertex in projected) for operation in (min, max))
        for row in range(max(0, floor(top)), min(HEIGHT, floor(bottom) + 1)):
            for column in range(max(0, floor(left)), min(WIDTH, floor(right) + 1)):
                point = column + 0.5, row + 0.5
                if any(edge(start, end, point) < -1e-8 for start, end in
                       zip(projected, (*projected[1:], projected[0]))):
                    continue
                position = ((point[0] - WIDTH / 2) * PITCH_CM + camera_x,
                            (HEIGHT / 2 - point[1]) * PITCH_CM, depth)
                previous = pixels.get((column, row))
                if previous is None or depth < previous[0][2]:
                    pixels[column, row] = position, (0, 0, -1)
    return pixels


class ReceiverPool:
    def __init__(self, pool_cap=POOL_CAP, cell_cap=CELL_CAP):
        self.cells = defaultdict(list)
        self.size = 0
        self.pool_cap = pool_cap
        self.cell_cap = cell_cap

    @staticmethod
    def key(sample):
        return tuple(floor(coordinate / CELL_CM) for coordinate in sample[0])

    def neighbors(self, sample):
        key = self.key(sample)
        for offset in OFFSETS:
            yield from self.cells.get(tuple(coordinate + shift for coordinate, shift in zip(key, offset)), ())

    def contains(self, sample, radius):
        for existing in self.neighbors(sample):
            separation = delta(sample[0], existing[0])
            if dot(separation, separation) <= radius * radius and same_plane(sample, existing):
                return True
        return False

    def admit(self, sample):
        if self.contains(sample, MERGE_CM):
            return "duplicate"
        if self.size >= self.pool_cap:
            return "poolBudget"
        key = self.key(sample)
        if len(self.cells.get(key, ())) >= self.cell_cap:
            return "cellBudget"
        self.cells[key].append(sample)
        self.size += 1
        return "inserted"


def nominate(pixels, pool):
    nominations = []
    mixed_tiles = 0
    split_candidates = 0
    for top, left in product(range(0, HEIGHT, TILE), range(0, WIDTH, TILE)):
        layers = []
        for row, column in product(range(top + PROBE_STEP // 2, top + TILE, PROBE_STEP),
                                   range(left + PROBE_STEP // 2, left + TILE, PROBE_STEP)):
            sample = pixels.get((column, row))
            if sample is None:
                continue
            layer = next((group for group in layers if same_plane(sample, group[0])), None)
            if layer is None:
                layer = [sample, []]
                layers.append(layer)
            if not pool.contains(sample, RECEIVE_CM):
                layer[1].append(sample)
        mixed_tiles += len(layers) > 1
        active = sorted((uncovered for _, uncovered in layers if uncovered), key=len, reverse=True)[:TILE_CAP]
        split_candidates += len(active) > 1
        for uncovered in active:
            center = tuple(sum(sample[0][axis] for sample in uncovered) / len(uncovered) for axis in range(3))
            nominee = min(uncovered, key=lambda sample: dot(delta(sample[0], center), delta(sample[0], center)))
            nominations.append((len(uncovered), nominee))
    if len(nominations) > (WIDTH // TILE) * (HEIGHT // TILE) * TILE_CAP:
        raise ValueError("Exceeded the tile candidate budget")
    nominations.sort(key=lambda entry: -entry[0])
    return nominations, mixed_tiles, split_candidates


def advance(pixels, pool):
    nominations, mixed_tiles, split_candidates = nominate(pixels, pool)
    outcomes = Counter()
    for _, sample in nominations[:FRAME_CAP]:
        outcomes[pool.admit(sample)] += 1
    covered = Counter(sample[0][2] for sample in pixels.values() if pool.contains(sample, RECEIVE_CM))
    visible = Counter(sample[0][2] for sample in pixels.values())
    return {
        "nominated": len(nominations), "attempted": sum(outcomes.values()),
        "outcomes": dict(outcomes), "resident": pool.size,
        "maxCellOccupancy": max(map(len, pool.cells.values()), default=0),
        "mixedTiles": mixed_tiles, "splitCandidateTiles": split_candidates,
        "coveredByDepthCm": dict(covered), "visibleByDepthCm": dict(visible),
    }


def run_route(buffers):
    pool = ReceiverPool()
    reports = {}
    for stage, route in (("outbound", ROUTE), ("return", ROUTE[::-1])):
        reports[stage] = [{"cameraX": camera, **advance(buffers[camera], pool)} for camera in route]
    return reports, pool


def check_controls(buffers):
    first = ((0, 0, 100), (0, 0, -1))
    behind = ((0, 0, 112), (0, 0, -1))
    corner = ((0, 0, 100), (1, 0, 0))
    same_cell = ReceiverPool(pool_cap=3, cell_cap=2)
    if (same_cell.admit(first) != "inserted" or same_cell.contains(behind, RECEIVE_CM) or
            same_cell.contains(corner, RECEIVE_CM) or same_cell.admit(behind) != "inserted" or
            same_cell.admit(corner) != "cellBudget" or same_cell.admit(first) != "duplicate"):
        raise ValueError("Depth/normal isolation or per-cell cap failed")
    bounded = ReceiverPool(pool_cap=3)
    saturated = advance(buffers[0], bounded)
    if (saturated["nominated"] <= FRAME_CAP or saturated["attempted"] != FRAME_CAP or
            saturated["resident"] != 3 or not saturated["outcomes"].get("poolBudget")):
        raise ValueError("Saturation did not exercise frame and pool caps")
    return saturated


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", default="artifacts/surfel-tile-receivers/validation.json")
    options = parser.parse_args()
    report = {"limits": {"tilePixels": TILE, "probesPerTile": (TILE // PROBE_STEP) ** 2,
                         "nomineesPerTile": TILE_CAP, "attemptsPerFrame": FRAME_CAP,
                         "residentReceivers": POOL_CAP, "receiversPerCell": CELL_CAP},
              "minimumReturnLayerCoverage": MIN_RETURN_LAYER_COVERAGE}
    expected_buffers = None
    expected_route = None
    for label, divisions in (("coarse", 1), ("fine", 32)):
        mesh = tuple(triangles(divisions))
        buffers = {camera: rasterize(mesh, camera) for camera in ROUTE}
        if expected_buffers is not None and buffers != expected_buffers:
            raise ValueError("Retriangulation altered the frontmost position/normal fixture")
        if any(not all(any(sample[0][2] == surface[4] for sample in buffer.values())
                       for surface in SURFACES) for buffer in buffers.values()):
            raise ValueError("A camera failed to see both receiver layers")
        route, pool = run_route(buffers)
        if expected_route is not None and route != expected_route:
            raise ValueError("Receiver selection depends on triangle topology")
        first = route["outbound"][0]
        if not first["mixedTiles"] or not first["splitCandidateTiles"]:
            raise ValueError("Fixture did not nominate both sides of a mixed-depth tile")
        if any(frame["outcomes"].get("inserted") for frame in route["return"]):
            raise ValueError("Return path inserted additional receivers")
        worst_coverage = min(frame["coveredByDepthCm"].get(depth, 0) / count
                             for frame in route["return"] for depth, count in frame["visibleByDepthCm"].items())
        if worst_coverage < MIN_RETURN_LAYER_COVERAGE:
            raise ValueError(f"Return path layer coverage fell to {worst_coverage:.1%}")
        report[label] = {"triangleCount": len(mesh), "route": route, "residentReceivers": pool.size,
                         "worstReturnLayerCoverage": worst_coverage}
        expected_buffers, expected_route = buffers, route
    report["saturation"] = check_controls(expected_buffers)
    root = Path(__file__).resolve().parents[3]
    output = root / options.output
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(f"4 vs 4096 triangles: identical results, {pool.size} resident receivers, "
          f"worst return layer coverage {worst_coverage:.2%}. {output}")


if __name__ == "__main__":
    main()
