"""Run a real client -> load balancer -> server session and a bad CRC request."""

import argparse
import os
from pathlib import Path
import socket
import struct
import subprocess
import tempfile
import time
import zlib


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def wait_for_port(port, process):
    for _ in range(100):
        if process.poll() is not None:
            raise AssertionError(f"process exited: {process.returncode}")
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.1):
                return
        except OSError:
            time.sleep(0.05)
    raise AssertionError(f"port {port} did not open")


def read_reply(sock):
    chunks = []
    while chunk := sock.recv(65536):
        chunks.append(chunk)
    reply = b"".join(chunks)
    assert len(reply) >= 5
    assert zlib.crc32(reply[:-4]) == struct.unpack("!I", reply[-4:])[0]
    return reply[0], reply[1:-4]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--bin-dir", required=True, type=Path)
    args = parser.parse_args()
    suffix = ".exe" if os.name == "nt" else ""
    server_port, lb_port = free_port(), free_port()
    while lb_port == server_port:
        lb_port = free_port()
    with tempfile.TemporaryDirectory(prefix="ttdb-integration-") as directory:
        work = Path(directory)
        (work / "program.trace").write_text(
            "func foo b\nset a 10\nadd b a\nfunc_end\n"
            "func main\nset k 10\ncall foo k\nfunc_end\n"
        )
        (work / "invalid.trace").write_text(
            "func main\nfunc nested\nfunc_end\nfunc_end\n"
        )
        server = subprocess.Popen(
            [str(args.bin_dir / ("server" + suffix)), str(server_port)], cwd=work
        )
        try:
            wait_for_port(server_port, server)
            lb = subprocess.Popen(
                [str(args.bin_dir / ("load_balancer" + suffix)),
                 "127.0.0.1", str(server_port), str(lb_port)], cwd=work
            )
            try:
                wait_for_port(lb_port, lb)
                result = subprocess.run(
                    [str(args.bin_dir / ("client" + suffix)),
                     "127.0.0.1", str(lb_port)],
                    cwd=work,
                    input="start program.trace\nstart invalid.trace\n"
                          "next\njmp next 4\nprv\nquit\n",
                    text=True,
                    capture_output=True,
                    timeout=20,
                )
                assert result.returncode == 0, result.stderr
                assert "Step 1/" in result.stdout, result.stdout
                assert "invalid source program" in result.stdout, result.stdout
                assert "Step 2/" in result.stdout, result.stdout
                assert "k = 20" in result.stdout, result.stdout
                assert "damaged" not in result.stdout, result.stdout

                with socket.create_connection(("127.0.0.1", lb_port), timeout=10) as sock:
                    sock.settimeout(10)
                    sock.sendall(b"\x00bad source" + b"\x00\x00\x00\x00")
                    sock.shutdown(socket.SHUT_WR)
                    status, body = read_reply(sock)
                    assert status == 1 and b"checksum" in body, body
            finally:
                lb.terminate()
                lb.wait(timeout=5)
        finally:
            server.terminate()
            server.wait(timeout=5)
    print("integration passed")


if __name__ == "__main__":
    main()
