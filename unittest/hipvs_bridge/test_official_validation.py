#!/usr/bin/env python3
"""Numerical-input and real-CSV-schema checks for the public validation tool."""
import csv
import importlib.util
import json
from pathlib import Path
import tempfile
import unittest

import h5py
import numpy as np

script = Path(__file__).resolve().parents[2] / 'docs/gpu-vector-index-hipvs-cuvs/validation/verify_official_sql.py'
spec = importlib.util.spec_from_file_location('official_validation', script)
validation = importlib.util.module_from_spec(spec)
spec.loader.exec_module(validation)


class ValidationContracts(unittest.TestCase):
    def test_fp32_input_identity_and_l2_truth(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            rng = np.random.default_rng(20261029)
            base = rng.normal(size=(350, 3)).astype(np.float32)
            base[0] = 0
            base[1] = np.asarray([.1, -0., 1e-39], dtype=np.float32)
            base[2] = np.asarray([65504., -70000., 1e-20], dtype=np.float32)
            queries = base[[1, 2, 15, 37, 49, 103, 207, 293]]
            source = root / 'fixture.hdf5'
            with h5py.File(source, 'w') as data:
                data['train'] = base
                data['test'] = queries
            validation.prepare({'datasets': [{'name': 'fixture', 'source': str(source),
                'rows': 300, 'queries': 8, 'dim': 3, 'exclude_zero': True,
                'recall_min': {'10': .95, '100': .95}}]}, root / 'prepared')
            prepared = root / 'prepared/fixture'
            ids = np.load(prepared / 'ids.npy')
            selected = np.load(prepared / 'base.npy')
            self.assertNotIn(0, ids)
            decoded = np.asarray([np.fromstring(line.split('\t')[1].strip()[1:-1], sep=',', dtype=np.float32)
                for line in (prepared / 'base.tsv').read_text().splitlines()])
            np.testing.assert_array_equal(decoded.view(np.uint32), selected.view(np.uint32))
            expected = []
            for query in queries:
                delta = selected.astype(np.float64) - query.astype(np.float64)
                distance = np.einsum('ij,ij->i', delta, delta)
                expected.append(ids[np.lexsort((ids, distance))[:100]])
            np.testing.assert_array_equal(np.load(prepared / 'truth.npy'), expected)
            meta = json.loads((prepared / 'meta.json').read_text())
            self.assertFalse(meta['official_hidden'])
            self.assertEqual(meta['fp32_decimal_significant_digits'], 9)

    def test_gpu_free_without_agent_and_conservative_peak(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            trace = root / 'profiler-initial'
            trace.mkdir()
            def write(name, fields, rows):
                with open(trace / name, 'w') as stream:
                    writer = csv.DictWriter(stream, fieldnames=fields)
                    writer.writeheader()
                    writer.writerows(rows)
            write('observer_agent_info.csv', ['Node_Id', 'Agent_Type'],
                  [{'Node_Id': '0', 'Agent_Type': 'CPU'}, {'Node_Id': '2', 'Agent_Type': 'GPU'}])
            write('observer_kernel_trace.csv', ['Kernel_Name'], [{'Kernel_Name':
                'cuvs::neighbors::nn_descent::detail::local_join_kernel<int>'}, {'Kernel_Name':
                'cuvs::neighbors::cagra::detail::multi_cta_search::search_kernel<int>'}])
            rows = []
            def event(operation, agent, size, address, start, end):
                rows.append(dict(Operation=operation, Agent_Id=agent, Allocation_Size=str(size),
                                 Address=address, Start_Timestamp=str(start), End_Timestamp=str(end)))
            event('MEMORY_ALLOCATION_ALLOCATE', 'Agent 0', 9999, '0x999', 0, 1)
            event('MEMORY_ALLOCATION_ALLOCATE', 'Agent 2', 100, '0x100', 1, 2)
            event('MEMORY_ALLOCATION_FREE', '', 0, '0x999', 2, 3)
            event('MEMORY_ALLOCATION_ALLOCATE', 'Agent 2', 300, '0x200', 3, 4)
            event('MEMORY_ALLOCATION_FREE', '', 0, '0x100', 3, 4)
            event('MEMORY_ALLOCATION_FREE', '', 0, '0x200', 5, 6)
            event('MEMORY_ALLOCATION_VMEM_ALLOCATE', 'Agent 2', 32, '0x300', 7, 8)
            write('observer_memory_allocation_trace.csv', list(rows[0]), rows)
            result = validation.profiler_summary(root)
            self.assertEqual(result['allocator_peak_bytes'], 400)
            self.assertEqual(result['allocator_events'], 5)
            self.assertEqual(result['build_kernels'], 1)
            self.assertEqual(result['search_kernels'], 1)
            self.assertEqual(result['unknown_allocation_operations'], [])


if __name__ == '__main__':
    unittest.main()
