"""Static checks of the portable definition; never invoke Apptainer or APT."""
import ast
import hashlib
import json
import os
import importlib.util
from pathlib import Path
import re
import subprocess
import stat
import shutil

import pytest


ROOT = Path(__file__).resolve().parents[3]
TEMPLATE = ROOT / "Experiments/TigerCluster/adapters/slurm-apptainer/templates/development-runtime.def.in"


@pytest.mark.parametrize('paths,accepted', [
    ('$ORIGIN/../lib:/opt/ndnsf-di/current/lib:/opt/ndn-base/lib', True),
    ('$ORIGIN:/opt/ndn-base/lib', True),
    ('/src/ndnsf/build', False),
    ('/src', False),
    ('/opt/ndnsf-stage/lib', False),
    ('/opt/ndnsf-di/current/lib-old', False),
    ('/opt/ndnsf-di/current/other', False),
    ('/opt/ndnsf-di/current/lib/../other', False),
    ('/opt/ndnsf-di/current-other/lib', False),
    ('/opt/ndnsf-di//current/lib', False),
    ('/opt/ndnsf-di/current/./lib', False),
])
def test_native_elf_guard_accepts_only_exact_final_runtime_prefix(tmp_path, paths, accepted):
    patcher = shutil.which('patchelf')
    if not patcher:
        pytest.skip('ELF fixture requires the container packaging patchelf tool')
    native = tmp_path / 'native-fixture'
    shutil.copyfile('/bin/true', native)
    subprocess.run([patcher, '--set-rpath', paths, str(native)], check=True,
                   capture_output=True, text=True)
    observed = subprocess.check_output(['/usr/bin/readelf', '-d', str(native)], text=True)
    assert paths in observed
    text = TEMPLATE.read_text()
    marker = "<<'NDNSF_ELF_PATHS'\n"
    if marker in text:
        guard = text.split(marker, 1)[1].split('\nNDNSF_ELF_PATHS', 1)[0]
        command = ['python3', '-c', guard, str(native)]
    else:
        # Exercise the existing guard unchanged for the regression RED.
        body = re.search(r'    for native_path in \\\n.*?; do\n(.*?)\n    done',
                         text, re.DOTALL).group(1)
        command = ['bash', '-c', 'native_path=$1\n' + body, 'fixture', str(native)]
    result = subprocess.run(command, capture_output=True, text=True)
    assert (result.returncode == 0) is accepted, result.stdout + result.stderr


@pytest.mark.parametrize('name', ['ndnsf-di-ops', 'NDNSF__DI...SDK', 'ndnsf',
                                 'ndnsf_distributed_inference', 'py_repoclient',
                                 'onnxruntime-gpu', 'setuptools'])
def test_base_metadata_rejected_before_native_compilation(name):
    from types import SimpleNamespace
    text = TEMPLATE.read_text().split("    /opt/venv/bin/python - <<'PY'\n", 1)[1]
    text = text.split('\nPY', 1)[0]
    loop = next(node for node in ast.parse(text).body if isinstance(node, ast.For)
                and isinstance(node.target, ast.Name) and node.target.id == 'distribution')
    namespace = {'importlib': SimpleNamespace(metadata=SimpleNamespace(
        distributions=lambda: [SimpleNamespace(metadata={'Name': name})])), 're': re}
    code = compile(ast.Module(body=[loop], type_ignores=[]), '<base-purity>', 'exec')
    if name in ('onnxruntime-gpu', 'setuptools'):
        exec(code, namespace)
    else:
        with pytest.raises(AssertionError, match='BASE_CONTAINS_NDNSF_METADATA'):
            exec(code, namespace)
    assert TEMPLATE.read_text().index('BASE_CONTAINS_NDNSF_METADATA') < \
        TEMPLATE.read_text().index('./waf configure')


