"""Depth-4 build and verification of the joint left + right LR oblique table.

The production table is 8.5 GB and is not built here. A depth-4 build writes a
sparse file of the same apparent size, so only the touched rows use disk.
``--verify`` is independent of the breadth-first search: every raw state within
four plies must read its exact depth, every cell of a sampled state must hold
the same value, and walking a sampled state down to the goal must not get stuck.
"""

from __future__ import annotations

# standard libraries
import os
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path

# rubiks cube libraries
from tests.builder_support import REPO_ROOT

SOURCE = REPO_ROOT / "rubikscubelookuptables" / "build-666-lr-oblique-pair.c"
SOLVER = REPO_ROOT.parent / "rubiks-cube-NxNxN-solver" / "rubikscubennnsolver"
HEADER = SOLVER / "lr_oblique_pair_666.h"
ROTATE = SOLVER / "rotate_xxx.c"
CORE = SOLVER / "ida_search_core.c"
BINARY = REPO_ROOT / "rubikscubelookuptables" / "build-666-lr-oblique-pair"

CLASSES = 92247
CELLS = 33916035311
HEADER_BYTES = 4096
PACKED_BYTES = HEADER_BYTES + (CELLS + 3) // 4
DEPTH = 4
# Cells per ply; the four depth-1 raw states collapse to one cell by symmetry.
DEPTH_COUNTS = [1, 1, 8, 83, 1029]


def ensure_builder() -> None:
    """Compile the builder when a source is newer than the binary."""
    newest = max(path.stat().st_mtime for path in (SOURCE, HEADER, ROTATE, CORE, SOLVER / "ida_search_core.h"))
    if BINARY.exists() and BINARY.stat().st_mtime >= newest:
        return
    result = subprocess.run(
        [
            "gcc",
            "-O3",
            "-Wall",
            "-Wextra",
            "-pthread",
            "-o",
            str(BINARY),
            str(SOURCE),
            str(ROTATE),
            str(CORE),
            "-lm",
            "-latomic",
        ],
        cwd=REPO_ROOT,
        check=False,
        capture_output=True,
        text=True,
    )
    if result.returncode:
        raise RuntimeError(f"could not build {BINARY}:\n{result.stdout}{result.stderr}")


def run(*arguments: str) -> subprocess.CompletedProcess:
    return subprocess.run(
        [str(BINARY), *arguments],
        cwd=REPO_ROOT,
        check=False,
        capture_output=True,
        text=True,
    )


class Build666LRObliquePairTest(unittest.TestCase):
    """A shallow build matches the class count, the per-ply cell counts and the verifier."""

    @classmethod
    def setUpClass(cls) -> None:
        ensure_builder()
        cls.directory = tempfile.TemporaryDirectory()
        cls.output = Path(cls.directory.name) / "pair.bin"
        cls.build = run("--output", str(cls.output), "--max-depth", str(DEPTH), "--threads", "4")

    @classmethod
    def tearDownClass(cls) -> None:
        cls.directory.cleanup()

    def test_build_reports_classes_and_cells(self):
        self.assertEqual(self.build.returncode, 0, self.build.stdout + self.build.stderr)
        self.assertIn(f"8 LR-axis rotations, {CLASSES} left-oblique classes", self.build.stdout)
        self.assertIn(f"{CLASSES} left-oblique classes, {CELLS} cells", self.build.stdout)
        for depth, count in enumerate(DEPTH_COUNTS):
            self.assertIn(f"depth {depth}: {count} cells", self.build.stdout)

    def test_header_and_file_size(self):
        self.assertEqual(self.output.stat().st_size, PACKED_BYTES)
        with open(self.output, "rb") as handle:
            header = handle.read(40 + 8 * len(DEPTH_COUNTS))
        magic, classes, unseen_cost, cells, deepest, partial = struct.unpack_from("<8sIIQII", header)
        self.assertEqual(magic, b"LROP6661")
        self.assertEqual((classes, cells), (CLASSES, CELLS))
        self.assertEqual((deepest, partial, unseen_cost), (DEPTH, 1, DEPTH + 1))
        self.assertEqual(list(struct.unpack_from(f"<{len(DEPTH_COUNTS)}Q", header, 32)), DEPTH_COUNTS)

    def test_verify_accepts_the_table(self):
        completed = run("--verify", str(self.output), "--samples", "100000", "--seed", "3")
        self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)
        self.assertIn("goal cell value 1", completed.stdout)
        self.assertIn(f"depth {DEPTH}: 15406 raw states checked", completed.stdout)
        self.assertIn(" 0 failures", completed.stdout)

    def test_verify_rejects_a_corrupt_cell(self):
        corrupt = Path(self.directory.name) / "corrupt.bin"
        subprocess.run(["cp", "--sparse=always", str(self.output), str(corrupt)], check=True)
        with open(corrupt, "r+b") as handle:
            first = os.lseek(handle.fileno(), HEADER_BYTES, os.SEEK_DATA)
            handle.seek(first)
            data = handle.read(1 << 20)
            index = next(position for position, value in enumerate(data) if value)
            lane = next(lane for lane in range(4) if (data[index] >> (2 * lane)) & 3)
            value = (data[index] >> (2 * lane)) & 3
            # Move one seen cell to a different seen value.
            changed = data[index] & ~(3 << (2 * lane)) | ((value % 3 + 1) << (2 * lane))
            handle.seek(first + index)
            handle.write(bytes([changed]))
        completed = run("--verify", str(corrupt), "--samples", "1000", "--seed", "3")
        self.assertNotEqual(completed.returncode, 0, completed.stdout)
        self.assertIn("FAIL", completed.stdout)


if __name__ == "__main__":
    unittest.main()
