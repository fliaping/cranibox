#!/usr/bin/env python3
"""Measure the standalone Linux node and its authenticated control center."""
import argparse
import datetime
import json
import hashlib
import os
from pathlib import Path
import platform
import statistics
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
from standalone_node import StandaloneNode


def process(pid):
    path = Path('/proc') / str(pid)
    status = dict(line.split(':', 1) for line in (path / 'status').read_text().splitlines() if ':' in line)
    stat = (path / 'stat').read_text().rsplit(') ', 1)[1].split()
    return {'pid': pid, 'comm': status['Name'].strip(), 'rss_kib': int(status.get('VmRSS', '0 kB').split()[0]),
            'ticks': int(stat[11]) + int(stat[12])}


def aggregate(pids):
    samples = []
    initial = [process(pid) for pid in sorted(pids)]
    started = time.monotonic()
    for _ in range(3):
        time.sleep(.3)
        samples.append([process(pid) for pid in sorted(pids)])
    elapsed = time.monotonic() - started
    return {'processes': samples[-1], 'process_count': len(pids),
            'median_total_rss_kib': statistics.median(sum(p['rss_kib'] for p in sample) for sample in samples),
            'cpu_percent': 100 * (sum(p['ticks'] for p in samples[-1]) - sum(p['ticks'] for p in initial)) / os.sysconf('SC_CLK_TCK') / elapsed,
            'sampling_seconds': round(elapsed, 3)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--report', required=True, type=Path)
    args = parser.parse_args()
    binary = Path(os.environ.get('CRANIBOX_BIN', ROOT / 'target/release/cranibox')).resolve()
    started = time.monotonic()
    node = StandaloneNode(binary)
    try:
        report = {
            'timestamp': datetime.datetime.now(datetime.timezone.utc).isoformat(),
            'platform': platform.platform(),
            'binary_bytes': binary.stat().st_size,
            'binary_sha256': hashlib.sha256(binary.read_bytes()).hexdigest(),
            'startup_seconds': round(time.monotonic() - started, 3),
            'html_bytes': len(node.html),
            'javascript_bytes': len(node.get('/web.js')),
            'css_bytes': len(node.get('/web.css')),
            'idle': aggregate({node.process.pid}),
        }
    finally:
        node.close()
    args.report.parent.mkdir(parents=True, exist_ok=True)
    args.report.write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps(report, indent=2))


if __name__ == '__main__':
    main()
