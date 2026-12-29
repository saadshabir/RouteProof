#!/usr/bin/env python3
"""Protect the checked demo and Linux acceptance evidence contracts."""
import copy
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools'))
sys.path.insert(0, str(ROOT / 'tools/linux'))
from demo import check_result, run
from check_acceptance import memory_evidence, same_implementation
import verify_checkout

BINARY = Path(sys.argv.pop(1)).resolve()


class WorkflowTests(unittest.TestCase):
    def test_assertion_based_checks_refuse_optimized_python(self):
        for script in ('tools/input/validate_regressions.py', 'tests/installation/check_install.py',
                       'tests/integration/check_comparisons.py', 'tests/reference/check_routing.py',
                       'tests/reference/check_replay.py', 'tests/reference/check_single_failures.py',
                       'tests/reference/check_operator.py'):
            with self.subTest(script=script):
                result = subprocess.run([sys.executable, '-O', str(ROOT / script)],
                                        capture_output=True, text=True, timeout=10)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn('PYTHONOPTIMIZE', result.stderr)

    def test_checkout_test_parallelism(self):
        parallel = verify_checkout.ctest_parallel_args
        self.assertEqual(parallel('host-release', 1, {}), ['--parallel', '1'])
        self.assertEqual(parallel('gcc-debug', 8, {}), ['--parallel', '4'])
        self.assertEqual(parallel('clang-debug', 4, {'CTEST_PARALLEL_LEVEL': '2'}), [])
        self.assertEqual(parallel('host-sanitizers', 4, {}), [])

    def test_dependency_cache_rejects_a_checkout_matching_a_moved_tag(self):
        with tempfile.TemporaryDirectory() as name:
            tmp = Path(name)
            source = tmp / 'source'
            source.mkdir()
            args = SimpleNamespace(source=source, out=tmp / 'verification', dependency_cache=tmp / 'cache',
                                   gcc_cxx=None, clang_cxx=None, sanitizers=False, jobs=1)

            def git_output(argv, **_kwargs):
                # Both HEAD and a moved local release tag resolve to the same
                # unreviewed commit. A clean tree alone must not authorize it.
                return '' if 'status' in argv else 'f' * 40 + '\n'

            with mock.patch.object(verify_checkout.subprocess, 'check_output', side_effect=git_output), \
                    mock.patch.object(verify_checkout.subprocess, 'run') as command, \
                    mock.patch.object(verify_checkout.platform, 'platform', return_value='test-host'):
                self.assertEqual(verify_checkout.verify(args), 3)
                command.assert_not_called()
            report = json.loads((args.out / 'verification.json').read_text())
            self.assertIn('match pinned commit', report['reason'])
            self.assertNotIn('reused_dependencies', report)

    def test_linux_gate_rejects_unrelated_lab_and_memory_builds(self):
        files = {name: 'a' * 64 for name in ('CMakeLists.txt', 'CMakePresets.json', 'app/main.cpp')}
        manifest = {'host': {'source_revision': '1' * 40, 'binary_sha256': 'b' * 64,
                             'source_inputs': {'files': files}}}
        lab = {'git_revision': '1' * 40, 'binary_sha256': 'b' * 64, 'source_hashes': files.copy()}
        same_implementation(manifest, {'cells': [{'manifest': lab}]})
        for mutation in ('revision', 'binary', 'input', 'unrelated-inputs'):
            changed = copy.deepcopy(lab)
            if mutation == 'revision':
                changed['git_revision'] = '2' * 40
            elif mutation == 'binary':
                changed['binary_sha256'] = 'c' * 64
            elif mutation == 'input':
                changed['source_hashes']['app/main.cpp'] = 'd' * 64
            else:
                changed['source_hashes'] = {'other.cpp': 'a' * 64}
            with self.subTest(mutation=mutation), self.assertRaisesRegex(ValueError, 'same source and binary'):
                same_implementation(manifest, {'cells': [{'manifest': changed}]})

    def test_linux_memory_gate_rejects_native_or_missing_samples(self):
        # A recorded native run must never close the Linux memory gate.
        manifest = {'host': {'os_kernel': 'macOS-test'}}
        with self.assertRaisesRegex(ValueError, 'Linux host'):
            memory_evidence(manifest, {'cells': []})
        manifest['host']['os_kernel'] = 'Linux-test'
        expected, = json.loads((ROOT / 'benchmarks/profiles/sparse-small.json').read_text())['cells']
        cell = {'id': expected['id'], 'config': expected.copy(), 'dimensions': {'routers': 16},
                'status': 'complete', 'samples': []}
        summary = {'cells': [cell]}
        with self.assertRaisesRegex(ValueError, 'five distinct repetitions'):
            memory_evidence(manifest, summary)
        for field, value in [('routers', 4), ('seed', expected['seed'] + 1)]:
            cell['config'] = {**expected, field: value}
            cell['dimensions']['routers'] = cell['config']['routers']
            with self.assertRaisesRegex(ValueError, 'frozen profile'):
                memory_evidence(manifest, summary)

    def test_demo_checks_failures_restoration_and_repeat_bytes(self):
        with tempfile.TemporaryDirectory() as name:
            out = Path(name) / 'diamond'
            report = run(BINARY, out)
            self.assertEqual(report['status'], 'pass')
            result = json.loads((out / 'first/result.json').read_text())
            for edit in (lambda x: x.update(status='pass'),
                         lambda x: x['assertions'][2].update(status='pass'),
                         lambda x: x['snapshots'][-1]['administratively_up_links'].append('cd'),
                         lambda x: x['snapshots'][0]['routes'][0]['next_hops'].pop()):
                bad = copy.deepcopy(result)
                edit(bad)
                with self.assertRaises(ValueError):
                    check_result(bad)


if __name__ == '__main__':
    unittest.main()
