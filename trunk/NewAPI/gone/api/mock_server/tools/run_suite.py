#!/usr/bin/env python3
"""串行执行真实 API 用例，保留失败和未执行项；观察结果不算通过。"""
import argparse
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--case', action='append', type=Path, help='可重复指定；默认全部示例')
    parser.add_argument('--build', type=Path, default=ROOT/'build')
    parser.add_argument('--output', type=Path, default=ROOT/'runs'/f'suite-{os.getpid()}')
    parser.add_argument('--keep-going', action='store_true', help='某项失败后仍执行其余项')
    args = parser.parse_args()
    cases = args.case or sorted((ROOT/'config/cases').glob('*.json'))
    args.output.mkdir(parents=True, exist_ok=False)
    results = []
    failed = False
    for index, case in enumerate(cases):
        if failed and not args.keep_going:
            results.append(dict(case=str(case), status='not_run', reason='previous case failed'))
            continue
        directory = args.output/f'{index:02d}-{case.stem}'
        with (args.output/f'{index:02d}-console.log').open('w') as log:
            process = subprocess.run([str(args.build/'mock_check'), '--case', str(case), '--output', str(directory)], stdout=log, stderr=subprocess.STDOUT)
        try:
            result = json.loads((directory/'result.json').read_text())
            if result['outcome'] != process.returncode:
                raise ValueError('exit/report mismatch')
        except (OSError, ValueError, KeyError) as error:
            result = dict(outcome=2, reason=str(error))
        result['case_path'] = str(case)
        result['directory'] = str(directory)
        result.setdefault('status', 'passed' if result['outcome']==0 else 'observed' if result['outcome']==3 else 'failed')
        failed |= result['outcome'] not in (0, 3)
        results.append(result)
    outcome = 2 if failed else 3 if any(r['status']!='passed' for r in results) else 0
    report = dict(outcome=outcome, cases=results)
    (args.output/'suite-result.json').write_text(json.dumps(report, ensure_ascii=False, indent=2)+'\n')
    print(json.dumps(dict(outcome=outcome, report=str(args.output/'suite-result.json')), ensure_ascii=False))
    return outcome

if __name__ == '__main__':
    raise SystemExit(main())