def test_installed_di_headers_reject_stale_missing_and_extra(tmp_path):
    text = TEMPLATE.read_text().split("cat > /opt/ndnsf-stage/manifest/verify-native.py <<'PY'\n", 1)[1].split('\nPY', 1)[0]
    tree = ast.parse(text)
    function = next(n for n in tree.body if isinstance(n, ast.FunctionDef) and n.name == 'verify_di_headers')
    namespace = {'Path': Path, 'json': json, 'hashlib': hashlib, 'os': os,
                 'profile': 'di-runtime'}
    exec(compile(ast.Module(body=[function], type_ignores=[]), '<header-verifier>', 'exec'), namespace)
    verify = namespace['verify_di_headers']
    base, replay = tmp_path / 'base', tmp_path / 'replay'
    source = replay / 'NDNSF-DistributedInference/cpp'
    target = base / 'include/NDNSF-DistributedInference/cpp'
    source.mkdir(parents=True)
    target.mkdir(parents=True)
    (source / 'api.hpp').write_text('current declaration')
    (source / 'tokenizer-abi.h').write_text('public ABI declaration')
    # Private source headers must not be exported merely because they exist.
    (source / 'private.hpp').write_text('internal implementation')
    (base / 'manifest').mkdir()
    (base / 'manifest/source-seal.json').write_text(json.dumps({'files': [
        {'path': 'NDNSF-DistributedInference/cpp/' + name,
         'sha256': 'sha256:' + hashlib.sha256((source / name).read_bytes()).hexdigest()}
        for name in ('api.hpp', 'tokenizer-abi.h')]}))
    (base / 'manifest/waf-install.json').write_text(json.dumps({
        'include/NDNSF-DistributedInference/cpp/' + name: {
            'sha256': hashlib.sha256((source / name).read_bytes()).hexdigest()}
        for name in ('api.hpp', 'tokenizer-abi.h')}))
    with pytest.raises(RuntimeError, match='DI_INSTALLED_HEADERS_MISMATCH'):
        verify(base, replay)
    (target / 'api.hpp').write_text('stale declaration')
    with pytest.raises(RuntimeError, match='DI_INSTALLED_HEADERS_MISMATCH'):
        verify(base, replay)
    (target / 'api.hpp').write_bytes((source / 'api.hpp').read_bytes())
    (target / 'tokenizer-abi.h').write_bytes((source / 'tokenizer-abi.h').read_bytes())
    verify(base, replay)
    (target / 'extra.hpp').write_text('retired declaration')
    with pytest.raises(RuntimeError, match='DI_INSTALLED_HEADERS_MISMATCH'):
        verify(base, replay)


@pytest.mark.parametrize('mutation,error', [
    ('none', None), ('changed', 'HASH_MISMATCH'),
    ('missing', 'FILE_MISSING'), ('symlink', 'LINK_MISMATCH'),
    ('escape', 'PATH_ESCAPE'), ('directory-link', 'SYMLINK_ESCAPE'),
])
def test_waf_receipt_checks_installed_payload_without_native_execution(tmp_path, mutation, error):
    text = TEMPLATE.read_text().split("cat > /opt/ndnsf-stage/manifest/verify-native.py <<'PY'\n", 1)[1].split('\nPY', 1)[0]
    functions = [node for node in ast.parse(text).body if isinstance(node, ast.FunctionDef)
                 and node.name in ('digest', 'verify_waf_install')]
    namespace = {'Path': Path, 'json': json, 'hashlib': hashlib, 'os': os}
    exec(compile(ast.Module(body=functions, type_ignores=[]), '<payload-verifier>', 'exec'), namespace)
    base = tmp_path / 'runtime'
    (base / 'lib').mkdir(parents=True)
    (base / 'manifest').mkdir()
    library = base / 'lib/example.so.1'
    library.write_bytes(b'fixture, not ELF')
    link = base / 'lib/example.so'
    link.symlink_to('example.so.1')
    receipt = {'lib/example.so.1': {'sha256': hashlib.sha256(library.read_bytes()).hexdigest()},
               'lib/example.so': {'symlink': 'example.so.1'}}
    if mutation == 'changed':
        library.write_bytes(b'changed')
    elif mutation == 'missing':
        library.unlink()
    elif mutation == 'symlink':
        link.unlink()
        link.symlink_to('other.so')
    elif mutation == 'escape':
        receipt = {'../outside': {'sha256': '0' * 64}}
    elif mutation == 'directory-link':
        (base / 'lib').rename(tmp_path / 'external-lib')
        (base / 'lib').symlink_to(tmp_path / 'external-lib', target_is_directory=True)
    (base / 'manifest/waf-install.json').write_text(json.dumps(receipt))
    if error:
        with pytest.raises(AssertionError, match=error):
            namespace['verify_waf_install'](base)
    else:
        namespace['verify_waf_install'](base)


