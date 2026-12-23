"""A connection that breaks under TLS. OpenSSL writes without MSG_NOSIGNAL, so a write to a closed connection raises SIGPIPE,
which ends the DuckDB CLI and every other program that does not ignore it."""

from __future__ import annotations

import os
import signal
import socket
import ssl
import struct
import subprocess
import threading
import time

import pytest

from conftest import popen, wait_for

RETRY_ONCE = "SET servicenow_max_retries = 1;"
SQL = "ATTACH '' AS sn (TYPE servicenow, SECRET sn); SELECT count(*) FROM sn.incident;"


class Peer:
    """Takes TLS connections; after the first request it says nothing, or resets the connection."""

    def __init__(self, ca, resets: bool) -> None:
        self.context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ca.issue_cert("localhost").configure_cert(self.context)
        self.resets = resets
        self.asked = 0
        self.held: list[ssl.SSLSocket] = []
        self.listener = socket.create_server(("127.0.0.1", 0))
        self.url = f"https://localhost:{self.listener.getsockname()[1]}"
        threading.Thread(target=self._accept, daemon=True).start()

    def _accept(self) -> None:
        while True:
            try:
                raw, _ = self.listener.accept()
            except OSError:
                return
            threading.Thread(target=self._serve, args=(raw,), daemon=True).start()

    def _serve(self, raw: socket.socket) -> None:
        try:
            tls = self.context.wrap_socket(raw, server_side=True)
            self.held.append(tls)
            tls.recv(65536)
            self.asked += 1
            if self.resets:
                time.sleep(0.2)
                tls.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
                tls.close()
        except OSError:
            pass

    def close(self) -> None:
        self.listener.close()
        for s in self.held:
            s.close()


@pytest.fixture
def peer(ca, tmp_path):
    peers = []
    pem = tmp_path / "ca.pem"
    ca.cert_pem.write_to_path(str(pem))

    def start(resets: bool) -> Peer:
        p = Peer(ca, resets)
        p.pre = f"SET servicenow_ca_cert_file = '{pem}'; {RETRY_ONCE}"
        peers.append(p)
        return p
    yield start
    for p in peers:
        p.close()


def end_of(p: subprocess.Popen) -> tuple[int, str]:
    _, err = p.communicate(timeout=30)
    assert p.returncode >= 0, f"DuckDB was killed by {signal.Signals(-p.returncode).name}"
    return p.returncode, err


def test_a_reset_connection_is_an_error_not_the_end_of_duckdb(peer):
    server = peer(resets=True)
    code, err = end_of(popen(SQL, server.url, server.pre))
    assert code == 1 and "failed after 2 attempts" in err and "Check that the instance is up and reachable" in err


def test_ctrl_c_while_waiting_for_an_answer_leaves_duckdb_alive(peer):
    server = peer(resets=False)
    p = popen(SQL, server.url, server.pre)
    wait_for(lambda: server.asked == 1)
    start = time.monotonic()
    p.send_signal(signal.SIGINT)
    code, _ = end_of(p)
    assert code == 1  # the CLI says nothing about an interrupt with -c
    assert time.monotonic() - start < 2


@pytest.mark.skipif(os.name == "nt", reason="POSIX signals")
def test_a_pipe_that_closes_still_ends_the_cli(server):
    """The signal is held back for our own writes only: `duckdb -c ... | head` ends as it always did."""
    p = popen("ATTACH '' AS sn (TYPE servicenow, SECRET sn); SELECT count(*) FROM sn.incident; SELECT * FROM range(10000000);", server.url)
    p.stdout.read(10)
    p.stdout.close()
    assert p.wait(timeout=60) == -signal.SIGPIPE
