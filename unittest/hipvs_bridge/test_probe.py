#!/usr/bin/env python3
"""Integration tests for the developer probe using an explicitly fake backend."""
import argparse
import importlib.util
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

parser = argparse.ArgumentParser()
parser.add_argument('--bridge', required=True)
parser.add_argument('--probe', required=True)
options, remaining = parser.parse_known_args()
sys.argv = [sys.argv[0]] + remaining
spec = importlib.util.spec_from_file_location('bridge_probe', options.probe)
probe = importlib.util.module_from_spec(spec)
spec.loader.exec_module(probe)


class ProbeContract(unittest.TestCase):
    def run_probe(self, output, *extra, host=True):
        command = [sys.executable, options.probe, '--bridge', options.bridge,
                   '--output', str(output), '--rows', '256', '--dim', '8', '--queries', '4']
        if host:
            command.append('--host-test')
        return subprocess.run(command + list(extra), capture_output=True, text=True, timeout=30)

    def test_layout_quality_and_explicit_host_label(self):
        with tempfile.TemporaryDirectory() as folder:
            output = Path(folder) / 'probe.json'
            result = self.run_probe(output)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            report = json.loads(output.read_text())
            self.assertEqual(report['mode'], 'host_contract')
            self.assertFalse(report['gpu_execution_observed'])
            self.assertFalse(report['formal_benchmark'])
            self.assertEqual(report['quality'], {'10': 1.0, '100': 1.0})
            self.assertEqual(len(report['cases']), 10)
            self.assertEqual(report['snapshot_roundtrip'], 'PASS')
            self.assertEqual(report['snapshot_reload']['stage'], 'snapshot_reload')
            self.assertEqual(report['snapshot_reload']['quality'], report['quality'])
            self.assertFalse(report['snapshot_reload']['gpu_execution_observed'])

    def test_baseline_configuration_and_quality_drop(self):
        with tempfile.TemporaryDirectory() as folder:
            baseline = Path(folder) / 'baseline.json'
            candidate = Path(folder) / 'candidate.json'
            self.assertEqual(self.run_probe(baseline).returncode, 0)
            result = self.run_probe(candidate, '--baseline-report', str(baseline))
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            report = json.loads(candidate.read_text())
            self.assertEqual(report['recall_drop_vs_baseline'], {'10': 0.0, '100': 0.0})
            mismatch = json.loads(baseline.read_text())
            mismatch['data_sha256'] = 'different dataset'
            baseline.write_text(json.dumps(mismatch))
            result = self.run_probe(candidate, '--baseline-report', str(baseline))
            self.assertNotEqual(result.returncode, 0)
            self.assertIn('configuration mismatch', json.loads(candidate.read_text())['error'])

    def test_compact_snapshot_and_legacy_baseline(self):
        with tempfile.TemporaryDirectory() as folder:
            baseline, output = Path(folder) / 'baseline.json', Path(folder) / 'compact.json'
            self.assertEqual(self.run_probe(baseline).returncode, 0)
            result = self.run_probe(output, '--snapshot-format', 'compact', '--baseline-report', str(baseline))
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            report = json.loads(output.read_text())
            self.assertEqual(report['snapshot_format'], 'compact')
            self.assertEqual(report['snapshot_bytes'], 32 + 256 * (8 + 8 * 4 + 128 * 4))
            self.assertEqual(report['snapshot_roundtrip'], 'PASS')
            self.assertEqual(report['snapshot_reload']['snapshot_format'], 'compact')
            self.assertEqual(report['quality'], report['snapshot_reload']['quality'])
            self.assertFalse(report['gpu_execution_observed'])

    def test_fake_backend_never_passes_gpu_mode(self):
        with tempfile.TemporaryDirectory() as folder:
            output = Path(folder) / 'probe.json'
            result = self.run_probe(output, host=False)
            self.assertNotEqual(result.returncode, 0)
            report = json.loads(output.read_text())
            self.assertEqual(report['status'], 'FAIL')
            self.assertFalse(report['gpu_execution_observed'])

    def test_quality_drop_boundary(self):
        report = {'data_sha256': 'fixture', 'rows': 256, 'dim': 8, 'queries': 4,
                  'ks': [10, 100], 'mode': 'host_contract', 'quality': {'10': 0.795, '100': 0.8}}
        baseline = dict(report, status='PASS', quality={'10': 0.8, '100': 0.8})
        probe.compare_quality(report, baseline)
        report['quality']['10'] = 0.794
        with self.assertRaises(ValueError):
            probe.compare_quality(report, baseline)

    def test_missing_snapshot_records_failure(self):
        with tempfile.TemporaryDirectory() as folder:
            output = Path(folder) / 'probe.json'
            result = self.run_probe(output, '--load-snapshot', str(Path(folder) / 'missing.snapshot'))
            self.assertNotEqual(result.returncode, 0)
            self.assertEqual(json.loads(output.read_text())['status'], 'FAIL')

    def test_missing_library_records_failure(self):
        with tempfile.TemporaryDirectory() as folder:
            output = Path(folder) / 'probe.json'
            result = self.run_probe(output, '--bridge', str(Path(folder) / 'missing.so'))
            self.assertNotEqual(result.returncode, 0)
            self.assertEqual(json.loads(output.read_text())['status'], 'FAIL')


if __name__ == '__main__':
    unittest.main()