def test_ndnsd_prefix_check_survives_system_include_filter(tmp_path):
    include = tmp_path / 'include'
    include.mkdir()
    (tmp_path / 'ndnsd.pc').write_text(
        f'includedir={include}\nName: ndnsd\nDescription: fixture\nVersion: 1\nCflags: -I${{includedir}}\n')
    env = dict(os.environ, PKG_CONFIG_LIBDIR=str(tmp_path), PKG_CONFIG_PATH=str(tmp_path),
               PKG_CONFIG_SYSTEM_INCLUDE_PATH=str(include), CPLUS_INCLUDE_PATH=str(include))
    flags = subprocess.check_output(['pkg-config', '--cflags-only-I', 'ndnsd'], env=env, text=True)
    assert not flags.strip()
    actual = subprocess.check_output(['pkg-config', '--variable=includedir', 'ndnsd'], env=env, text=True)
    assert actual.strip() == str(include)
    text = TEMPLATE.read_text()
    assert 'pkg-config --variable=includedir "$package"' in text
    assert 'pkg-config --cflags-only-I ndnsd' not in text


@pytest.mark.parametrize('mutation,error', [
    ('none', None), ('source', 'CHANGED'), ('metadata', 'CHANGED'),
    ('missing', 'MISSING'), ('mode', 'MODE'), ('symlink', 'SYMLINK'),
    ('escape', 'PATH_ESCAPE'),
])
def test_owned_python_payload_rejects_tampering_without_scanning_base(tmp_path, mutation, error):
    text = TEMPLATE.read_text().split("cat > /opt/ndnsf-stage/manifest/verify-native.py <<'PY'\n", 1)[1].split('\nPY', 1)[0]
    functions = [node for node in ast.parse(text).body if isinstance(node, ast.FunctionDef)
                 and node.name in ('digest', 'python_payload', 'verify_python_payload')]
    namespace = {'Path': Path, 'hashlib': hashlib, 'stat': stat}
    exec(compile(ast.Module(body=functions, type_ignores=[]), '<python-payload>', 'exec'), namespace)
    stage = tmp_path / 'stage'
    (stage / 'ndnsf_distributed_inference/ops').mkdir(parents=True)
    module = stage / 'ndnsf_distributed_inference/ops/cluster.py'
    module.write_text('owned source')
    (stage / 'ndnsf_di_ops.dist-info').mkdir()
    metadata = stage / 'ndnsf_di_ops.dist-info/METADATA'
    metadata.write_text('Name: ndnsf-di-ops\n')
    rows = namespace['python_payload'](stage)
    site = tmp_path / 'venv'
    import shutil
    shutil.copytree(stage, site)
    # Unrelated base packages remain outside this repository-owned inventory.
    (site / 'base_dependency.py').write_text('base-owned')
    assert 'base_dependency.py' not in rows
    relative = module.relative_to(stage)
    if mutation == 'source':
        (site / relative).write_text('changed source')
    elif mutation == 'metadata':
        (site / metadata.relative_to(stage)).write_text('changed metadata')
    elif mutation == 'missing':
        (site / relative).unlink()
    elif mutation == 'mode':
        (site / relative).chmod(0o700)
    elif mutation == 'symlink':
        (site / relative).unlink()
        (site / relative).symlink_to(module)
    elif mutation == 'escape':
        rows['../outside.py'] = dict(next(iter(rows.values())))
    if error:
        with pytest.raises(AssertionError, match='PYTHON_PAYLOAD_' + error):
            namespace['verify_python_payload'](site, rows)
    else:
        namespace['verify_python_payload'](site, rows)

