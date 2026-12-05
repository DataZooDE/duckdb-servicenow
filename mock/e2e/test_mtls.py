"""mTLS: a client certificate on every connection, the token endpoint included (docs/design/phase-11-logins.md §1.3)."""

from __future__ import annotations

import ssl

import pytest

from conftest import Server


@pytest.fixture
def mtls(ca, tmp_path):
    """A mock over HTTPS that refuses connections without a client certificate of `ca`; and that certificate."""
    pem = tmp_path / "ca.pem"
    ca.cert_pem.write_to_path(str(pem))
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ca.issue_cert("localhost").configure_cert(ctx)
    ctx.verify_mode = ssl.CERT_REQUIRED
    ctx.load_verify_locations(cadata=ca.cert_pem.bytes().decode())
    server = Server(ctx, verify=False)
    server.control.close()  # the control client needs a certificate, too
    client = ca.issue_cert("duckdb-client")
    cert, key = tmp_path / "client.crt", tmp_path / "client.key"
    client.cert_chain_pems[0].write_to_path(str(cert))
    client.private_key_pem.write_to_path(str(key))
    other = ca.issue_cert("other")
    other_key = tmp_path / "other.key"
    other.private_key_pem.write_to_path(str(other_key))
    server.ca_file, server.cert, server.key, server.other_key = str(pem), str(cert), str(key), str(other_key)
    yield server
    server.httpd.shutdown()


def secret(server, provider: str = "", extra: str = "") -> str:
    login = ("PROVIDER oauth_client_credentials, CLIENT_ID 'mock-client', CLIENT_SECRET 'mock-secret'" if provider == "cc"
             else "USERNAME 'admin', PASSWORD 'mockpass'")
    return (f"SET servicenow_ca_cert_file = '{server.ca_file}'; CREATE SECRET m (TYPE servicenow, INSTANCE '{server.url}', "
            f"{login}{extra}); ATTACH '' AS m (TYPE servicenow, SECRET m);")


def test_a_client_certificate_opens_the_door(mtls, run):
    extra = f", CLIENT_CERT_PATH '{mtls.cert}', CLIENT_KEY_PATH '{mtls.key}'"
    rc, out, err = run(secret(mtls, extra=extra) + " SELECT count(*) > 0 FROM m.incident;", mtls.url)
    assert rc == 0, err
    assert out.split()[-1] == "true"


def test_the_token_endpoint_gets_the_certificate_too(mtls, run):
    extra = f", CLIENT_CERT_PATH '{mtls.cert}', CLIENT_KEY_PATH '{mtls.key}'"
    rc, out, err = run(secret(mtls, "cc", extra) + " SELECT count(*) > 0 FROM m.incident;", mtls.url)
    assert rc == 0, err
    assert out.split()[-1] == "true"


def test_without_a_certificate_the_advice_names_it(mtls, run):
    rc, _, err = run(secret(mtls) + " SELECT count(*) FROM m.incident;", mtls.url)
    assert rc != 0
    assert "CLIENT_CERT_PATH" in err, err


def test_a_key_of_another_certificate_is_refused_at_create_secret(mtls, run):
    extra = f", CLIENT_CERT_PATH '{mtls.cert}', CLIENT_KEY_PATH '{mtls.other_key}'"
    rc, _, err = run(secret(mtls, extra=extra), mtls.url)
    assert rc != 0
    assert "CLIENT_KEY_PATH does not belong to CLIENT_CERT_PATH" in err, err


def test_a_certificate_without_its_key_is_refused(mtls, run):
    rc, _, err = run(secret(mtls, extra=f", CLIENT_CERT_PATH '{mtls.cert}'"), mtls.url)
    assert rc != 0
    assert "CLIENT_CERT_PATH and CLIENT_KEY_PATH go together" in err, err
