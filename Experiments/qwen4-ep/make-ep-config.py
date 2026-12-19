#!/usr/bin/env python3
"""Write the frozen Strata workload configuration for the Spec 285 EP measurements.

The benchmark driver (`benchmark.py`) consumes one JSON file with the candidate
`arguments`, the process `environment` and the frozen `reference`.  This generator
keeps that file reproducible: every path is supplied explicitly, and the reference
digest is recorded so a run can prove which frozen workload it used.

Usage:
  make-ep-config.py --strata BIN --pack DIR --trunk FILE --ple FILE \\
      --expert-profile FILE --reference FILE --output CONFIG.json
"""

import argparse
import hashlib
import json
from pathlib import Path



def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("strata", "pack", "trunk", "ple", "expert-profile", "reference", "output"):
        parser.add_argument("--" + name, required=True, type=Path)
    parser.add_argument("--expert-cache", type=int, default=3200)
    parser.add_argument("--max-context", type=int, default=8192)
    parser.add_argument("--vram-reserve-mib", type=int, default=1024)
    parser.add_argument("--cuda-lib-dir", action="append", dest="cuda_lib_dirs",
                        help="runtime library directory for the candidate (repeatable); "
                        "otherwise use the system loader search path")
    arguments = parser.parse_args()

    reference = arguments.reference.resolve(strict=True)
    configuration = {
        "arguments": [
            str(arguments.strata.resolve(strict=True)),
            "--pack", str(arguments.pack.resolve(strict=True)),
            "--native", str(arguments.trunk.resolve(strict=True)),
            "--native-dense-gguf", str(arguments.trunk.resolve(strict=True)),
            "--ple-gguf", str(arguments.ple.resolve(strict=True)),
            "--expert-profile", str(arguments.expert_profile.resolve(strict=True)),
            "--expert-cache", str(arguments.expert_cache),
            "--adapt-every", "2",
            "--pcie-frac", "1",
            "--deterministic",
            "--vram-reserve-mib", str(arguments.vram_reserve_mib),
            "--max-context", str(arguments.max_context),
            "--gpu", "0",
            "--kv", "fp16",
            "--prefill", "512",
            "--spec", "2",
            "--lookup-max-t", "0",
            "--suffix-draft", "0",
            "--serve",
            "--prompt-cache", "0",
            "--conversation-cache-slots", "0",
        ],
        "environment": {
            "STRATA_PREFILL_CPU_SHARE": "0",
            "STRATA_NO_ARENA_THP": "1",
            "STRATA_ARENA_PIN_GIB": "0",
        },
        "reference": str(reference),
        "referenceSha256": hashlib.sha256(reference.read_bytes()).hexdigest(),
    }
    if arguments.cuda_lib_dirs:
        directories = [Path(item).resolve(strict=True) for item in arguments.cuda_lib_dirs]
        if not all(item.is_dir() for item in directories):
            parser.error("--cuda-lib-dir requires a directory")
        configuration["environment"]["LD_LIBRARY_PATH"] = ":".join(map(str, directories))
    arguments.output.write_text(json.dumps(configuration, indent=1, sort_keys=True) + "\n")
    print(f"wrote {arguments.output}")


if __name__ == "__main__":
    main()
