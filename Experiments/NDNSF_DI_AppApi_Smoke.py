#!/usr/bin/env python3
"""Qualify the installed native Python request API with the four-stage toy model."""

import argparse
import os
from pathlib import Path
import subprocess
import sys


def main():
    repo = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', type=Path,
                        default=os.environ.get('SPEC185_BUILD_DIR', repo / 'build'))
    parser.add_argument('--runtime-prefix', type=Path,
                        default=os.environ.get('NDNSF_TEST_RUNTIME_PREFIX'))
    parser.add_argument('--python-site', type=Path,
                        default=os.environ.get('NDNSF_TEST_PYTHON_SITE'))
    args = parser.parse_args()
    if args.runtime_prefix is None or args.python_site is None:
        parser.error('specify the installed candidate with --runtime-prefix and --python-site')

    build = args.build.resolve()
    prefix = args.runtime_prefix.resolve(strict=True)
    site = args.python_site.resolve(strict=True)
    driver = (build / 'di-prepared-process').resolve(strict=True)
    # The C++ selector owns the real request, independent token assertions,
    # candidate binding and bounded cleanup. The host Python client is a consumer.
    env = {**os.environ, 'SPEC185_REPO_ROOT': str(repo), 'SPEC185_BUILD_DIR': str(build),
           'NDNSF_TEST_RUNTIME_PREFIX': str(prefix), 'NDNSF_TEST_PYTHON_SITE': str(site),
           'NDNSF_TEST_PYTHON': os.environ.get('NDNSF_TEST_PYTHON', sys.executable),
           'LD_LIBRARY_PATH': str(prefix / 'lib')}
    result = subprocess.run([str(driver), '--run_test=DiProcess/InstalledHostFourStageStream',
                             '--report_level=short'], env=env)
    if result.returncode == 0:
        print('APP_API_NATIVE_TOY_OK')
    return result.returncode


if __name__ == '__main__':
    sys.exit(main())
