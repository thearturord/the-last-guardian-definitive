# SPDX-License-Identifier: GPL-2.0-or-later
import contextlib
import io
import json
from pathlib import Path
import tempfile
import unittest

import count_sources as cs


class Counts(unittest.TestCase):
    def run_survey(self,rows):
        with tempfile.TemporaryDirectory() as d:
            stats=Path(d)/'stats.json'
            stats.write_text(json.dumps({'vkb':{'compute':{'m4_plan':{'count_sources':rows}}}}))
            with contextlib.redirect_stdout(io.StringIO()):
                return cs.survey(stats)

    def test_require_each_program(self):
        rows={h:dict(samples=[[[2,1,1,64,0]+[65]*8,1]],total=1,missing=0,overflow=0)
              for h in cs.CONSTANT[:6]}
        self.assertEqual(self.run_survey(rows),0)
        first=cs.CONSTANT[0]
        rows[first]['samples'][0][0][0]=1
        self.assertTrue(self.run_survey(rows))
        rows[first]['samples']=[]
        self.assertTrue(self.run_survey(rows))
        del rows[first]
        self.assertTrue(self.run_survey(rows))
        self.assertTrue(self.run_survey({}))


if __name__=='__main__':
    unittest.main()
