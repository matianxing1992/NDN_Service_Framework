"""Compile the production Core digest helper and compare its wire identity."""

import hashlib
from pathlib import Path
import shlex
import subprocess

import pytest

ROOT = Path(__file__).resolve().parents[2]

PROBE_SOURCE = """\
#include <ndn-service-framework/detail/digest.hpp>

#include <cstdint>
#include <iostream>
#include <iterator>
#include <string>

int
main()
{
  const std::string input((std::istreambuf_iterator<char>(std::cin)), {});
  const ndn::span<const std::uint8_t> payload(
    reinterpret_cast<const std::uint8_t*>(input.data()), input.size());
  using ndn_service_framework::detail::sha256DigestString;
  if (payload.size() > 1024 * 1024) {
    struct Cancelled {};
    int calls = 0;
    try {
      sha256DigestString(payload, [&] {
        if (++calls == 2) throw Cancelled{};
      });
      return 1;
    }
    catch (const Cancelled&) {
    }
  }
  std::cout << sha256DigestString(payload, [] {}) << "\\n"
            << sha256DigestString(payload)
            << "\\n";
}
"""


@pytest.fixture(scope="module")
def digest_probe(tmp_path_factory):
    output = tmp_path_factory.mktemp("core-digest-probe")
    source = output / "probe.cpp"
    source.write_text(PROBE_SOURCE)
    flags = shlex.split(subprocess.check_output(
        ["pkg-config", "--cflags", "--libs", "libndn-cxx"], text=True))
    if "-lcrypto" not in flags:
        flags.append("-lcrypto")
    binary = output / "probe"
    build = subprocess.run(["/usr/bin/g++", "-B/usr/bin", "-std=c++17",
                            "-I", str(ROOT), str(source), "-o", str(binary), *flags],
                           capture_output=True, text=True, timeout=60)
    assert build.returncode == 0, build.stderr
    return binary


@pytest.mark.parametrize("payload", [b"", b"abc", bytes(range(256)), b"assignment" * 3072,
                                     b"x" * (1024 * 1024 + 1)],
                         ids=["empty", "ascii", "binary", "external-assignment", "two-chunks"])
def test_streaming_and_one_shot_emit_identical_canonical_digest(digest_probe, payload):
    result = subprocess.run([str(digest_probe)], input=payload, capture_output=True,
                            check=True, timeout=10)
    expected = "sha256:" + hashlib.sha256(payload).hexdigest()
    assert result.stdout.decode().splitlines() == [expected, expected]