spec = importlib.util.spec_from_file_location(
    "portable_template_boundary", ROOT / "packaging/ndnsf-di-container/lib/spec170_sif_build_boundary.py")
boundary = importlib.util.module_from_spec(spec)
# dataclasses resolves annotation context through sys.modules on Python 3.8.
import sys
sys.modules[spec.name] = boundary
try:
    spec.loader.exec_module(boundary)
finally:
    del sys.modules[spec.name]


def render(tmp_path):
    text = TEMPLATE.read_text()
    values = {"@BUNDLE@": str(tmp_path / "bundle"),
              "@BASE_SIF@": str(tmp_path / "base.sif"),
              "@SEAL_DIGEST@": "sha256:" + "a" * 64,
              "@NATIVE_DIGEST@": "sha256:" + "b" * 64,
              "@BASE_DIGEST@": "sha256:" + "c" * 64,
              "@BASE_SDK_DIGEST@": "sha256:" + "d" * 64,
              "@LOCK_DIGEST@": "sha256:" + "e" * 64,
              "@RUNTIME_PROFILE@": "di-runtime",
              "@RELEASE@": "unit-static-only"}
    assert set(re.findall(r"@[A-Z_]+@", text)) == set(values)
    for key, value in values.items():
        text = text.replace(key, value)
    path = tmp_path / "runtime.def"
    path.write_text(text)
    return path


def test_rendered_template_preserves_container_build_boundary(tmp_path):
    path = render(tmp_path)
    result = boundary.validate_definition(path)
    assert result["status"] == "PASS" and result["hostBinaryInputs"] == []
    assert result["baseImage"] == str(tmp_path / "base.sif")
    assert result["runtimeLayout"] == "installed-v1"
    assert result["cleanDependencyBaseRequired"] is True
    assert result["staleBaseArtifactsReplaced"] is False
    text = path.read_text()
    assert "BASE_CONTAINS_NDNSF" in text
    assert "install -d /opt/ndnsf-app" not in text
    assert "APP_NATIVE_LIBRARY_CLOSURE_MISMATCH" not in text
    assert "NDNSF_LIBRARY_DIR=/opt/ndnsf-stage/lib" in text
    assert "export NDNSF_NAC_ABE_PREFIX=/opt/ndn-base" in text
    assert "NDNSF_RUNTIME_RPATH='/opt/ndnsf-di/current/lib:/opt/ndn-base/lib'" in text


def test_explicit_core_directory_rejects_dependency_only_base(tmp_path):
    path = render(tmp_path)
    text = path.read_text().replace(
        "NDNSF_LIBRARY_DIR=/opt/ndnsf-stage/lib",
        "NDNSF_LIBRARY_DIR=/opt/ndnsf-stage/lib:/opt/ndn-base/lib", 1)
    path.write_text(text)
    with pytest.raises(boundary.Spec170BuildBoundaryError,
                       match="PYTHON_STAGE_LIBRARY_CLOSURE_MISMATCH"):
        boundary.validate_definition(path)


