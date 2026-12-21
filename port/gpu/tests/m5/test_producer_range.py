# SPDX-License-Identifier: GPL-2.0-or-later
import struct
import tempfile
import unittest
from pathlib import Path

from history import pieces
from range_report import interval, FIELDS


class ProducerRangeTests(unittest.TestCase):
    def row(self, mode):
        return dict.fromkeys(FIELDS,0) | dict(mode=mode,on=True,suffix_misses=0)

    def test_raw(self):
        try:
            from compression import zstd  # noqa: F401
        except ImportError:
            self.skipTest("same Python version as the archive reader required")
        with tempfile.TemporaryDirectory() as td:
            p = Path(td)/'pieces'
            p.write_bytes(b'TLGPCS1\n'+struct.pack('<QQII',1,2,4,4)+b'data')
            key = '%016x%016x' % (1,2)
            self.assertEqual(pieces(p,{key}),{key:b'data'})

    def test_audit(self):
        a = self.row(1)
        b = a | dict(completed=4,published=4,eligible=3,audits=3,candidate_pages=15)
        self.assertEqual(interval(a,b,1)['eligible'],3)
        for k,v in (('audits',2),('suffix_misses',1),('saved_pages',1),('on',False),('mode',0)):
            with self.assertRaises(ValueError):
                interval(a,b|{k:v},1)

    def test_use(self):
        a = self.row(2)
        b = a | dict(completed=4,published=4,eligible=3,saved_pages=10,candidate_pages=15)
        self.assertEqual(interval(a,b,2)['saved_pages'],10)
        for k,v in (('published',0),('eligible',0),('suffix_misses',1),('saved_pages',0),('saved_pages',16)):
            with self.assertRaises(ValueError):
                interval(a,b|{k:v},2)

    def test_baseline(self):
        a = self.row(0)
        b = a | dict(completed=3,pages=5250)
        self.assertEqual(interval(a,b,0)['completed'],3)
        with self.assertRaises(ValueError):
            interval(a,b|{'eligible':1},0)
