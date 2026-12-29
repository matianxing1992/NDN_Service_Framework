from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / "ndn-service-framework/CertificateBootstrap.cpp"


def test_certificate_bootstrap_signed_interest_keeps_parameters_digest_last() -> None:
    source = SOURCE.read_text(encoding="utf-8")
    start = source.index("const auto parameters = encryptedRequest.wireEncode();")
    end = source.index("face.expressInterest(", start)
    snippet = source[start:end]

    name = snippet.index('makeControlRpcName(controllerPrefix, "CERTBOOTSTRAP", parameters,')
    parameters = snippet.index("interest.setApplicationParameters(parameters);")
    v03 = snippet.index("signingInfo.setSignedInterestFormat(ndn::security::SignedInterestFormat::V03);")
    sign = snippet.index("keyChain.sign(interest, signingInfo);")
    assert name < parameters < v03 < sign
