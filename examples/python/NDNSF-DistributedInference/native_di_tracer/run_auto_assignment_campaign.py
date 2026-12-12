#!/usr/bin/env python3
"""Verify the assignments made by native dynamic placement."""

import sys

from run_layout_campaign import main


if __name__ == '__main__':
    sys.exit(main(marker='NDNSF_DI_NATIVE_TRACER_AUTO_ASSIGNMENT_CAMPAIGN_OK'))
