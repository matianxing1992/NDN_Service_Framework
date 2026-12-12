#!/usr/bin/env python3
"""Verify native conflict admission and complete toy inference on MiniNDN."""
import argparse
import base64
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import signal
import sys
import time


REPO = Path(__file__).resolve().parents[2]


def requester(config_path, mailbox):
    from ndnsf import _ndnsf
    from ndnsf import ServiceUser

    config = json.loads(config_path.read_text())
    for library in ("libndn-service-framework.so", "libndnsf-distributed-inference.so"):
        expected = str((Path(config["library_dir"]) / library).resolve(strict=True))
        if not any(line.endswith(" " + expected + "\n")
                   for line in Path("/proc/self/maps").read_text().splitlines(keepends=True)):
            raise RuntimeError("client loaded a different native library: " + library)
    if Path(config["client_site"]) not in Path(_ndnsf.__file__).resolve().parents:
        raise RuntimeError("client loaded a different Python binding")
    user = ServiceUser(group=config["group"], controller=config["controller"],
                       user=config["identity"], trust_schema=config["schema_file"],
                       permission_wait_ms=1500, handler_threads=1, ack_threads=1,
                       adaptive_admission=False)
    user.start()
    try:
        for index in range(32):
            command = mailbox / f"{index}.request"
            deadline = time.monotonic() + 12
            while not command.exists() and time.monotonic() < deadline:
                time.sleep(0.015)
            document = command.read_bytes()
            if not document:
                return
            command = json.loads(document)
            endpoint = config["endpoints"][command["endpoint"]]
            body = json.dumps(command["body"], separators=(",", ":")).encode()
            response = user.request_service_targeted(*endpoint, body, timeout_ms=6500)
            result = {"status": response.status, "error": response.error,
                      "name": response.data_name, "signer": response.signer_certificate,
                      "result": json.loads(response.payload) if response.status else None}
            reply = mailbox / f"{index}.reply"
            temp = reply.with_suffix(".tmp")
            temp.write_text(json.dumps(result))
            temp.rename(reply)
        raise RuntimeError("unexpected number of test commands")
    finally:
        user.stop()


def configure_conflict_fixture(profile, work, output, prefix, folder, claims, resources):
    """Configure existing native launchers and bind observed Provider boots before Authority start."""
    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

    save = folder["save"]
    config = profile["authority"]
    authority_config = json.loads(config.read_text())
    authority = authority_config["authority"]
    conflict_service = "/Inference/Control/Conflict"
    policy = work / "controller" / "policy.conf"
    policy.write_text(policy.read_text().replace("    /HELLO\n",
        "    /HELLO\n    " + conflict_service + "\n"))
    marks = work / "authority" / "boots"
    marks.mkdir()
    private_key = Ed25519PrivateKey.generate()
    public_key = private_key.public_key()
    key_file = work / "authority" / "permit-private.pem"
    key_file.write_bytes(private_key.private_bytes(serialization.Encoding.PEM,
                         serialization.PrivateFormat.PKCS8, serialization.NoEncryption()))
    public_file = output / "permit-public.pem"
    public_file.write_bytes(public_key.public_bytes(
        serialization.Encoding.PEM, serialization.PublicFormat.SubjectPublicKeyInfo))
    binding = {"scope": "/conflicts/toy", "epoch": 1, "authority_identity": authority["identity"],
               "boot_epoch": "toy-boot"}
    conflict = {key: binding[key] for key in ("scope", "epoch", "boot_epoch")}
    conflict.update(max_permit_ms=24000, boot_state_dir=str(marks), signing_key_file=str(key_file),
                    resources=resources)
    request_policy = {"authority": binding, "verification_key_file": str(public_file),
        "providers": {folder["BASE"] + "/" + actor: claim for actor, claim in claims.items()}}
    lease_policies = {}
    for actor, claim in claims.items():
        path = work / actor / "conflict-lease-policy.json"
        lease_policy = {"schema": "ndnsf-di-conflict-lease-policy-v1",
                        "authority": binding, "verification_key_file": str(public_file),
                        "resource": claim["resource"], "quantity": claim["quantity"]}
        if "provider_offer_public_key_file" in resources[claim["resource"]]:
            lease_policy["advertise_resource_proof"] = True
        save(path, lease_policy)
        lease_policies[actor] = path
        profile["commands"][actor][0] = prefix / folder["PATHS"]["provider"]
        profile["commands"][actor].extend(["--conflict-lease-policy", path])
        profile["environments"][actor]["LD_LIBRARY_PATH"] = str(prefix / "lib") + ":/usr/local/lib"

    def start_authority(start, wait_marker, *, binding=binding, label="authority"):
        boots = {}
        for declaration in resources.values():
            if "provider_offer_public_key_file" in declaration:
                continue
            actor, = (name for name in claims
                      if folder["BASE"] + "/" + name == declaration["provider"])
            if actor not in boots:
                text = (output / (actor + ".log")).read_text()
                boots[actor], = re.findall(r"NDNSF_DI_PROVIDER_BOOT_READY .*?providerBootId=(\S+)", text)
            declaration["provider_boot"] = boots[actor]
        document = dict(authority_config, conflict_admission=dict(
            conflict, epoch=binding["epoch"], boot_epoch=binding["boot_epoch"]))
        selected_config = config if label == "authority" else config.with_name(label + ".json")
        save(selected_config, document)
        command = [prefix / folder["PATHS"]["authority"], "--config", selected_config]
        process, log = start("authority", label, command)
        wait_marker(process, log, "NATIVE_CONFLICT_AUTHORITY_READY", timeout=30)
        return boots

    return request_policy, start_authority, public_key, lease_policies, conflict_service


