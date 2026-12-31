#!/usr/bin/env python3
"""Run two independently authorized native requesters against three toy chat replicas."""

import argparse
import os
from pathlib import Path
import re
import runpy
import signal
import sys
import time

HERE = Path(__file__).resolve().parent
PROVIDERS = {"provider": "provider0", "provider2": "provider1", "provider3": "provider2"}


def events(path):
    rows = []
    text = path.read_text(errors="replace")
    boot, = re.findall(r"NDNSF_DI_PROVIDER_BOOT_READY provider=\S+ providerBootId=(\S+)", text)
    for line in text.splitlines():
        if "event=EXCLUSIVE_ACK_" in line:
            row = dict(re.findall(r"(\w+)=([^ ]+)", line))
            row["providerBootId"] = boot
            rows.append(row)
    return rows


def check(value, reason):
    if not value:
        raise RuntimeError(reason)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--prefix", required=True, type=Path)
    parser.add_argument("--output-dir", required=True, type=Path)
    scenario = parser.add_mutually_exclusive_group()
    scenario.add_argument("--interrupt", choices=("cancel", "disappear", "reject"))
    scenario.add_argument("--race", choices=("forward", "reverse"))
    scenario.add_argument("--immediate", action="store_true")
    scenario.add_argument("--late", action="store_true")
    args = parser.parse_args()
    os.umask(0o077)
    output = args.output_dir.resolve()
    output.mkdir()
    work = output / "work"
    work.mkdir()
    prefix = args.prefix.resolve(strict=True)
    chat = runpy.run_path(str(HERE / "run-spec236-llama-chat.py"))
    folder = runpy.run_path(str(HERE / "run-spec282-gguf-folder.py"))
    receipt = {"status": "UNQUALIFIED", "boundary": "preparation",
               "interrupt": args.interrupt, "race": args.race,
               "immediate": args.immediate, "late": args.late}
    try:
        cases = [chat["ChatRound"](label, chat["MODELS"][0], requester=user,
                                   excluded_offer=("provider2" if label == "overlap" and
                                                   args.interrupt == "reject" else ""),
                                   provider_roster=tuple(PROVIDERS))
                 for label, user in (("first", "user"), ("overlap", "contender"),
                                     ("recovery", "user"))]
        profile, caches, rounds, expected, _, _, wait = chat["prepare_run"](
            work, output, prefix, folder, False, False, True, cases,
            extra_requesters={"contender": "other"}, whole_providers=PROVIDERS)
        topology = work / "star.conf"
        leaves = ["requester", "other", *PROVIDERS.values()]
        topology.write_text("[nodes]\nrouter: _\n" + "".join(f"{n}: _\n" for n in leaves) +
                            "[links]\n" + "".join(f"{n}:router delay=0.05ms bw=1000\n" for n in leaves))
        for env in profile["environments"].values():
            env["NDNSF_CONTROL_TIMING"] = "1"
            env["NDNSF_TIMELINE_TRACE_SAMPLE_RATE"] = "1"
            env["NDNSF_SELECTION_STATUS_TRACE"] = "1"
        for actor in PROVIDERS:
            profile["commands"][actor].extend(["--workers", "1"])
        receipt["digests"] = {name: folder["sha"](path.read_bytes()) for name, path in [
            ("topology", topology), ("policy", work / "controller/policy.conf"),
            ("authorityConfig", profile["authority"]), ("core", prefix / "lib/libndn-service-framework.so"),
            *((key, prefix / folder["PATHS"][key]) for key in
              ("library", "requester", "provider", "controller", "authority")),
            *((r["label"], r["config"]) for r in rounds)]}
        material = caches[0]["directory"].name
        roots = {a: work / a / "gguf" / material for a in PROVIDERS}
        for root in roots.values():
            (root / "model.release-gate").write_text(str(root / "ready"))

        def exercise(ndn, start, processes):
            def launch(row):
                receipt["boundary"] = row["label"]
                return start(row["requester"], row["label"], row["command"])[0]

            def finish(child, row):
                code = child.wait(timeout=75)
                check(code == 0, f"{row['label']} exited {code}")
                check(row["result"].read_bytes() == expected[row["label"]], "wrong chat result")

            if args.race:
                start_order = rounds[:2] if args.race == "forward" else rounds[1::-1]
                pair = [(row, launch(row)) for row in start_order]
                try:
                    for actor in PROVIDERS:
                        wait(processes[actor], output / (actor + ".log"),
                             "event=EXCLUSIVE_ACK_BUSY", 10)
                finally:
                    for root in roots.values():
                        (root / "ready").touch()
                for row, child in pair:
                    if child.wait(timeout=65) == 0:
                        finish(child, row)
                    else:
                        check(not row["result"].exists(), "unexpected output despite failure")
                finish(launch(rounds[2]), rounds[2])
                return

            if args.late:
                delayed = processes["provider3"]
                delayed.send_signal(signal.SIGSTOP)
                try:
                    first = launch(rounds[0])
                    wait(first, output / "first.log", "NDNSF_DI_NATIVE_ACK_CLOSED", 12)
                finally:
                    delayed.send_signal(signal.SIGCONT)
                wait(delayed, output / "provider3.log", "event=EXCLUSIVE_ACK_NOT_SELECTED", 7)
            else:
                first = launch(rounds[0])
            until = time.monotonic() + 60
            while not any((root / "model.requests").exists() for root in roots.values()):
                check(first.poll() is None and time.monotonic() < until, "first dispatch failed")
                time.sleep(0.025)
            active, = [a for a, root in roots.items() if (root / "model.requests").exists()]
            receipt["active"] = active
            try:
                for actor, root in roots.items():
                    if actor != active:
                        (root / "ready").touch()
                if not args.immediate:
                    time.sleep(5.1)
                second = launch(rounds[1])
                wait(processes[active], output / (active + ".log"), "event=EXCLUSIVE_ACK_BUSY", 9)
                if args.interrupt:
                    # Only the contender is stopped. Its two authenticated offers
                    # must have arrived while the first replica is still busy.
                    until = time.monotonic() + 2
                    while (output / "overlap.log").read_text().count("event=ACK_MATCHED ") < 2:
                        check(time.monotonic() < until, "partial offer set not received")
                        time.sleep(0.01)
                    if args.interrupt == "disappear":
                        second.send_signal(signal.SIGSTOP)
                        try:
                            for actor in roots:
                                if actor != active:
                                    wait(processes[actor], output / (actor + ".log"),
                                         "event=EXCLUSIVE_ACK_EXPIRED", timeout=6)
                            second.terminate()
                        finally:
                            second.send_signal(signal.SIGCONT)
                    elif args.interrupt == "cancel":
                        second.terminate()
                    check(second.wait(timeout=8) in (1, 130), "contender not cancelled")
                    check(not rounds[1]["result"].exists(), "partial result after cancellation")
                    if args.interrupt == "reject":
                        check("DI_NATIVE_OFFER_REJECTED" in (output / "overlap.log").read_text(),
                              "did not reach native admission failure")
            finally:
                (roots[active] / "ready").touch()
            finish(first, rounds[0])
            if not args.interrupt:
                finish(second, rounds[1])
            finish(launch(rounds[2]), rounds[2])

        startup = [(a, mark, profile["commands"][a], 60) for a, mark in [
            ("controller", "ServiceController started"), ("authority", "NATIVE_GRANT_AUTHORITY_READY"),
            *((a, "NDNSF_DI_NATIVE_PROVIDER_READY") for a in PROVIDERS)]]
        sys.argv = sys.argv[:1]
        folder["run_minindn_sessions"](
            argparse.ArgumentParser(), output, work, profile["environments"], receipt,
            actors=profile["actors"], topology=topology, startup=startup,
            wait_marker=wait, cancel=exercise, nfd_face_protocol="udp")
        receipt["boundary"] = "decision validation"
        for row in receipt["cleanup"]:
            allowed = (0,)
            if args.interrupt and row["actor"] == "overlap":
                allowed = (1, 130)
            if args.race and row["actor"] in ("first", "overlap"):
                allowed = (0, 1)
            check(row["exit"] in allowed and not row["forced"], "cleanup")
        counts = {}
        for actor in PROVIDERS:
            rows = events(output / (actor + ".log"))
            for row in rows:
                counts.setdefault(row["requestId"], {}).setdefault(actor, []).append(row)
        receipt["events"] = counts
        check(len(counts) == 3, "incorrect number of requests")
        groups = sorted(counts.values(), key=lambda group:
                        min(int(r[0]["steady_us"]) for r in group.values()))
        if args.immediate:
            for actor in PROVIDERS:
                if actor != receipt["active"]:
                    old, new = groups[0][actor], groups[1][actor]
                    check(old[1]["event"] == "EXCLUSIVE_ACK_NOT_SELECTED" and
                          new[0]["event"] == "EXCLUSIVE_ACK_OFFERED" and
                          int(old[1]["steady_us"]) <= int(new[0]["steady_us"]) <
                          int(old[0]["steady_us"]) + 5000000,
                          "released provider did not re-offer before original expiry")
        if args.race:
            check({group["provider"][0]["requesterName"] for group in groups[:2]} ==
                  {folder["BASE"] + "/" + u for u in ("user", "contender")}, "same requester")
            for actor in PROVIDERS:
                pair = sorted([group[actor] for group in groups[:2]], key=lambda r: len(r))
                check([r["event"] for r in pair[0]] == ["EXCLUSIVE_ACK_BUSY"] and
                      pair[1][0]["event"] == "EXCLUSIVE_ACK_OFFERED", "competing offers")
        for i, actors in enumerate(groups):
            check(set(actors) == set(PROVIDERS), "missing observations")
            winners = 0
            who = "contender" if i == 1 else "user"
            if args.race and i < 2:
                who = actors["provider"][0]["requesterName"].split("/")[-1]
                check(who in ("user", "contender"), "wrong requester")
            for actor, rows in actors.items():
                names = [r["event"][14:] for r in rows]
                check(all(r["requesterName"] == folder["BASE"] + "/" + who and
                          r["providerName"] == folder["BASE"] + "/" + actor and
                          r["attempt"] == "1" for r in rows), "incorrect binding")
                if args.race and i < 2 and names == ["BUSY"]:
                    continue
                if not args.race and i == 1 and actor == receipt["active"]:
                    check(names == ["BUSY"], "busy participant issued an offer")
                    continue
                if i == 1 and args.interrupt == "disappear":
                    check(names == ["OFFERED", "EXPIRED"], "absent requester activated")
                    check(int(rows[1]["steady_us"]) - int(rows[0]["steady_us"]) >= 4999000,
                          "premature expiry")
                    continue
                check(names in (["OFFERED", "SELECTED", "DONE"], ["OFFERED", "NOT_SELECTED"]),
                      f"unexpected decisions {names}")
                check(0 <= int(rows[1]["steady_us"]) - int(rows[0]["steady_us"]) < 5000000,
                      "decision outside window")
                winners += names[1] == "SELECTED"
            admitted = any(rows[0]["event"] == "EXCLUSIVE_ACK_OFFERED" for rows in actors.values())
            check(winners == int(admitted and not (i == 1 and args.interrupt)), "execution count")
            label = "recovery" if i == 2 else "first" if who == "user" else "overlap"
            check((output / (label + ".output")).exists() == bool(winners), "result mismatch")
            log = (output / (label + ".log")).read_text()
            if args.late and i == 0:
                check(log.count("NDNSF_DI_NATIVE_ACK_CLOSED") == 1 and
                      actors["provider3"][-1]["event"] == "EXCLUSIVE_ACK_NOT_SELECTED",
                      "late offer reopened the round or executed")
                log_after_close = log.split("NDNSF_DI_NATIVE_ACK_CLOSED", 1)[1]
                check(re.search(r"type=ACK validated=true packetPresent=true packetName="
                                rf"{re.escape(folder['BASE'])}/provider3/NDNSF/ACK/",
                                log_after_close), "no verified late ACK")
            request = actors["provider"][0]["requestId"]
            offered = {folder["BASE"] + "/" + a for a, rows in actors.items()
                       if rows[0]["event"] == "EXCLUSIVE_ACK_OFFERED"}
            suffix = re.escape(request.rsplit("/", 1)[1])
            validated = set(re.findall(
                rf"type=ACK validated=true packetPresent=true packetName=(\S+)/NDNSF/ACK/"
                rf"\S+%3D{suffix}/v=\d+ ", log))
            check(offered == validated, "signed ACKs disagree with provider records")
            if not admitted:
                check("DI_NATIVE_NO_ADMITTED_PROVIDER" in log, "wrong empty-set failure")
            if args.interrupt in ("cancel", "reject") and i == 1:
                check(log.count("NDNSF_SELECTION_STATUS_QUERY event=accepted") == len(offered)
                      and "Unconfirmed offer releases" not in log and
                      (args.interrupt != "cancel" or "NATIVE_REQUEST_CANCEL_DRAINED" in log),
                      "incomplete release drain")
            if winners:
                winner, = [a for a, rows in actors.items() if len(rows) == 3]
                check(f"NATIVE_REQUEST_SUCCEEDED request={request} " in log and
                      re.search(rf"type=RESPONSE validated=true packetPresent=true packetName="
                                rf"{re.escape(folder['BASE'])}/{winner}/NDNSF/RESPONSE/\S+%3D{suffix} ",
                                log), "missing authenticated response from selected provider")
        receipt.update(status="PASS", boundary="complete")
    finally:
        folder["save"](output / "result.json", receipt)


if __name__ == "__main__":
    main()
