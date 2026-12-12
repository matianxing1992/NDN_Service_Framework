#!/usr/bin/env python3
"""Verify NativeTracer layout choices using installed native workload deployments."""

import argparse
import os
from pathlib import Path
import sys

from run_llm_full_network_campaign import native_cases, run_campaign


def main(argv=None, *, marker='NDNSF_DI_NATIVE_TRACER_LAYOUT_CAMPAIGN_OK'):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--case-manifest', required=True, type=Path)
    parser.add_argument('--out-root', required=True, type=Path)
    parser.add_argument('--timeout', type=float, default=1800)
    args = parser.parse_args(argv)
    if os.geteuid() != 0 or not 0 < args.timeout < float('inf'):
        parser.error('native MiniNDN requires its uid and a positive finite timeout')
    cases = list(native_cases(args.case_manifest.resolve(strict=True), require_assignments=True))
    out_root = args.out_root.resolve()
    rows = run_campaign(cases, out_root, args.timeout)
    if any(row['status'] != 'SUCCESS' for row in rows):
        return 1
    print(marker, out_root)
    return 0


if __name__ == '__main__':
    sys.exit(main())
