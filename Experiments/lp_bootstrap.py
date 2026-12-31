"""Launch standalone LP in MiniNDN namespaces before starting NDNSF actors."""

from contextlib import contextmanager
import fcntl
import json
import os
from pathlib import Path
import secrets
import select
import shutil
import subprocess
import tempfile
import time

from minindn.util import getPopen


def add_options(parser):
    parser.add_argument("--bootstrap", choices=("lp", "token"), default="lp")
    parser.add_argument("--lp-state", type=Path,
                        help="Private persistent LP directory outside results (default: temporary)")


def installed_prefix():
    prefix = Path(os.environ.get("NDNSF_PREFIX", "/usr/local"))
    if not prefix.is_absolute() or not (prefix / "bin/App_ServiceController").is_file():
        raise RuntimeError("Set NDNSF_PREFIX to an absolute installed NDNSF prefix")
    return prefix


def lp_binary():
    command = shutil.which(os.environ.get("LP_BOOTSTRAP", "lp-bootstrap"))
    if not command or not os.path.isabs(command):
        raise RuntimeError("Install lp-bootstrap or set LP_BOOTSTRAP to its absolute path")
    return command


def _stores(root, identities, controller):
    """Keep the application keyring and each actor's ndn-cxx store private."""
    env = {}
    for role in identities:
        store = root / (role + ".keys")
        env[role] = {"NDN_CLIENT_PIB": "pib-sqlite3:" + str(store / "pib"),
                     "NDN_CLIENT_TPM": "tpm-file:" + str(store / "tpm")}
    env[controller].update(NDNSF_FILE_KEYRING=str(root / "controller.keyring"),
                           NDNSF_CONTROLLER_GENERATION_STATE=str(root / "epoch"))
    return env


@contextmanager
def provision(nodes, identities, controller, output, state=None):
    """Hold exclusive ownership through the application lifetime."""
    with tempfile.TemporaryDirectory(prefix="ndnsf-lp-") as temporary:
        root = state.absolute() if state else Path(temporary)
        if state:
            root.mkdir(mode=0o700, exist_ok=True)
        location = root.resolve()
        results = output.resolve()
        if (root.is_symlink() or root.stat().st_uid != os.geteuid() or
                root.stat().st_mode & 0o077 or any(c.isspace() for c in str(root)) or
                location == results or results in location.parents or location in results.parents):
            raise ValueError("LP state must be private, outside results and free of whitespace")
        fd = os.open(root, os.O_DIRECTORY | os.O_NOFOLLOW)
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            if any(path.is_symlink() for path in root.rglob("*")):
                raise ValueError("unexpected symlink in LP state")
            env = _stores(root, identities, controller)
            layout = root / "roles.json"
            roles = {role: [identity, nodes[role].name] for role, identity in identities.items()}
            keyring = root / "controller.keyring"
            if not any(root.iterdir()):
                keyring.write_text("controller-abe " + secrets.token_hex(32) + "\n")
                keyring.chmod(0o600)
                layout.write_text(json.dumps(roles))
            elif (not layout.is_file() or json.loads(layout.read_text()) != roles or
                  not keyring.is_file() or keyring.stat().st_mode & 0o077):
                raise ValueError("missing or mismatched LP state, roles or Controller keyring")
            marker = root / "ready"
            if marker.exists() and not (root / "epoch").is_file():
                raise RuntimeError("lost Controller generation state")
            started = time.monotonic()
            enrolled = _enroll(nodes, identities, controller, env, root, Path(temporary))
            seconds = time.monotonic() - started
            anchor = output / "controller.cert"
            anchor.write_bytes((root / (controller + ".cert")).read_bytes())
            for local in env.values():
                local["NDNSF_CONTROLLER_CERT_FILE"] = str(anchor)
            report = {"roles": roles, "enrolled": enrolled, "seconds": seconds}
            (output / "lp-bootstrap.json").write_text(json.dumps(report, indent=2) + "\n")
            print(f"LP bootstrap enrolled={len(enrolled)} reused={len(identities)-1-len(enrolled)}",
                  flush=True)
            try:
                yield env
            finally:
                if (root / "epoch").is_file():
                    marker.touch()
        finally:
            os.close(fd)