@pytest.mark.parametrize('old,new,reason', [
    ('./waf install -j"$(nproc)" -v --destdir=/opt/ndnsf-waf-dest', './waf -j2', 'WAF_INSTALL_CONTRACT_MISSING'),
    ('NDNSF_SKIP_DEV_PIP_INSTALL=1', 'NDNSF_SKIP_DEV_PIP_INSTALL=0', 'WAF_INSTALL_CONTRACT_MISSING'),
    ('--with-tests', '', 'WAF_INSTALL_CONTRACT_MISSING'),
    (',ndnsf-distributed-repo,', ',', 'WAF_INSTALL_CONTRACT_MISSING'),
    (',ndnsf-di-gguf-index,', ',', 'GGUF_ARTIFACT_CONTRACT_MISSING'),
    (',ndnsf-di-gguf-compare,', ',', 'GGUF_ARTIFACT_CONTRACT_MISSING'),
    ('%files from builder\n    /opt/ndnsf-stage /opt/ndnsf-candidate', '%files from builder', 'WAF_INSTALL_TRANSFER_MISSING'),
    ('cp -a /opt/ndnsf-candidate/. /opt/ndnsf-di/current/', ':', 'WAF_INSTALL_FINAL_COPY_MISSING'),
])
def test_waf_install_contract_cannot_be_silently_bypassed(tmp_path, old, new, reason):
    path = render(tmp_path)
    text = path.read_text()
    assert old in text
    path.write_text(text.replace(old, new, 1))
    with pytest.raises(boundary.Spec170BuildBoundaryError, match=reason):
        boundary.validate_definition(path)


def test_waf_payload_replaces_production_copy_list():
    text = TEMPLATE.read_text()
    for stale in ('install -m 0755 build/lib',
                  'install -m 0755 build/examples/di-native-provider ',
                  'install -m 0755 build/examples/App_ServiceController ',
                  'install -m 0644 build/libndn-service-framework.pc',
                  'shutil.copy2(source /'):
        assert stale not in text
    assert 'cp -a /opt/ndnsf-candidate/. /opt/ndnsf-di/current/' in text
    assert 'di-native-assembly-worker' in text
    assert "('deviceQuery', base / 'libexec/ndnsf-di/ndnsf-di-device-query'" in text
    assert '/opt/ndnsf-stage/libexec/ndnsf-di/ndnsf-di-device-query' in text
    assert '$ORIGIN/../../lib:/opt/ndn-base/lib' in text
    assert 'NDNSF_DI_WORKER_BINARY=/opt/ndnsf-di/current/libexec/ndnsf-di/DI_NativeOnnxAssemblyWorker' in text
    # Optional test fixtures now share the same Waf install boundary.
    copies = re.findall(r'install -m 0755 (build/\S+)', text)
    assert copies == []
    assert '--install-experiment-fixtures' in text


@pytest.mark.parametrize('bad', [
    'install -m 0755 build/libndn-service-framework.so /opt/ndnsf-stage/lib/',
    'install -d /opt/ndnsf-app',
    'cp -a /opt/ndn-base/include/nac-abe /opt/ndnsf-stage/include/',
    './waf configure --ndn-svs-source-tree=/opt/ndn-base/sdk/sources/ndn-svs',
])
def test_installed_runtime_rejects_legacy_install_shortcuts(tmp_path, bad):
    path = render(tmp_path)
    path.write_text(path.read_text().replace('%post\n', '%post\n    ' + bad + '\n', 1))
    with pytest.raises(boundary.Spec170BuildBoundaryError,
                       match='DUPLICATE_INSTALL_OR_BASE_MUTATION'):
        boundary.validate_definition(path)


def test_experiment_install_is_explicit_and_waf_owned():
    text = (ROOT / 'wscript').read_text()
    assert "'--install-experiment-fixtures', action='store_true', default=False" in text
    for path, target in [('examples/wscript', 'di-native-fault-provider'),
                         ('tests/wscript', 'yolo-minindn')]:
        tree = ast.parse((ROOT / path).read_text())
        call = next(node for node in ast.walk(tree) if isinstance(node, ast.Call)
                    and any(kw.arg == 'name' and isinstance(kw.value, ast.Constant)
                            and kw.value.value == target for kw in node.keywords))
        install = next(kw.value for kw in call.keywords if kw.arg == 'install_path')
        assert isinstance(install, ast.IfExp)
        assert install.test.attr == 'INSTALL_EXPERIMENT_FIXTURES'
        assert install.body.value == '${BINDIR}'
        assert install.orelse.value is None


