#!/usr/bin/env python3
"""Verify an open-loop MiniNDN RPC cohort from its run artifacts."""
import argparse, csv, json, sys
from decimal import Decimal, InvalidOperation, ROUND_HALF_UP
from pathlib import Path

LINE = ("sent issued_in_window completed_in_window issued_during_warmup issued_during_drain "
        "measurement_window_s success timeout admission_control_rejects user_delayed_publications "
        "remaining_outstanding target_rps warmup_s avg_ms p95_ms p99_ms").split()
COLS = ("request_id", "success", "latency_ms", "response_payload")
INTS = LINE[0:5] + ["success", "timeout", "admission_control_rejects", "user_delayed_publications", "remaining_outstanding"]

def chk(ok, msg):
    if not ok:
        raise ValueError(msg)

def dec(value, name):
    try: result = Decimal(str(value))
    except (InvalidOperation, ValueError) as exc: raise ValueError(f"invalid {name}: {value!r}") from exc
    chk(result.is_finite(), f"non-finite {name}: {value!r}")
    return result

def integer(value, name):
    result = dec(value, name)
    chk(result == result.to_integral_value(), f"{name} not integer: {value!r}")
    return int(result)

def summary_fields(path):
    lines = [x for x in path.read_text(errors="replace").splitlines() if "OPEN_LOOP_SUMMARY" in x]
    chk(len(lines) == 1, f"user.log: one OPEN_LOOP_SUMMARY required, found {len(lines)}")
    fields = dict(t.partition("=")[::2] for t in lines[0].split("OPEN_LOOP_SUMMARY", 1)[1].split() if "=" in t)
    missing = [key for key in LINE if key not in fields]
    chk(not missing, f"OPEN_LOOP_SUMMARY missing {missing}")
    return fields

def csv_rows(path):
    with path.open(newline="") as stream:
        reader = csv.DictReader(stream)
        missing = [key for key in COLS if key not in (reader.fieldnames or [])]
        chk(not missing, f"{path.name} missing {missing}")
        return list(reader)

