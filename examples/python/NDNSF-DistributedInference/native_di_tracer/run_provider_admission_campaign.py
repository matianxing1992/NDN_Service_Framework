#!/usr/bin/env python3
"""Compare NativeTracer Provider admission using installed workload deployments."""

import sys

from run_llm_full_network_campaign import main


if __name__ == '__main__':
    sys.exit(main(marker='NDNSF_DI_NATIVE_TRACER_ADMISSION_CAMPAIGN_OK'))