def lease_prepare_fixture(request, requester, provider, boot, service):
    def canonical_name(name):
        return "/" + "/".join("8=" + part for part in name[1:].split("/"))

    roles = ["Whole"]
    binding = canonical_json({
        "schema": "ndnsf-di-selection-lease-v1", "requester": canonical_name(requester),
        "provider": canonical_name(provider), "service": canonical_name(service),
        "request_id": canonical_name(request["requestId"]), "plan_digest": request["planDigest"],
        "provider_epoch": boot, "roles": roles})
    proof = canonical_json({"binding": "sha256:" + hashlib.sha256(binding).hexdigest(),
                            "roles": {"Whole": [4096, 0]}})
    return {"schema": "ndnsf-di-execution-lease-operation-v1", "operation": "PREPARE",
            "idempotencyKey": "lease-prepare", "providerEpoch": boot, "attempt": 1,
            "planDigest": request["planDigest"], "requestId": request["requestId"],
            "targetServiceName": service, "roles": roles,
            "resourceBindingSchema": "ndnsf-di-selection-resources-v1",
            "resourceBindingProof": base64.b64encode(proof).decode(),
            "expiresAtMs": request["absoluteDeadline"]}


def canonical_json(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":")).encode()


def run(args):
    repo = REPO
    old_prefix = args.fixture_prefix or args.prefix
    stage = args.prefix
    output = args.output_dir
    python = args.client_python
    site = args.client_site
    os.umask(0o077)
    output.mkdir()
    work = output / "work"
    work.mkdir()
    chat = runpy.run_path(str(repo / "tests/minindn/run-spec236-llama-chat.py"))
    folder = runpy.run_path(str(repo / "tests/minindn/run-spec282-gguf-folder.py"))
    save, sha = folder["save"], folder["sha"]
    receipt = {"status": "UNQUALIFIED", "checks": {}}
    try:
        workload = chat["chat_rounds"](False, False)
        workload.append(chat["ChatRound"]("first-model-repeat", workload[0].model))
        profile, _, rounds, expected, _, _, wait_marker = chat["prepare_run"](
            work, output, old_prefix, folder, False, False, False,
            smoke_rounds=workload,
            extra_requesters={"contender": "provider1"})
        provider = folder["BASE"] + "/provider"
        lease_service = chat["LEASE_SERVICE"]
        inference_service = folder["SERVICE"]
        resources = {label: {"provider": provider, "capacity": 1, "exclusive": True}
                     for label in ("A", "B")}
        resources["S"] = {"provider": provider, "capacity": 2, "exclusive": False}
        if args.provider_restart:
            resources = {"A": dict(resources["A"], service=inference_service,
                provider_offer_public_key_file=str(work / "provider/offer-public.pem"))}
        request_policy, start_authority, public_key, lease_policies, conflict_service = (
            configure_conflict_fixture(
                profile, work, output, stage, folder,
                {"provider": {"resource": "A", "quantity": 1, "exclusive": True}}, resources))
        authority = json.loads(profile["authority"].read_text())["authority"]
        policy = work / "controller" / "policy.conf"
        config = profile["authority"]
        lease_policy = lease_policies["provider"]
        binary = stage / folder["PATHS"]["authority"]
        provider_binary = stage / folder["PATHS"]["provider"]
        requester_binary = stage / folder["PATHS"]["requester"]
        provider_command = profile["commands"]["provider"]
        current_policy = None
        if args.epoch_restart:
            current_binding = dict(request_policy["authority"], epoch=2, boot_epoch="toy-boot-2")
            current_policy = dict(request_policy, authority=current_binding)
            save(lease_policy, dict(json.loads(lease_policy.read_bytes()), authority=current_binding))
        for actor in ("user", "contender", "authority", "provider"):
            profile["environments"][actor]["LD_LIBRARY_PATH"] = str(stage / "lib") + ":/usr/local/lib"
            profile["environments"][actor]["PYTHONPATH"] = str(site)
            profile["environments"][actor]["PYTHONNOUSERSITE"] = "1"
        actors = {name: folder["BASE"] + "/" + name for name in ("user", "contender")}
        credentials = {}
        for actor, identity in actors.items():
            path = work / actor / "host-client.json"
            save(path, {"group": authority["group"], "controller": authority["controller_identity"],
                        "identity": identity, "schema_file": str(work / actor / "trust-schema.conf"),
                        "endpoints": {"authority": [authority["identity"], conflict_service],
                                      "provider": [provider, lease_service]},
                        "client_site": str(site.resolve()), "library_dir": str(stage / "lib")})
            credentials[actor] = path

        def exercise(_ndn, start, processes):
            mailboxes = {name: work / name / "mailbox" for name in actors}
            clients = {}
            sequence = dict.fromkeys(actors, 0)
            def start_client(actor, suffix=""):
                mailbox = work / actor / ("mailbox" + suffix)
                mailbox.mkdir()
                mailboxes[actor] = mailbox
                sequence[actor] = 0
                clients[actor], _ = start(
                    actor, "conflict-client-" + actor + suffix,
                    [python, Path(__file__).resolve(), "--client", credentials[actor], mailbox])

            def stop_client(actor):
                mailbox = mailboxes[actor]
                (mailbox / f"{sequence[actor]}.request").touch()
                assert clients[actor].wait(timeout=5) == 0

            def send(label, actor, document, *, endpoint="authority"):
                mailbox = mailboxes[actor]
                index = sequence[actor]
                command = mailbox / f"{index}.request"
                temp = command.with_suffix(".tmp")
                save(temp, {"endpoint": endpoint, "body": document})
                temp.rename(command)
                reply = mailbox / f"{index}.reply"
                deadline = time.monotonic() + 10
                while (not reply.exists() and clients[actor].poll() is None and
                       time.monotonic() < deadline):
                    time.sleep(0.015)
                if not reply.is_file():
                    raise RuntimeError(f"missing {endpoint} response for {label}, client {actor}")
                sequence[actor] += 1
                row = json.loads(reply.read_text())
                receipt["checks"][label] = row
                signer = authority["identity"] if endpoint == "authority" else provider
                assert row["name"].startswith(signer + "/")
                assert row["signer"].startswith(signer + "/KEY/")
                return row

            def acquire(actor, name, keys, ttl=24000):
                return {"operation": "ACQUIRE", "requesterIdentity": actors[actor],
                        "requestId": name, "attempt": 1,
                        "planDigest": "sha256:" + hashlib.sha256(name.encode()).hexdigest(),
                        "absoluteDeadline": int(time.time() * 1000) + 45000,
                        "permitMs": ttl,
                        "claims": [{"resource": key, "quantity": 1, "exclusive": key != "S"} for key in keys]}

            def validate(row, actor, resources):
                assert row["status"] and row["result"]["admitted"], row
                permit = dict(row["result"]["permit"])
                signature = bytes.fromhex(permit.pop("signature"))
                assert permit["schema"] == "ndnsf-di-conflict-permit-v2"
                public_key.verify(signature, json.dumps(
                    permit, sort_keys=True, separators=(",", ":")).encode())
                assert permit["requesterIdentity"] == actors[actor]
                assert permit["planDigest"] == "sha256:" + hashlib.sha256(
                    permit["requestId"].encode()).hexdigest()
                assert [claim["resource"] for claim in permit["claims"]] == resources
                assert all(claim["providerBootEpoch"] == boot for claim in permit["claims"])
                return row["result"]["permit"]

            def lease_call(label, actor, payload):
                row = send(label, actor, payload, endpoint="provider")
                assert row["status"], row
                return row["result"]

            if args.provider_restart:
                receipt["boundary"] = "dynamic-authority-startup"
                assert start_authority(start, wait_marker) == {}
                authority_child = processes["authority"]
                provider_boots = []
                for index, round_info in enumerate(rounds[:2]):
                    label = "provider" if index == 0 else "provider-restarted"
                    receipt["boundary"] = label + "-startup"
                    native_provider, provider_log = start("provider", label, provider_command)
                    wait_marker(native_provider, provider_log, "NDNSF_DI_NATIVE_PROVIDER_READY", timeout=30)
                    boot, = re.findall(r"NDNSF_DI_PROVIDER_BOOT_READY .*?providerBootId=(\S+)",
                                       provider_log.read_text())
                    provider_boots.append(boot)
                    if index == 1:
                        receipt["boundary"] = "live-permit-after-provider-restart"
                        for epoch, reason in ((provider_boots[0], "LEASE_STALE_EPOCH"),
                                              (boot, "DI_CONFLICT_PERMIT_REJECTED")):
                            lease = lease_prepare_fixture(request, actors["contender"], provider,
                                                          epoch, inference_service)
                            lease["conflictPermit"] = canonical_json(old_permit).decode()
                            rejected = lease_call("old-permit-" + reason, "contender", lease)
                            if (rejected["status"] or rejected["reasonCode"] != reason
                                    or int(time.time() * 1000) >= old_permit["expiresAt"]):
                                raise RuntimeError(f"unexpected live permit replay outcome: {rejected}")
                        if any(marker in provider_log.read_text() for marker in (
                                "stage=LEASE_ACTIVATION_DONE", "stage=RUNNER_PREPARATION_BEGIN",
                                "stage=RUNNER_READY", "stage=EXECUTION_COMPLETED")):
                            raise RuntimeError("old permit triggered execution on the new boot")
                        released = send("release-old-boot", "contender", {
                            "operation": "RELEASE", "permitId": old_permit["permitId"]})
                        if released["result"] != {"released": True}:
                            raise RuntimeError("the old boot permit was no longer active")
                        stop_client("contender")
                    request_config = json.loads(round_info["config"].read_bytes())
                    request_config["request"].update(timeout_ms=12000, ack_timeout_ms=4000,
                                                      security_policy_digest=sha(policy.read_bytes()))
                    request_config["conflict_admission"] = request_policy
                    save(round_info["config"], request_config)
                    receipt["boundary"] = round_info["label"]
                    started = time.monotonic()
                    child, log = start("user", round_info["label"],
                                       [requester_binary, *round_info["command"][1:]])
                    if child.wait(timeout=25) or round_info["result"].read_bytes() != expected[round_info["label"]]:
                        raise RuntimeError("a live Provider proof did not admit the complete toy request")
                    text = log.read_text()
                    request_id, = re.findall(r"^NATIVE_REQUEST_SUCCEEDED request=(\S+) ", text, re.M)
                    for marker in ("ACQUIRED", "RELEASED"):
                        assert text.count(f"NDNSF_DI_CONFLICT_PERMIT_{marker} requestId={request_id}\n") == 1
                    assert f"stage=EXECUTION_COMPLETED status=observed requestId={request_id} " in provider_log.read_text()
                    receipt["checks"][round_info["label"]] = {
                        "requestId": request_id, "providerBoot": boot,
                        "resultSha": sha(round_info["result"].read_bytes()),
                        "expectedResultSha": sha(expected[round_info["label"]]),
                        "wallSeconds": time.monotonic() - started,
                        "configSha": sha(round_info["config"].read_bytes())}
                    if index == 0:
                        # Prepare a test claim with the fixture's pinned offer key so the
                        # host can hold an authentic permit across the restart before PREPARE.
                        from cryptography.hazmat.primitives.serialization import load_pem_private_key
                        receipt["boundary"] = "hold-permit-before-provider-restart"
                        start_client("contender")
                        request = acquire("contender", "/before-provider-restart", ["A"])
                        proof = {"schema": "ndnsf-di-conflict-resource-proof-v1",
                                 "authority": request_policy["authority"], "provider": provider,
                                 "service": inference_service, "provider_boot": boot,
                                 "requester": actors["contender"], "request_id": request["requestId"],
                                 "attempt": 1, "resource": "A", "quantity": 1,
                                 "issued_at_ms": int(time.time() * 1000),
                                 "expires_at_ms": request["absoluteDeadline"]}
                        key = load_pem_private_key((work / "provider/offer-private.pem").read_bytes(),
                                                   password=None)
                        proof["signature"] = key.sign(canonical_json(proof)).hex()
                        request["resourceProofs"] = {"A": proof}
                        old_permit = validate(send("permit-before-restart", "contender", request),
                                              "contender", ["A"])
                        native_provider.terminate()
                        assert native_provider.wait(timeout=15) == 0
                if provider_boots[0] == provider_boots[1] or authority_child.poll() is not None:
                    raise RuntimeError("the Provider did not restart under the original Authority process")
                assert "provider_boot" not in json.loads(config.read_bytes())["conflict_admission"]["resources"]["A"]
                receipt["providerBoots"] = provider_boots
                return
            boots = start_authority(start, wait_marker)
            boot = boots["provider"]
            if current_policy:
                receipt["boundary"] = "requester-rejects-old-authority"
                round_info = rounds[0]
                config_document = json.loads(round_info["config"].read_bytes())
                request_ms = 8000
                config_document["request"].update(timeout_ms=request_ms, ack_timeout_ms=3000,
                                                   security_policy_digest=sha(policy.read_bytes()))
                config_document["conflict_admission"] = current_policy
                save(round_info["config"], config_document)
                command = [requester_binary, *round_info["command"][1:]]
                child, log = start("user", "new-requester-old-authority", command)
                code = child.wait(timeout=25)
                text = log.read_text()
                terminal, = re.findall(r"^NDNSF_DI_REQUEST_TERMINAL (.+)$", text, re.M)
                terminal = json.loads(terminal)
                if (code != 1 or terminal["boundary"] != "ACK_CLOSED"
                        or "conflict permit authority epoch mismatch" not in terminal["message"]
                        or "NDNSF_DI_CONFLICT_PERMIT_ACQUIRED" in text
                        or "NDNSF_TARGETED_ENTRY service=" + lease_service in text
                        or "NDNSF_DI_NATIVE_SELECTION_COMMITTED" in text
                        or round_info["result"].exists()):
                    raise RuntimeError(f"Requester did not reject the old Authority response: {terminal}")
                receipt["checks"]["requester-rejects-old-authority"] = terminal

                # The old Authority retains the rejected request's permit until its deadline.
                time.sleep(request_ms / 1000)
                start_client("user")
                request = acquire("user", "/lease-before-authority-restart", ["A"])
                old_permit = validate(send("old-authority-permit", "user", request), "user", ["A"])
                stop_client("user")
                previous = processes["authority"]
                previous.terminate()
                assert previous.wait(timeout=10) == 0
                restarted_boots = start_authority(
                    start, wait_marker, binding=current_policy["authority"], label="authority-restarted")
                if boots != restarted_boots or old_permit["authority"] != request_policy["authority"]:
                    raise RuntimeError("epoch fixture changed the Provider boot or old permit binding")
                receipt["providerBoots"] = boots

                receipt["boundary"] = "provider-rejects-old-permit"
                start_client("user", "-restarted-authority")
                lease = lease_prepare_fixture(request, actors["user"], provider, boot, inference_service)
                lease["conflictPermit"] = canonical_json(old_permit).decode()
                assert int(time.time() * 1000) < old_permit["expiresAt"], "old permit expired before replay"
                rejected = lease_call("provider-rejects-old-permit", "user", lease)
                if (rejected["status"] or rejected["reasonCode"] != "DI_CONFLICT_PERMIT_REJECTED"
                        or int(time.time() * 1000) >= old_permit["expiresAt"]):
                    raise RuntimeError(f"Provider did not reject the still-live old permit: {rejected}")
                provider_log = (output / "provider.log").read_text()
                if any(marker in provider_log for marker in (
                        "stage=LEASE_ACTIVATION_DONE", "stage=RUNNER_PREPARATION_BEGIN",
                        "stage=RUNNER_READY",
                        "stage=EXECUTION_COMPLETED")) or any(work.rglob("model.pids")):
                    raise RuntimeError("old epoch reached model preparation or execution")

                new_permit = validate(send("new-authority-permit", "user", request), "user", ["A"])
                if (new_permit["authority"] != current_policy["authority"] or
                        new_permit["claims"] != old_permit["claims"]):
                    raise RuntimeError("comparison permit changed a resource binding")
                lease["conflictPermit"] = canonical_json(new_permit).decode()
                reserved = lease_call("provider-reserves-current-permit", "user", lease)
                assert reserved["status"] and reserved["expiresAtMs"] == new_permit["expiresAt"]
                lease.update(operation="ABORT", leaseId=reserved["leaseId"])
                del lease["conflictPermit"]
                assert lease_call("provider-aborts-current-lease", "user", lease)["status"]
                assert send("release-current-permit", "user", {
                    "operation": "RELEASE", "permitId": new_permit["permitId"]
                })["result"] == {"released": True}
                stop_client("user")

                receipt["boundary"] = "current-epoch-complete-request"
                child, log = start("user", "new-requester-current-authority", command)
                if child.wait(timeout=15) or round_info["result"].read_bytes() != expected[round_info["label"]]:
                    raise RuntimeError("current epoch did not return the complete toy result")
                text = log.read_text()
                request_id, = re.findall(r"^NATIVE_REQUEST_SUCCEEDED request=(\S+) ", text, re.M)
                signed_response, = (line for line in text.splitlines()
                                     if "type=RESPONSE validated=true packetPresent=true " in line
                                     and f"requestId={request_id} " in line)
                if request_id == terminal["requestId"] or any(
                        f"NDNSF_DI_CONFLICT_PERMIT_{event} requestId={request_id}\n" not in text
                        for event in ("ACQUIRED", "RELEASED")):
                    raise RuntimeError("current-epoch request did not acquire and release a fresh permit")
                if f"packetName={provider}/NDNSF/RESPONSE/" not in signed_response:
                    raise RuntimeError("current-epoch result lacks its selected Provider signature")
                receipt["checks"]["current-epoch-complete-request"] = {
                    "requestId": request_id, "resultSha": sha(round_info["result"].read_bytes()),
                    "configSha": sha(round_info["config"].read_bytes()),
                    "authorityConfigSha": sha(config.with_name("authority-restarted.json").read_bytes())}
                return

            for actor in actors:
                start_client(actor)

            request_a = acquire("user", "hold-a", ["A"])
            wrong = send("wrong-owner-acquire", "contender", request_a)
            assert not wrong["status"] and "requester binding mismatch" in wrong["error"], wrong
            a = validate(send("holder", "user", request_a), "user", ["A"])
            assert validate(send("replay", "user", request_a), "user", ["A"]) == a
            changed = dict(request_a, permitMs=request_a["permitMs"] - 1)
            rejected = send("changed-replay", "user", changed)
            assert not rejected["status"] and "conflicting duplicate" in rejected["error"], rejected
            pending = acquire("contender", "wait-ab", ["A", "B"])
            assert send("overlap-queued", "contender", pending)["result"] == {
                "admitted": False, "state": "QUEUED"}
            b = validate(send("disjoint", "contender", acquire("contender", "only-b", ["B"])),
                         "contender", ["B"])
            release_a = {"operation": "RELEASE", "permitId": a["permitId"]}
            assert send("foreign-release", "contender", release_a)["result"] == {"released": False}
            assert send("holder-release", "user", release_a)["result"] == {"released": True}
            assert send("disjoint-release", "contender", {"operation": "RELEASE",
                "permitId": b["permitId"]})["result"] == {"released": True}
            both = validate(send("overlap-granted", "contender", pending), "contender", ["A", "B"])
            assert send("overlap-release", "contender", {"operation": "RELEASE",
                "permitId": both["permitId"]})["result"] == {"released": True}
            timed = acquire("user", "expires", ["A"], ttl=1200)
            expires = validate(send("short-lease", "user", timed), "user", ["A"])["expiresAt"]
            time.sleep(max(0, expires / 1000 - time.time()) + 0.02)
            assert send("expired-replay", "user", timed)["result"] == {
                "admitted": False, "state": "TERMINAL"}
            recovered = validate(
                send("after-expiry", "contender", acquire("contender", "recovered", ["A"])),
                "contender", ["A"])
            assert send("recovery-release", "contender", {
                "operation": "RELEASE", "permitId": recovered["permitId"]})["result"] == {"released": True}
            first = validate(send("share-first", "user", acquire("user", "share-first", ["S"])),
                             "user", ["S"])
            second = validate(send("share-second", "contender",
                                   acquire("contender", "share-second", ["S"])), "contender", ["S"])
            third = acquire("user", "share-third", ["S"])
            assert send("share-overflow", "user", third)["result"] == {
                "admitted": False, "state": "QUEUED"}
            assert send("share-first-release", "user", {
                "operation": "RELEASE", "permitId": first["permitId"]})["result"] == {"released": True}
            validate(send("share-third", "user", third), "user", ["S"])
            assert send("share-second-release", "contender", {
                "operation": "RELEASE", "permitId": second["permitId"]})["result"] == {"released": True}

            # Exercise the installed Provider's routed lease service with an Authority permit.
            request = acquire("user", "/lease-toy", ["A"])
            lease_permit = validate(send("provider-permit", "user", request), "user", ["A"])
            lease = lease_prepare_fixture(request, actors["user"], provider, boot, inference_service)

            assert lease_call("missing-provider-permit", "user", lease)["reasonCode"] == (
                "DI_CONFLICT_PERMIT_REJECTED")
            lease["conflictPermit"] = canonical_json(lease_permit).decode()
            assert lease_call("foreign-provider-permit", "contender", lease)["reasonCode"] == (
                "DI_CONFLICT_PERMIT_REJECTED")
            reserved = lease_call("provider-reserved", "user", lease)
            assert reserved["status"] and reserved["expiresAtMs"] == lease_permit["expiresAt"], reserved
            lease["idempotencyKey"] = "new-transport-retry"
            assert lease_call("provider-reservation-replay", "user", lease)["leaseId"] == reserved["leaseId"]
            lease.update(operation="COMMIT", leaseId=reserved["leaseId"])
            del lease["conflictPermit"]
            assert lease_call("provider-commit", "user", lease)["status"]
            lease.update(operation="RENEW", expiresAtMs=lease_permit["expiresAt"] + 1)
            assert lease_call("provider-renew-beyond-permit", "user", lease)["reasonCode"] == "LEASE_EXPIRED"
            lease["operation"] = "ABORT"
            assert lease_call("provider-abort", "user", lease)["status"]
            assert send("provider-permit-release", "user", {
                "operation": "RELEASE", "permitId": lease_permit["permitId"]})["result"] == {"released": True}

            held = validate(send("hold-for-native-request", "contender",
                                  acquire("contender", "hold-native", ["A"])), "contender", ["A"])
            stop_client("user")
            for index, round_info in enumerate(rounds):
                label = round_info["label"]
                request_config = json.loads(round_info["config"].read_text())
                request_config["request"]["timeout_ms"] = 45000
                request_config["request"]["security_policy_digest"] = sha(policy.read_bytes())
                request_config["conflict_admission"] = request_policy
                save(round_info["config"], request_config)
                started = time.monotonic()
                child, log = start(round_info["requester"], label,
                                   [requester_binary, *round_info["command"][1:]])
                if index == 0:
                    wait_marker(child, log, "NDNSF_DI_CONFLICT_PERMIT_QUEUED", timeout=15)
                    assert send("unblock-native-request", "contender", {
                        "operation": "RELEASE", "permitId": held["permitId"]})["result"] == {"released": True}
                    stop_client("contender")
                assert child.wait(timeout=45) == 0, log
                payload = round_info["result"].read_bytes()
                assert payload == expected[label], label
                text = log.read_text()
                assert text.count("NDNSF_DI_CONFLICT_PERMIT_ACQUIRED ") == 1, label
                assert text.count("NDNSF_DI_CONFLICT_PERMIT_RELEASED ") == 1, label
                assert "NDNSF_DI_NATIVE_SELECTION_COMMITTED " in text and "NATIVE_REQUEST_SUCCEEDED " in text
                request_id, = re.findall(r"^NATIVE_REQUEST_SUCCEEDED request=(\S+) ", text, re.M)
                receipt["checks"][label] = {"oracle": "complete chat response bytes",
                    "resultSha": sha(payload), "requesterConfigSha": sha(round_info["config"].read_bytes()),
                    "requestId": request_id, "wallSeconds": time.monotonic() - started}

            extra, log = start("authority", "duplicate-boot", [binary, "--config", config])
            assert extra.wait(timeout=5) == 1 and "boot epoch has already served" in log.read_text()

        startup = [
            ("controller", "ServiceController started", profile["commands"]["controller"], 30),
        ]
        if not args.provider_restart:
            startup.append(("provider", "NDNSF_DI_NATIVE_PROVIDER_READY", provider_command, 60))
        folder["run_minindn_sessions"](argparse.ArgumentParser(), output, work,
            profile["environments"], receipt, actors=profile["actors"], topology=folder["TOPOLOGY"],
            startup=startup, wait_marker=wait_marker, cancel=exercise)
        expected_failure = "new-requester-old-authority" if args.epoch_restart else (
            None if args.provider_restart else "duplicate-boot")
        assert all(row["exit"] == int(row["actor"] == expected_failure) and not row["forced"]
                   for row in receipt["cleanup"])
        if args.epoch_restart:
            backend_log, = tuple(work.rglob("model.requests"))
            pid_log, = tuple(work.rglob("model.pids"))
            child_pid, = [int(pid) for pid in pid_log.read_text().splitlines()]
            if len(backend_log.read_text().splitlines()) != 1 or Path(f"/proc/{child_pid}").exists():
                raise RuntimeError("epoch toy produced extra backend work or left its sidecar running")
            receipt["backendCalls"] = 1
        receipt.update(status="PASS", boundary="complete", authoritySha=sha(binary.read_bytes()),
                       providerSha=sha(provider_binary.read_bytes()), configSha=sha(config.read_bytes()),
                       requesterSha=sha(requester_binary.read_bytes()),
                       leasePolicySha=sha(lease_policy.read_bytes()))
    finally:
        save(output / "result.json", receipt)
    print("NATIVE_CONFLICT_AUTHORITY_MININDN_OK")