def test_build_drivers_pin_version_without_login_node_probe():
    scripts = TEMPLATE.parent.parent / 'scripts'
    for name in ('build-local-sif.sh', 'build-sif-from-archive-legacy.sh'):
        text = (scripts / name).read_text()
        assert '[ "$expected_version" = 1.5.3 ]' in text
        assert '$(ssh ' not in text
        subprocess.run(['/bin/bash', '-n', str(scripts / name)], check=True)


def test_selected_waf_install_posts_header_generators_without_building():
    # Execute only the install-task posting branch against inert task objects;
    # never load Waf or run configure/build/install in this test.
    from types import SimpleNamespace
    tree = ast.parse((ROOT / 'wscript').read_text())
    build = next(n for n in tree.body if isinstance(n, ast.FunctionDef) and n.name == 'build')
    branch = build.body[-1]
    assert isinstance(branch, ast.If)
    posted = []
    def task(features, target):
        return SimpleNamespace(features=features, target=target, to_list=str.split,
                               post=lambda: posted.append(target))

    header = task('install_task', 'headers')
    package_config = task('subst', 'libndnsf-di.pc')
    generated_source = task('subst', 'generated.cpp')
    native = task('cxxprogram', 'ndnsf-di-provider')
    for command in ('build', 'install'):
        bld = SimpleNamespace(cmd=command, groups=[[header, package_config, generated_source, native]])
        exec(compile(ast.Module(body=[branch], type_ignores=[]), '<install-posting>', 'exec'), {'bld': bld})
    assert posted == ['headers', 'libndnsf-di.pc']


def test_repository_runtime_environment_survives_inherited_sdk(tmp_path):
    text = TEMPLATE.read_text()
    runtime = text.split("<<'NDNSF_ENV'\n", 1)[1].split('\nNDNSF_ENV', 1)[0]
    sdk = (TEMPLATE.parent / 'dependency-sdk.def.in').read_text()
    sdk_environment = sdk.split('%environment\n', 1)[1].split('%test', 1)[0]
    envdir = tmp_path / 'env'
    envdir.mkdir()
    (envdir / '91-sdk-environment.sh').write_text(sdk_environment)
    command = ['sh', '-c', 'for script in "$1"/*; do . "$script"; done; '
               'printf "%s" "$LD_LIBRARY_PATH"', 'fixture', str(envdir)]
    assert '/opt/ndnsf-di/current/lib' not in subprocess.check_output(command, text=True)
    (envdir / '92-ndnsf-environment.sh').write_text(runtime)
    result = subprocess.check_output(command, text=True)
    assert result.split(':') == ['/opt/ndnsf-di/current/lib', '/opt/ndn-base/lib',
                                 '/opt/onnxruntime/lib']


@pytest.mark.parametrize("stage", ["builder", "final"])
def test_stage_shell_and_embedded_python_parse_without_execution(tmp_path, stage):
    path = render(tmp_path)
    parsed = {item.name: item for item in boundary._parse_stages(path.read_text())}
    post = parsed[stage].sections["post"]
    subprocess.run(["/bin/sh", "-n"], input=post, text=True, capture_output=True, check=True)
    snippets = re.findall(r"<<'PY'\n(.*?)\nPY(?:\n|$)", post, flags=re.S)
    assert snippets
    for index, snippet in enumerate(snippets):
        ast.parse(snippet, filename=stage + "-python-" + str(index))


