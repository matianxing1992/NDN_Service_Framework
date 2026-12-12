#!/usr/bin/env python3
"""NDNSF-DI user for the Qwen GGUF + llama-server example."""

from __future__ import annotations

import argparse
import csv
import json
from pathlib import Path
import time

from ndnsf_distributed_inference.adapters.llama.runtime import (
    decode_chat_tensor,
    decode_openai_chat_response,
    encode_chat_tensor,
    encode_openai_chat_request,
)


def main(argv=None) -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--config", type=Path, help="native GGUF chat requester JSON")
    parser.add_argument("--prompt", default="Say hello from NDNSF-DI in one short sentence.")
    parser.add_argument("--system", default="You are a concise assistant.")
    parser.add_argument("--model", help="model alias, defaults to the configured model")
    parser.add_argument("--max-tokens", type=int, default=64)
    parser.add_argument("--temperature", type=float, default=0.2)
    parser.add_argument("--ack-timeout-ms", type=int)
    parser.add_argument("--timeout-ms", type=int)
    parser.add_argument("--requests", type=int, default=1,
                        help="Number of measured requests using one prepared model")
    parser.add_argument("--duration-s", type=float, default=0.0,
                        help="Measured duration; overrides --requests when positive")
    parser.add_argument("--interval-ms", type=float, default=0.0,
                        help="Minimum interval between request start times")
    parser.add_argument("--csv", default="",
                        help="Optional CSV path for per-request timing rows")
    parser.add_argument("--quiet-per-request", action="store_true",
                        help="Write per-request timing only to CSV")
    parser.add_argument("--dry-run", action="store_true")
    args = parser.parse_args(argv)

    configuration = None
    if args.config:
        configuration = json.loads(args.config.read_bytes())
        if configuration.get("schema") != "ndnsf-di-native-requester-v1":
            parser.error("--config must name a native requester JSON file")
        model_spec = configuration["catalog"]["model"]
        if model_spec["adapter"]["name"] != "gguf-llama-chat":
            parser.error("--config must prepare the gguf-llama-chat adapter")
        model_alias = model_spec["model_name"]
        if args.model is not None and args.model != model_alias:
            parser.error("--model must match the model in --config")
    elif args.dry_run:
        model_alias = args.model or "qwen2.5-0.5b"
    else:
        parser.error("--config is required for inference")

    payload = encode_openai_chat_request(args.prompt, model=model_alias, system=args.system,
                                         max_tokens=args.max_tokens, temperature=args.temperature)

    if args.dry_run:
        print("LLAMA_SERVER_USER_DRY_RUN", payload.decode("utf-8"))
        return 0

    from ndnsf_distributed_inference import api

    request = configuration["request"]
    runtime_config = api.RuntimeConfig()
    runtime_config.native_config_path = str(args.config.resolve())
    options = api.RequestOptions()
    options.timeout_s = (args.timeout_ms if args.timeout_ms is not None else
                         request.get("timeout_ms", 60000)) / 1000
    options.ack_timeout_s = (args.ack_timeout_ms if args.ack_timeout_ms is not None else
                             request.get("ack_timeout_ms", 5000)) / 1000
    options.provider_names = request.get("provider_names", [])
    if "preferred_providers_by_role" in request:
        options.preferred_providers_by_role = request["preferred_providers_by_role"]
    value = api.Input.inline_bytes(list(encode_chat_tensor("chat_request", payload)), [])
    rows = []
    csv_file = None
    writer = None
    if args.csv:
        csv_path = Path(args.csv)
        csv_path.parent.mkdir(parents=True, exist_ok=True)
        csv_file = csv_path.open("w", newline="", encoding="utf-8")
        writer = csv.DictWriter(
            csv_file,
            fieldnames=[
                "index", "elapsed_ms", "provider_prompt_ms",
                "provider_predicted_ms", "provider_total_ms",
                "prompt_n", "predicted_n",
            ],
        )
        writer.writeheader()
    index = 0
    runtime = None
    try:
        runtime = api.Runtime.open(runtime_config)
        user = runtime.user()
        model = user.prepare()
        deadline = time.perf_counter() + args.duration_s if args.duration_s > 0 else None
        while True:
            if deadline is not None:
                if time.perf_counter() >= deadline and index > 0:
                    break
            elif index >= max(1, int(args.requests)):
                break
            start = time.perf_counter()
            handle = user.request(model, value, options=options)
            result = handle.result()
            elapsed_ms = (time.perf_counter() - start) * 1000.0
            response = decode_openai_chat_response(
                decode_chat_tensor(bytes(result.payload), "chat_response", 8 << 20))
            timings = response.get("timings", {}) if isinstance(response, dict) else {}
            provider_prompt_ms = float(timings.get("prompt_ms") or 0.0)
            provider_predicted_ms = float(timings.get("predicted_ms") or 0.0)
            row = {
                "index": index,
                "elapsed_ms": f"{elapsed_ms:.3f}",
                "provider_prompt_ms": f"{provider_prompt_ms:.3f}",
                "provider_predicted_ms": f"{provider_predicted_ms:.3f}",
                "provider_total_ms": f"{provider_prompt_ms + provider_predicted_ms:.3f}",
                "prompt_n": timings.get("prompt_n", ""),
                "predicted_n": timings.get("predicted_n", ""),
            }
            rows.append(row)
            if writer is not None:
                writer.writerow(row)
                csv_file.flush()
            if not args.quiet_per_request:
                print(
                    "LLAMA_SERVER_USER_TIMING",
                    f"index={index}",
                    f"request_id={handle.id}",
                    f"elapsed_ms={elapsed_ms:.2f}",
                    f"provider_prompt_ms={provider_prompt_ms:.2f}",
                    f"provider_predicted_ms={provider_predicted_ms:.2f}",
                    flush=True,
                )
            if index == 0:
                print("LLAMA_SERVER_USER_RESPONSE", json.dumps(response, sort_keys=True))
            index += 1
            if args.interval_ms > 0:
                elapsed_since_start_ms = (time.perf_counter() - start) * 1000.0
                sleep_ms = float(args.interval_ms) - elapsed_since_start_ms
                if sleep_ms > 0:
                    time.sleep(sleep_ms / 1000.0)
    except BaseException:
        if runtime is not None:
            runtime.close()
            runtime.drain(timeout_s=6)
        raise
    else:
        runtime.close()
        if not runtime.drain(timeout_s=6):
            raise RuntimeError("native requester did not drain")
    finally:
        if csv_file is not None:
            csv_file.close()
    if not rows:
        raise RuntimeError("no llama-server requests were measured")
    elapsed_values = [float(row["elapsed_ms"]) for row in rows]
    provider_values = [float(row["provider_total_ms"]) for row in rows]
    print(
        "LLAMA_SERVER_USER_SUMMARY",
        f"count={len(rows)}",
        f"elapsed_avg_ms={sum(elapsed_values) / len(elapsed_values):.2f}",
        f"elapsed_min_ms={min(elapsed_values):.2f}",
        f"elapsed_max_ms={max(elapsed_values):.2f}",
        f"provider_avg_ms={sum(provider_values) / len(provider_values):.2f}",
        flush=True,
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