def run_native_pair(prefix, output, mode, relationship):
    """Run the same two requests with ordinary leases or native center admission."""
    prefix = prefix.resolve(strict=True)
    output = output.resolve()
    output.mkdir()
    work = output / "work"
    work.mkdir()
    chat = runpy.run_path(str(REPO / "tests/minindn/run-spec236-llama-chat.py"))
    folder = runpy.run_path(str(REPO / "tests/minindn/run-spec282-gguf-folder.py"))
    save, sha = folder["save"], folder["sha"]
    receipt = {"status": "UNQUALIFIED", "boundary": "prepare", "mode": mode,
               "relationship": relationship, "requests": {}}
    try:
        central = mode == "centralized"
        restart = relationship == "provider-restart"
        shared = relationship in ("shared-resource", "provider-restart")
        first, second = chat["MODELS"]
        target = "provider" if shared else "provider2"
        chat_round = chat["ChatRound"]
        cases = (
            chat_round("holder", first, provider_roster=("provider",)),
            chat_round("contender", second, provider=target, provider_roster=(target,),
                       requester="contender"),
        )
        profile, caches, (holder, contender), expected, _, runtimes, wait_marker = chat[
            "prepare_run"](work, output, prefix, folder, False, False, True,
                           smoke_rounds=cases, extra_requesters={"contender": "router"})
        claims = {}
        resources = {}
        for actor in profile["roles"]:
            profile["commands"][actor].extend(["--workers", "1"])
            identity = folder["BASE"] + "/" + actor
            claims[actor] = {"resource": actor, "quantity": 1, "exclusive": True}
            resources[actor] = {"provider": identity, "capacity": 1, "exclusive": True}
            if restart and central:
                resources[actor].update(service=folder["SERVICE"],
                    provider_offer_public_key_file=str(work / actor / "offer-public.pem"))
        startup = [("controller", "ServiceController started", profile["commands"]["controller"], 30)]
        if central:
            request_policy, start_authority, _, _, _ = configure_conflict_fixture(
                profile, work, output, prefix, folder, claims, resources)
        else:
            startup.append(("authority", "NATIVE_GRANT_AUTHORITY_READY",
                            profile["commands"]["authority"], 30))
        startup.extend((actor, "NDNSF_DI_NATIVE_PROVIDER_READY", profile["commands"][actor], 60)
                       for actor in profile["roles"])
        policy_digest = sha((work / "controller" / "policy.conf").read_bytes())
        for item in (holder, contender):
            config = json.loads(item["config"].read_bytes())
            config["request"].update(timeout_ms=35000, ack_timeout_ms=5000,
                                     security_policy_digest=policy_digest)
            if central:
                config["conflict_admission"] = request_policy
            save(item["config"], config)

        backend_paths = [
            work / item["provider"] / "gguf" / cache["directory"].name / "model.requests"
            for item, cache in zip((holder, contender), caches)
        ]
        release = work / "allow-holder-completion"
        backend_paths[0].with_suffix(".release-gate").write_text(str(release))
        receipt["artifacts"] = {key: sha((prefix / folder["PATHS"][key]).read_bytes())
                                for key in ("library", "requester", "provider", "authority",
                                            "controller")}
        receipt["inputs"] = [sha(item["input"].read_bytes()) for item in (holder, contender)]
        receipt["references"] = [sha(expected[item["label"]]) for item in (holder, contender)]
        receipt["sources"] = [cache["sourceDigest"] for cache in caches]
        receipt["configurations"] = {item["label"]: sha(item["config"].read_bytes())
                                     for item in (holder, contender)}
        receipt["fixture"] = sha((output / "toy-llama-server").read_bytes())
        receipt["providerRuntimeConfigs"] = {actor: sha(config.read_bytes())
                                             for actor, config in runtimes.items()}
        receipt["policy"] = policy_digest
        receipt["topology"] = sha(folder["TOPOLOGY"].read_bytes())

        def execute(_ndn, start, processes):
            provider_log = output / "provider.log"
            if central:
                receipt["providerBoots"] = start_authority(start, wait_marker)
            receipt["authorityConfig"] = sha(profile["authority"].read_bytes())
            allowed_exit = {}

            def submit(item, label=None, destination=None):
                command = list(item["command"])
                if destination is not None:
                    command[-1] = destination
                return start(item["requester"], label or item["label"], command)

            def success(item, child, log, label=None, destination=None):
                label = label or item["label"]
                destination = destination or item["result"]
                if child.wait(timeout=40) != 0 or destination.read_bytes() != expected[item["label"]]:
                    raise RuntimeError(f"{label} did not return the independent complete result")
                text = log.read_text()
                request_id, = re.findall(r"^NATIVE_REQUEST_SUCCEEDED request=(\S+) ", text, re.M)
                provider = folder["BASE"] + "/" + item["provider"]
                result_packets = [line for line in text.splitlines()
                                  if "type=RESPONSE validated=true packetPresent=true " in line
                                  and f"requestId={request_id} " in line]
                signed, = result_packets
                if (f"packetName={provider}/NDNSF/RESPONSE/" not in signed or
                        f"requesterName={folder['BASE']}/{item['requester']} " not in signed):
                    raise RuntimeError(f"{label} response identity differs from the selected pair")
                if central and any(text.count(f"NDNSF_DI_CONFLICT_PERMIT_{event} requestId={request_id}\n") != 1
                                   for event in ("ACQUIRED", "RELEASED")):
                    raise RuntimeError(f"{label} did not acquire and release its native permit")
                trace_path = provider_log if item["provider"] == "provider" else output / "provider2.log"
                trace = trace_path.read_text()
                if (trace.count(f"stage=LEASE_ACTIVATION_DONE requestId={request_id} ") != 1 or
                        trace.count(f"stage=EXECUTION_COMPLETED status=observed requestId={request_id} ") != 1):
                    raise RuntimeError(f"{label} did not activate and finish on its selected Provider")
                receipt["requests"][label] = {"requestId": request_id, "provider": provider,
                                               "result": sha(destination.read_bytes()), "exit": 0}
                return request_id

            receipt["boundary"] = "holder-backend"
            held, held_log = submit(holder)
            wait_marker(held, backend_paths[0], cases[0].prompt, timeout=15)
            receipt["boundary"] = "overlapping-contender"
            other, other_log = submit(contender)
            queued_id = None
            try:
                if shared and central:
                    wait_marker(other, other_log, "NDNSF_DI_CONFLICT_PERMIT_QUEUED ", timeout=10)
                    queued_id, = re.findall(r"NDNSF_DI_CONFLICT_PERMIT_QUEUED requestId=(\S+)",
                                            other_log.read_text())
                    if backend_paths[1].exists():
                        raise RuntimeError("queued request entered the occupied backend")
                    receipt["beforeHolderRelease"] = {"outcome": "QUEUED", "requestId": queued_id}
                elif shared:
                    status = other.wait(timeout=12)
                    terminal, = re.findall(r"^NDNSF_DI_REQUEST_TERMINAL (.+)$",
                                           other_log.read_text(), re.M)
                    terminal = json.loads(terminal)
                    if (status != 1 or contender["result"].exists() or backend_paths[1].exists()
                            or terminal["code"] != "NATIVE_EXECUTION_LEASE_REJECTED"
                            or terminal["boundary"] != "execution-lease"
                            or not terminal["message"].endswith(" LEASE_CAPACITY_REJECTED")):
                        raise RuntimeError(f"unexpected capacity terminal: {terminal}")
                    allowed_exit[contender["label"]] = status
                    receipt["beforeHolderRelease"] = terminal
                else:
                    request_id = success(contender, other, other_log)
                    receipt["beforeHolderRelease"] = {"outcome": "COMPLETED", "requestId": request_id}
                if held.poll() is not None or holder["result"].exists():
                    raise RuntimeError("contender was observed after the holder stopped executing")
            except BaseException:
                release.touch()
                raise

            receipt["boundary"] = "finish-and-recover"
            if restart:
                receipt["boundary"] = "restart-under-contention"
                # Freeze the old polling client until the new boot is registered.
                try:
                    if queued_id:
                        other.send_signal(signal.SIGSTOP)
                        until = time.monotonic() + 2
                        while not re.search(r"^State:\s+T", Path(f"/proc/{other.pid}/status").read_text(), re.M):
                            if time.monotonic() >= until:
                                raise RuntimeError("queued Requester did not stop")
                            time.sleep(0.01)
                    release.touch()
                    success(holder, held, held_log)
                    old_provider = processes["provider"]
                    old_provider.terminate()
                    if old_provider.wait(timeout=15) != 0:
                        raise RuntimeError("the original Provider failed to drain")
                    new_provider, provider_log = start(
                        "provider", "provider-restarted", profile["commands"]["provider"])
                    wait_marker(new_provider, provider_log, "NDNSF_DI_NATIVE_PROVIDER_READY", timeout=30)
                    boots = []
                    for path in (output / "provider.log", provider_log):
                        boot, = re.findall(r"NDNSF_DI_PROVIDER_BOOT_READY .*?providerBootId=(\S+)",
                                           path.read_text())
                        boots.append(boot)
                    if int(boots[1]) <= int(boots[0]):
                        raise RuntimeError("Provider restart did not advance the boot")
                    refreshed = output / "holder-refreshed.output"
                    fresh, fresh_log = submit(holder, "holder-refreshed", refreshed)
                    success(holder, fresh, fresh_log, "holder-refreshed", refreshed)
                    if processes["authority"].poll() is not None:
                        raise RuntimeError("Authority stopped during Provider restart")
                    receipt["restart"] = {"boots": boots, "authorityPid": processes["authority"].pid}
                finally:
                    if not release.exists():
                        release.touch()
                    if queued_id and other.poll() is None:
                        other.send_signal(signal.SIGCONT)
                if queued_id:
                    status = other.wait(timeout=12)
                    record, = re.findall(r"^NDNSF_DI_REQUEST_TERMINAL (.+)$", other_log.read_text(), re.M)
                    terminal = json.loads(record)
                    if (status != 1 or terminal["requestId"] != queued_id or
                            terminal["code"] != "STALE_PROVIDER_BOOT" or
                            terminal["boundary"] != "conflict-admission" or
                            contender["result"].exists() or backend_paths[1].exists() or
                            "NDNSF_DI_CONFLICT_PERMIT_ACQUIRED " in other_log.read_text()):
                        raise RuntimeError(f"old pending request was not fenced: {terminal}")
                    receipt["restart"]["staleTerminal"] = terminal
                    allowed_exit[contender["label"]] = status
                    queued_id = None
            else:
                release.touch()
                success(holder, held, held_log)
            if queued_id:
                if success(contender, other, other_log) != queued_id:
                    raise RuntimeError("the completed request differs from the admitted queued request")
            elif shared:
                destination = output / "contender-retry.output"
                again, again_log = submit(contender, "contender-retry", destination)
                if (success(contender, again, again_log, "contender-retry", destination) ==
                        receipt["beforeHolderRelease"]["requestId"]):
                    raise RuntimeError("the lease retry reused the terminated request identity")
            expected_calls = [[cases[0].prompt] * (2 if restart else 1), [cases[1].prompt]]
            if any(path.read_text().splitlines() != prompts
                   for path, prompts in zip(backend_paths, expected_calls)):
                raise RuntimeError("unexpected number of actual HTTP completion calls")
            receipt["expectedExits"] = allowed_exit

        folder["run_minindn_sessions"](argparse.ArgumentParser(), output, work, profile["environments"],
            receipt, actors=profile["actors"], topology=folder["TOPOLOGY"], startup=startup,
            wait_marker=wait_marker, cancel=execute)
        expected_exit = receipt["expectedExits"]
        if any(row["forced"] or row["exit"] != expected_exit.get(row["actor"], 0)
               for row in receipt["cleanup"]):
            raise RuntimeError("native pair did not drain cleanly")
        for path in backend_paths:
            pids = [int(pid) for pid in path.with_suffix(".pids").read_text().splitlines()]
            if not pids or any(Path(f"/proc/{pid}").exists() for pid in pids):
                raise RuntimeError("native pair left a running toy backend")
        receipt.update(status="PASS", boundary="complete")
    finally:
        save(output / "result.json", receipt)
    return receipt


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--client", nargs=2, type=Path, help=argparse.SUPPRESS)
    parser.add_argument("--prefix", type=Path, help="installed Requester, Provider and Authority")
    parser.add_argument("--fixture-prefix", type=Path,
                        help="installed MiniNDN fixture stack for a targeted candidate build")
    parser.add_argument("--output-dir", type=Path)
    parser.add_argument("--client-python", type=Path)
    parser.add_argument("--client-site", type=Path, help="installed matching Python binding and dependencies")
    scenario = parser.add_mutually_exclusive_group()
    scenario.add_argument("--epoch-restart", action="store_true",
                        help="check live old permits across an Authority epoch rollover")
    scenario.add_argument("--provider-restart", action="store_true",
                          help="register live Provider boots with one Authority using signed ACKs")
    args = parser.parse_args()
    if args.client:
        requester(*args.client)
        return
    for key in ("prefix", "output_dir", "client_python", "client_site"):
        value = getattr(args, key)
        if value is None or not value.is_absolute():
            parser.error("--" + key.replace("_", "-") + " requires an absolute path")
    sys.argv[:] = sys.argv[:1]
    run(args)


if __name__ == "__main__":
    main()
