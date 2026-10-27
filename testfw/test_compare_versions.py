#!/usr/bin/env python3
"""Check the comparison's scoring independently of recovery code."""
from pathlib import Path
import random
import tempfile
import unittest
from compare_versions import evaluate, truth


class Scoring(unittest.TestCase):
    def test_exact_embedded_partial_and_miss_are_distinct(self):
        with tempfile.TemporaryDirectory() as temp:
            root=Path(temp); out=root/'out'; (out/'files').mkdir(parents=True)
            rng=random.Random(22)
            records=[]
            for name in ['exact','embedded','partial','miss']:
                source=root/name; source.write_bytes(rng.randbytes(4096))
                records.append(truth(source,root/'originals'/name,name))
            (out/'files'/'one').write_bytes(Path(records[0]['original']).read_bytes())
            (out/'files'/'two').write_bytes(b'prefix'+Path(records[1]['original']).read_bytes()+b'padding')
            (out/'files'/'three').write_bytes(b'-'.join(bytes.fromhex(p) for p in records[2]['fingerprints'][:2]))
            result=evaluate(out,records)
            self.assertEqual([r['result'] for r in result['files']],
                             ['EXACT','EMBEDDED_FULL','PARTIAL','MISS'])

    def test_zero_file_requires_inode_attribution_and_bad_candidate_is_visible(self):
        with tempfile.TemporaryDirectory() as temp:
            root=Path(temp); out=root/'out'; (out/'files').mkdir(parents=True)
            source=root/'zero'; source.write_bytes(bytes(4096))
            record=truth(source,root/'originals'/'zero','zero')
            (out/'files'/'999999_high.recovered').write_bytes(bytes(4096))
            self.assertEqual(evaluate(out,[record])['files'][0]['result'],'MISS')
            p=out/'files'/f'{record["ino"]}_high.recovered'
            p.write_bytes(bytes(4096))
            self.assertEqual(evaluate(out,[record])['files'][0]['result'],'EXACT')
            p.write_bytes(b'wrong'*100)
            result=evaluate(out,[record])
            self.assertEqual(result['associated_nonmatching_candidates'],1)
            self.assertEqual(result['files'][0]['result'],'MISS')


if __name__=='__main__': unittest.main()