def test_boundary_rejects_a_host_native_payload_counterfactual(tmp_path):
    path = render(tmp_path)
    path.write_text(path.read_text().replace("%files\n", "%files\n    /unavailable/host.so /build-input/host.so\n", 1))
    with pytest.raises(boundary.Spec170BuildBoundaryError, match="WRONG_BUILD_BOUNDARY_HOST_BINARY_INPUT"):
        boundary.validate_definition(path)


def test_builder_consumes_certified_base_without_external_builds(tmp_path):
    text = render(tmp_path).read_text()
    stages = {s.name: s for s in boundary._parse_stages(text)}
    builder = stages['builder'].sections['post']
    assert '/opt/ndn-base/manifest/dependency-sdk.py verify' in builder
    assert '"/opt/ndn-base/lib/$library" "/opt/ndnsf-stage/lib/$library"' not in builder
    assert 'BASE_DEPENDENCY_IDENTITY_MISMATCH' in builder
    assert 'BASE_NATIVE_INPUT_IDENTITY_MISMATCH' in builder
    for forbidden in ['apt-get', '/src/nac-abe -B', '/src/onnx -B',
                      'cd /src/ndn-svs', 'cd /src/ndn-sd', 'install.sh',
                      '/build-input/wheels']:
        assert forbidden not in text
    assert 'BASE_RUNTIME_PACKAGE_CHANGED' in stages['final'].sections['post']
    assert '--ndn-svs-source-tree=' not in builder
    assert '--ndn-svs-build-tree=' not in builder
    for line in builder.splitlines():
        if 'export LD_LIBRARY_PATH=' in line:
            assert '/opt/ndn-base/sdk' not in line
    assert 'python3.10-dev' not in builder
    assert "Path(sysconfig.get_paths()['include'], 'Python.h').is_file()" in builder
    assert '-Wl,-rpath,/opt/ndnsf-di/current/lib' not in builder


def test_final_prefix_exposes_the_base_ndn_tools(tmp_path):
    text = render(tmp_path).read_text()
    stages = {stage.name: stage for stage in boundary._parse_stages(text)}
    final = stages['final'].sections['post']
    block = re.search(r'    for tool in nfd nfdc ndnsec; do\n.*?\n    done\n', final, re.S)
    assert block, 'release prefix tool loop missing'
    # The host control plane launches nfd/nfdc/ndnsec from the release prefix bin
    # in container mode and proves the native process by argv[0]/exe identity, so
    # the prefix must carry byte-identical copies instead of symlinks. Execute the
    # rendered loop against a temporary root to prove the copy contract.
    script = block.group(0).replace('/opt/', str(tmp_path) + '/')
    (tmp_path / 'ndnsf-di/current/bin').mkdir(parents=True)
    payloads = {}
    for tool in ('nfd', 'nfdc', 'ndnsec'):
        source = tmp_path / 'ndn-base/bin' / tool
        source.parent.mkdir(parents=True, exist_ok=True)
        payloads[tool] = ('#!/bin/sh\nexit 0\n', 0o755)
        source.write_text(payloads[tool][0])
        source.chmod(payloads[tool][1])
    subprocess.run(['/bin/sh', '-n'], input=script, text=True, check=True)
    subprocess.run(['/bin/sh', '-eu'], input=script, text=True, check=True)
    for tool, (content, mode) in payloads.items():
        link = tmp_path / 'ndnsf-di/current/bin' / tool
        assert link.is_file() and not link.is_symlink()
        assert link.read_text() == content
        assert stat.S_IMODE(link.stat().st_mode) == mode
    # A missing base tool must fail the image build, not degrade to PATH.
    (tmp_path / 'ndn-base/bin/nfdc').unlink()
    failed = subprocess.run(['/bin/sh', '-eu'], input=script, text=True,
                            capture_output=True)
    assert failed.returncode != 0
    # The copied payload is verified against its base identity in the image.
    restored = tmp_path / 'ndn-base/bin/nfdc'
    restored.parent.mkdir(parents=True, exist_ok=True)
    restored.write_text(payloads['nfdc'][0])
    restored.chmod(0o755)
    (tmp_path / 'ndnsf-di/current/bin/nfdc').unlink()
    subprocess.run(['/bin/sh', '-eu'], input=script, text=True, check=True)