def _enroll(nodes, identities, controller, env, root, work):
    binary = lp_binary()
    leaves = {identity: role for role, identity in identities.items() if role != controller}
    anchor = root / (controller + ".cert")

    def launch(role, op, *options):
        argv = [binary, op]
        if op != "--version":
            argv += ["--identity", identities[role], "--state", str(root / (role + ".keys"))]
        return getPopen(nodes[role], argv + list(map(str, options)), envDict=env[role],
                        stdin=subprocess.PIPE, stdout=subprocess.PIPE, shell=False,
                        mncmd=["mnexec", "-a", str(nodes[role].pid)])

    def run(role, op, *options, data=None, timeout=15):
        with launch(role, op, *options) as proc:
            try:
                out, _ = proc.communicate(data, timeout=timeout)
            except BaseException:
                proc.kill()
                proc.wait()
                raise
            if proc.returncode and not (op == "inspect" and proc.returncode == 10
                                        and not (root / "ready").exists()):
                raise RuntimeError(f"LP {op} failed for {role} (exit {proc.returncode})")
            return out

    if not run(controller, "--version").startswith(b"lp-bootstrap 1."):
        raise RuntimeError("Expected lp-bootstrap 1.x")

    def inspect(role):
        store = root / (role + ".keys")
        receipt = root / (role + ".cert")
        if not store.exists() and not receipt.exists() and not (root / "ready").exists():
            store.mkdir(mode=0o700)
            for part in ("pib", "tpm"):
                (store / part).mkdir(mode=0o700)
            receipt.write_bytes(run(role, "init"))
        if not receipt.is_file() or not all((store / d).is_dir() for d in ("pib", "tpm")):
            raise RuntimeError(f"lost LP state for {role}")
        options = [] if role == controller else ["--controller", identities[controller]]
        return run(role, "inspect", "--anchor", anchor, "--receipt", receipt, *options)

    inspect(controller)
    roster = work / "receipts"
    with roster.open("w") as stream:
        for identity, role in leaves.items():
            (work / role).write_bytes(inspect(role))
            print(identity, root / (role + ".cert"), work / role, file=stream)
    roster.chmod(0o600)
    session = work / "session"
    session.mkdir(mode=0o700)
    common = ["--anchor", anchor, "--roster", roster]
    plan = run(controller, "prepare", *common, "--output", session)
    enrolled = []
    if plan:
        deadline = time.monotonic() + 45
        with launch(controller, "serve", "--roster", session / "roster") as server:
            try:
                if (not select.select([server.stdout], [], [], 10)[0] or
                        server.stdout.readline() != b"LP_READY\n"):
                    raise RuntimeError("LP authority did not become ready")
                (session / "roster").unlink()
                for row in plan.decode().splitlines():
                    remaining = deadline - time.monotonic()
                    if remaining <= 0 or server.poll() is not None:
                        raise RuntimeError("LP authority unavailable before enrollment completed")
                    identity, index = row.split()
                    role = leaves[identity]
                    setup = session / str(int(index))
                    data = setup.read_bytes()
                    setup.unlink()
                    cert = run(role, "join", "--controller", identities[controller],
                               "--anchor", anchor, data=data, timeout=min(15, remaining))
                    del data
                    (work / role).write_bytes(cert)
                    enrolled.append(role)
            finally:
                server.terminate()
                try:
                    server.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    server.kill()
                    server.wait()
            if server.returncode:
                raise RuntimeError("LP authority did not stop cleanly")
    run(controller, "finalize", *common)
    for role in leaves.values():
        current = (work / role).read_bytes()
        receipt = root / (role + ".cert")
        if receipt.read_bytes() != current:
            staged = receipt.with_suffix(".tmp")
            staged.write_bytes(current)
            staged.replace(receipt)
    return enrolled


def hello_schema(repo, output, providers=()):
    """Pin the LP Controller and cover just the HELLO actor naming scheme."""
    rules = (repo / "examples/hello-bootstrap.rules").read_text()
    if providers:
        named = "<provider><" + "|".join(providers) + ">"
        rules += rules.replace("<provider|user>", named).replace("HELLO actor", "named provider")
    schema = output / "trust-schema.conf"
    template = (repo / "examples/trust-schema.conf").read_text()
    if template.count('file-name "root.cert"') != 1:
        raise RuntimeError("Expected one local HELLO trust anchor")
    schema.write_text(rules + template.replace(
        'file-name "root.cert"', 'file-name "controller.cert"'))
    return schema
