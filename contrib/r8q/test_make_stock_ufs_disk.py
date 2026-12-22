#!/usr/bin/env python3
"""Unit tests for make-stock-ufs-disk.py plan() (stage 80).

Run: python3 contrib/r8q/test_make_stock_ufs_disk.py
Synthetic PIT parts only; no stock images needed.
"""
import importlib.util
import os
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location(
    "make_stock_ufs_disk", os.path.join(HERE, "make-stock-ufs-disk.py"))
disk = importlib.util.module_from_spec(spec)
spec.loader.exec_module(disk)

PARTS = [dict(name="USERDATA", start=3116288, blocks=0, lun=0)]
MIN_UD = 16 * 2**30 // 4096


class TestPlan(unittest.TestCase):
    def test_profiles(self):
        expect_ud_gib = {32: 17.86, 64: 47.66,
                         128: 107.27, 256: 226.47}
        for gb, ud_gib in expect_ud_gib.items():
            total = gb * 10**9 // 4096
            slices, ud = disk.plan(total, PARTS, MIN_UD)
            self.assertEqual(sum(b for _, _, b in slices), total)
            self.assertEqual([lun for lun, _, _ in slices],
                             [0, 1, 2, 3])
            # Slices contiguous, LUN0 first, fixed LUNs exact.
            off = 0
            for _, o, b in slices:
                self.assertEqual(o, off)
                off += b
            self.assertEqual(slices[1][2], disk.BOOT_LUN_BLOCKS)
            self.assertEqual(slices[3][2], disk.LUN3_BLOCKS)
            self.assertAlmostEqual(ud * 4096 / 2**30, ud_gib,
                                   places=2)

    def test_too_small_refused(self):
        with self.assertRaises(SystemExit):
            disk.plan(16 * 10**9 // 4096, PARTS, MIN_UD)

    def test_exact_blocks_override_shape(self):
        slices, ud = disk.plan(7812500, PARTS, MIN_UD)
        self.assertEqual(slices[0], (0, 0, 7797811))
        self.assertEqual(ud, 7797811 - 3116288 - 5)


if __name__ == "__main__":
    unittest.main()