def test_repository_tokenizer_build_uses_base_vendor_identity(tmp_path):
    text = render(tmp_path).read_text()
    assert '@BUNDLE@' not in text
    assert 'native/native-inputs.json /build-input/native/native-inputs.json' in text
    assert '--onnx-prefix=/opt/onnx' in text
    assert 'export NDNSF_CARGO_HOME=/opt/cargo-home' in text
    assert 'export NDNSF_RUST_PREFIX=/opt/rust' in text
    assert 'export NDNSF_TOKENIZER_BRIDGE_TARGET=/opt/ndnsf-build-work/tokenizer' in text
    assert "manifest['crate'][name]" in text


def test_builder_scratch_never_cleans_host_tmp_paths(tmp_path):
    text = render(tmp_path).read_text()
    builder = {s.name: s for s in boundary._parse_stages(text)}['builder'].sections['post']
    assert builder.index('export TMPDIR=/opt/ndnsf-build-work/tmp') < builder.index('dependency-sdk.py verify')
    assert 'unset TMPDIR' in builder
    for line in builder.splitlines():
        if line.strip().startswith('rm '):
            assert not re.search(r'(^|\s)/tmp(?:/|\s|$)', line)
    assert '/tmp/ndnsf-build-python' not in builder
    assert '/tmp/ndnsf-pc' not in builder


@pytest.mark.parametrize('mutation', ['none', 'base', 'crate'])
def test_native_input_preflight_rejects_base_or_crate_drift(tmp_path, mutation):
    # Execute the template's actual preflight with isolated filesystem inputs.
    native = tmp_path / 'native'
    native.mkdir()
    crate = tmp_path / 'crate'
    crate.mkdir()
    files = {}
    for name in ['Cargo.toml', 'Cargo.lock']:
        (crate / name).write_text(name)
        files[name] = 'sha256:' + hashlib.sha256((crate / name).read_bytes()).hexdigest()
    manifest = {'schema': 'ndnsf-native-build-inputs-v1',
                'onnxRevision': 'b8baa8446686496da4cc8fda09f2b6fe65c2a02c',
                'rustVersion': '1.90.0', 'crate': files}
    manifest_path = native / 'native-inputs.json'
    manifest_path.write_text(json.dumps(manifest))
    sha = hashlib.sha256(manifest_path.read_bytes()).hexdigest()
    sdk = tmp_path / 'dependency-sdk.json'
    sdk.write_text(json.dumps({'inputs': {'files': {
        'native/native-inputs.json': '0' * 64 if mutation == 'base' else sha}}}))
    if mutation == 'crate':
        (crate / 'Cargo.lock').write_text('different dependencies')
    snippets = re.findall(r"<<'PY'\n(.*?)\nPY(?:\n|$)", TEMPLATE.read_text(), re.S)
    snippet = next(s for s in snippets if 'BASE_NATIVE_INPUT_IDENTITY_MISMATCH' in s)
    snippet = snippet.replace('@NATIVE_DIGEST@', 'sha256:' + sha)
    snippet = snippet.replace('/build-input/native', str(native))
    snippet = snippet.replace('/opt/ndn-base/manifest/dependency-sdk.json', str(sdk))
    snippet = snippet.replace('/src/ndnsf/NDNSF-DistributedInference/cpp/adapters/qwen/tokenizer-bridge', str(crate))
    if mutation == 'none':
        exec(compile(snippet, 'native-preflight', 'exec'), {})
    else:
        with pytest.raises(AssertionError):
            exec(compile(snippet, 'native-preflight', 'exec'), {})