def pctl(values, percent):
    ordered = sorted(values)
    return ordered[max(0, min((percent * len(ordered) + 99) // 100 - 1, len(ordered) - 1))]

def check_run(run, provider, complete):
    for name in ("user.log", "summary.json", "app_user_requests.csv"):
        chk((run / name).is_file(), f"missing {name}")
    f = summary_fields(run / "user.log")
    summary = json.loads((run / "summary.json").read_text(), parse_float=Decimal)
    chk(isinstance(summary, dict), "summary.json: expected object")
    window = summary.get("measurement_window")
    chk(isinstance(window, dict), "summary.json: missing measurement_window object")
    rows = csv_rows(run / "app_user_requests.csv")
    ids = [row["request_id"] for row in rows]
    chk(all(ids) and len(ids) == len(set(ids)), "app_user_requests.csv: empty or duplicate request_id")
    chk(all(row["success"] in ("0", "1") for row in rows), "app_user_requests.csv: success not 0/1")
    ok_rows = [row for row in rows if row["success"] == "1"]
    expected = f"HELLO_FROM_{provider}"
    bad = [row["request_id"] for row in ok_rows if row["response_payload"] != expected]
    chk(not bad, f"successful payload != {expected!r} for {len(bad)} row(s); first={bad[:1]}")
    n = {key: integer(f[key], key) for key in INTS}
    chk(all(value >= 0 for value in n.values()), "negative accounting counter")
    sent, warm, measured, drain = n["sent"], n["issued_during_warmup"], n["issued_in_window"], n["issued_during_drain"]
    completed, timeout, rejects = n["completed_in_window"], n["timeout"], n["admission_control_rejects"]
    delayed, pending, success = n["user_delayed_publications"], n["remaining_outstanding"], n["success"]
    chk(summary.get("admission_control_rejects") == rejects, "admission rejection counts disagree")
    chk(len(rows) == measured, f"raw rows {len(rows)} != issued_in_window {measured}")
    for key, value in (("issued_count", measured), ("completed_count", completed)):
        chk(window.get(key) == value, f"summary.json {key} {window.get(key)} != {value}")
    for key, value in (("sent_count", sent), ("timeout_count", timeout), ("pending_at_shutdown", pending)):
        chk(summary.get(key) == value, f"summary.json {key} {summary.get(key)} != {value}")
    for key, value in (("timed_out_count", timeout), ("total_successful_responses", len(ok_rows))):
        if key in summary: chk(summary[key] == value, f"summary.json {key} {summary[key]} != {value}")
    failed = len(rows) - len(ok_rows)
    chk(timeout == failed, f"measured timeout {timeout} != failed raw rows {failed}")
    chk(success == len(ok_rows), f"summary success {success} != raw successes {len(ok_rows)}")
    chk(sent == warm + measured + drain, f"sent {sent} != warmup {warm} + measured {measured} + drain {drain}")
    nominal = dec(f["target_rps"], "target_rps") * (dec(f["warmup_s"], "warmup_s") + dec(f["measurement_window_s"], "measurement_window_s"))
    offered = Decimal(sent) + Decimal(rejects) + Decimal(delayed)
    chk(nominal == offered, f"nominal {nominal} != sent+rejects+delayed {offered}")
    raw = [row["latency_ms"] for row in ok_rows]
    chk(raw, "no successful latency_ms samples")
    values = [dec(value, "latency_ms") for value in raw]
    chk(all(value >= 0 for value in values), "negative latency_ms")
    precision = min(max(len(x.split(".", 1)[1]) if "." in x else 0 for x in raw), max(len(f[k].split(".", 1)[1]) if "." in f[k] else 0 for k in ("avg_ms", "p95_ms", "p99_ms")))
    tolerance = Decimal(1).scaleb(-precision)
    mean = sum(values, Decimal(0)) / Decimal(len(values))
    p95, p99 = pctl(values, 95), pctl(values, 99)
    shown = {name: str(value.quantize(tolerance, rounding=ROUND_HALF_UP)) for name, value in (("mean", mean), ("p95", p95), ("p99", p99))}
    for label, actual, key in (("mean", mean, "avg_ms"), ("p95", p95, "p95_ms"), ("p99", p99, "p99_ms")):
        chk(abs(actual - dec(f[key], key)) <= tolerance, f"{label} {shown[label]} vs OPEN_LOOP_SUMMARY {key}={f[key]} > {tolerance}")
    for label, actual, key in (("mean", mean, "average_latency_ms"), ("p95", p95, "p95_latency_ms"), ("p99", p99, "p99_latency_ms")):
        if key in summary:
            chk(abs(actual - dec(summary[key], key)) <= tolerance, f"{label} {shown[label]} vs summary.json {key}={summary[key]} > {tolerance}")
    if complete:
        for name, value in (("timeout", timeout), ("rejects", rejects), ("delayed", delayed), ("pending", pending)):
            chk(value == 0, f"require-complete: {name} {value} != 0")
        chk(len(ok_rows) == measured, "require-complete: incomplete successful cohort")
        expected_measured = dec(f["target_rps"], "target_rps") * dec(f["measurement_window_s"], "measurement_window_s")
        chk(expected_measured == measured and measured > 0, "require-complete: offered measured cohort is incomplete")
        chk(drain == 0, "require-complete: requests issued during drain")
        chk(summary.get("completed_count") == measured, "require-complete: completed_count != issued")
    return {"run": str(run), "status": "PASS", "issued": measured, "success": len(ok_rows),
            "timeout": timeout, "completed": completed, "pending": pending, "rejects": rejects,
            "delayed": delayed, "sent": sent, "warmup": warm, "drain": drain,
            "mean_ms": shown["mean"], "p95_ms": shown["p95"], "p99_ms": shown["p99"],
            "csv_precision_decimals": precision,
            "percentile_method": "nearest-rank ceil(p/100*n)-1 on sorted successful latency_ms",
            "require_complete": complete}

def evaluate(run, provider, complete):
    try: return check_run(run, provider, complete)
    except Exception as exc: return {"run": str(run), "status": "FAIL", "error": f"{type(exc).__name__}: {exc}"}

def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__); p.add_argument("runs", nargs="+", type=Path)
    p.add_argument("--expected-provider", default="A"); p.add_argument("--require-complete", action="store_true")
    p.add_argument("--receipt", type=Path); args = p.parse_args(argv)
    results = [evaluate(run, args.expected_provider.strip(), args.require_complete) for run in args.runs]
    for result in results:
        print(json.dumps(result, sort_keys=True))
        if result["status"] != "PASS":
            print(f"FAIL {result['run']}: {result['error']}", file=sys.stderr)
    passed = all(result["status"] == "PASS" for result in results)
    if args.receipt:
        try: args.receipt.write_text(json.dumps({"ok": passed, "runs": results}, indent=2, sort_keys=True) + "\n")
        except OSError as exc:
            print(f"FAIL receipt {args.receipt}: {exc}", file=sys.stderr); return 1
    return 0 if passed else 1

if __name__ == "__main__":
    sys.exit(main())
