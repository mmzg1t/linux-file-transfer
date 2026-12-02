"""Linux integration checks: python3 test_transfer.py --bin-dir build."""
import argparse
import os
from pathlib import Path
import socket
import struct
import subprocess
import threading
import tempfile
import time


def receive_exact(connection, length):
    result = bytearray()
    while len(result) < length:
        block = connection.recv(length - len(result))
        if not block:
            raise AssertionError("Incomplete server response")
        result.extend(block)
    return bytes(result)


def metadata(name, size):
    return struct.pack("!4sHI", b"LFT2", len(name), size) + name


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin-dir", default="build")
    args = parser.parse_args()
    bin_dir = Path(args.bin_dir).resolve()
    server_path = bin_dir / "file_server"
    client_path = bin_dir / "file_client"
    if not server_path.is_file() or not client_path.is_file():
        parser.error("Build file_server and file_client first")

    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]

    def connect():
        return socket.create_connection(("127.0.0.1", port), timeout=5)

    with tempfile.TemporaryDirectory(prefix="lft2-test-") as directory:
        root = Path(directory)
        uploads = root / "uploads"
        uploads.mkdir()
        source = root / "source"
        source.mkdir()
        with (root / "server.log").open("wb") as log:
            server = subprocess.Popen(
                [str(server_path), "--port", str(port), "--dir", str(uploads),
                 "--timeout", "2", "--log", str(root / "events.log")],
                stdout=log, stderr=log)
            count = 0

            def passed(description):
                nonlocal count
                count += 1
                print("PASS: " + description, flush=True)

            def run_client(path, success=True, message=None):
                result = subprocess.run(
                    [str(client_path), "--host", "127.0.0.1", "--port",
                     str(port), "--file", str(path)],
                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=10)
                output = (result.stdout + result.stderr).decode("utf-8", "replace")
                assert (result.returncode == 0) == success, output
                if message:
                    assert message in output, output
                if success:
                    assert "progress=100.0%" in output, output
                    assert "state=server-confirmed" in output, output
                return output

            def rejected_header(header, expected):
                with connect() as connection:
                    connection.sendall(header)
                    assert receive_exact(connection, 1) == bytes([expected])

            try:
                deadline = time.monotonic() + 5
                while True:
                    if server.poll() is not None:
                        raise AssertionError("Server exited during startup")
                    try:
                        with connect():
                            pass
                        break
                    except OSError:
                        if time.monotonic() >= deadline:
                            raise AssertionError("Server did not start")
                        time.sleep(0.05)

                for name, data in [
                    ("example.txt", b"Hello Linux!\n"),
                    ("empty.dat", b""),
                    ("binary.dat", bytes(range(256)) * 53),
                    ("space name.txt", b"spaces"),
                    ("中文.txt", "文件内容".encode("utf-8")),
                    ("x" * 255, b"maximum-length basename"),
                ]:
                    path = source / name
                    path.write_bytes(data)
                    run_client(path)
                    assert (uploads / name).read_bytes() == data
                    passed("basename preserved and bytes match: " + name)

                original = (uploads / "example.txt").read_bytes()
                (source / "example.txt").write_bytes(b"must not replace original")
                run_client(source / "example.txt", success=False,
                           message="File already exists")
                assert (uploads / "example.txt").read_bytes() == original
                passed("duplicate rejected; original unchanged")

                for name in [b"../escape.txt", b"a/b", b"a\\b", b".", b"..",
                             b"nul\0name", b"line\nname", b".upload-reserved"]:
                    rejected_header(metadata(name, 0), 1)
                assert not (root / "escape.txt").exists()
                passed("server rejects invalid names")

                rejected_header(struct.pack("!4sHI", b"LFT2", 0, 0), 1)
                rejected_header(struct.pack("!4sHI", b"LFT2", 256, 0), 1)
                rejected_header(struct.pack("!4sHI", b"LFT2", 1, 64 * 1024 * 1024 + 1), 3)
                rejected_header(b"OLD!", 5)
                passed("bad lengths, oversized files and wrong protocol rejected")

                (uploads / "existing-dir").mkdir()
                (uploads / "dangling-link").symlink_to(root / "missing")
                for name in [b"existing-dir", b"dangling-link"]:
                    rejected_header(metadata(name, 0), 2)
                passed("directories and dangling symlinks are protected")

                payload = os.urandom(5000)
                with connect() as connection:
                    for value in metadata(b"fragmented.bin", len(payload)):
                        connection.sendall(bytes([value]))
                    assert receive_exact(connection, 1) == b"\x00"
                    for start in range(0, len(payload), 17):
                        connection.sendall(payload[start:start + 17])
                    assert receive_exact(connection, 1) == b"\x00"
                assert (uploads / "fragmented.bin").read_bytes() == payload
                passed("fragmented header and body are accumulated")

                with connect() as connection:
                    connection.sendall(metadata(b"interrupted.bin", 8192))
                    assert receive_exact(connection, 1) == b"\x00"
                    connection.sendall(b"short body")
                # A successful next upload means the serial server completed
                # cleanup of the interrupted request before this assertion.
                path = source / "after-interruption.txt"
                path.write_bytes(b"still running")
                run_client(path)
                assert not (uploads / "interrupted.bin").exists()
                assert not list(uploads.glob(".upload-*"))
                passed("interruption cleans up; server continues")

                with connect() as connection:
                    connection.sendall(metadata(b"raced.txt", 3))
                    assert receive_exact(connection, 1) == b"\x00"
                    (uploads / "raced.txt").write_bytes(b"created after READY")
                    connection.sendall(b"new")
                    assert receive_exact(connection, 1) == b"\x02"
                assert (uploads / "raced.txt").read_bytes() == b"created after READY"
                assert not list(uploads.glob(".upload-*"))
                passed("target created during upload is never overwritten")

                run_client(source / "does-not-exist.txt", success=False)
                with (source / "too-large.bin").open("wb") as output:
                    output.truncate(64 * 1024 * 1024 + 1)
                run_client(source / "too-large.bin", success=False)
                passed("client rejects missing and oversized files")

                with connect() as connection:
                    started = time.monotonic()
                    connection.sendall(b"L")
                    assert receive_exact(connection, 1) == b"\x06"
                    assert 1.5 <= time.monotonic() - started < 5
                passed("incomplete header times out instead of hanging")

                with connect() as connection:
                    connection.sendall(metadata(b"timed-out.bin", 8192))
                    assert receive_exact(connection, 1) == b"\x00"
                    connection.sendall(b"partial")
                    assert receive_exact(connection, 1) == b"\x06"
                path = source / "after-timeout.txt"
                path.write_bytes(b"still serving after timeout")
                run_client(path)
                assert not (uploads / "timed-out.bin").exists()
                assert not list(uploads.glob(".upload-*"))
                events = (root / "events.log").read_text(encoding="utf-8")
                assert "phase=receive" in events and "received=7/8192" in events
                assert "peer=127.0.0.1:" in events and "status=6" in events
                passed("body timeout logs exact progress, removes partial file and continues")

                def fake_server_check(mode):
                    errors = []
                    with socket.socket() as listener:
                        listener.bind(("127.0.0.1", 0))
                        listener.listen(1)
                        listener.settimeout(5)
                        fake_port = listener.getsockname()[1]

                        def serve():
                            try:
                                with listener.accept()[0] as connection:
                                    connection.settimeout(5)
                                    header = receive_exact(connection, 10)
                                    magic, name_size, body_size = struct.unpack("!4sHI", header)
                                    assert magic == b"LFT2"
                                    receive_exact(connection, name_size)
                                    if mode == "approval":
                                        time.sleep(1.8)
                                        return
                                    connection.sendall(b"\x00")
                                    if mode == "reset":
                                        connection.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER,
                                                              struct.pack("ii", 1, 0))
                                        return
                                    receive_exact(connection, body_size)
                                    time.sleep(1.8)
                            except Exception as error:
                                errors.append(error)

                        worker = threading.Thread(target=serve, daemon=True)
                        worker.start()
                        result = subprocess.run(
                            [str(client_path), "--host", "127.0.0.1", "--port", str(fake_port),
                             "--file", str(source / "binary.dat"), "--timeout", "1"],
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=6)
                        worker.join(timeout=6)
                        assert not worker.is_alive() and not errors, errors
                        output = (result.stdout + result.stderr).decode("utf-8", "replace")
                        assert result.returncode != 0 and "phase=complete" not in output, output
                        if mode == "approval":
                            assert "phase=approval" in output and "timeout" in output, output
                        elif mode == "confirmation":
                            assert "progress=100.0%" in output, output
                            assert "phase=confirmation" in output and "timeout" in output, output

                for mode in ["approval", "confirmation", "reset"]:
                    fake_server_check(mode)
                passed("client handles approval/final-response timeout and connection reset")

                with socket.socket() as reserved:
                    reserved.bind(("127.0.0.1", 0))
                    result = subprocess.run(
                        [str(client_path), "--host", "127.0.0.1", "--port",
                         str(reserved.getsockname()[1]), "--file", str(source / "binary.dat"),
                         "--timeout", "1", "--log", str(root / "client.log")],
                        stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=5)
                assert result.returncode != 0
                client_log = (root / "client.log").read_text(encoding="utf-8")
                assert "phase=connect" in client_log and "ERROR" in client_log
                for invalid in ["0", "-1", "3601", "abc"]:
                    result = subprocess.run(
                        [str(client_path), "--host", "127.0.0.1", "--port", str(port),
                         "--file", str(source / "binary.dat"), "--timeout", invalid],
                        stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=5)
                    assert result.returncode != 0
                passed("refused connections, log files and invalid timeout arguments")

                # Make buffered file output fail deterministically, without
                # needing a full disk or depending on the test user's UID.
                import resource
                import signal

                def limit_file_output():
                    resource.setrlimit(resource.RLIMIT_FSIZE, (0, 0))
                    signal.signal(signal.SIGXFSZ, signal.SIG_IGN)

                with socket.socket() as probe:
                    probe.bind(("127.0.0.1", 0))
                    limited_port = probe.getsockname()[1]
                limited_dir = root / "limited"
                limited_dir.mkdir()
                limited = subprocess.Popen(
                    [str(server_path), "--port", str(limited_port), "--dir", str(limited_dir),
                     "--timeout", "2"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                    preexec_fn=limit_file_output)
                try:
                    deadline = time.monotonic() + 5
                    while True:
                        try:
                            connection = socket.create_connection(("127.0.0.1", limited_port), timeout=5)
                            break
                        except OSError:
                            assert limited.poll() is None and time.monotonic() < deadline
                            time.sleep(0.05)
                    with connection:
                        connection.sendall(metadata(b"cannot-write.txt", 1))
                        assert receive_exact(connection, 1) == b"\x00"
                        connection.sendall(b"x")
                        assert receive_exact(connection, 1) == b"\x04"
                    assert not (limited_dir / "cannot-write.txt").exists()
                    assert not list(limited_dir.glob(".upload-*"))
                    assert limited.poll() is None
                finally:
                    limited.terminate()
                    limited.wait(timeout=5)
                passed("buffered disk-write failure is detected before publish and cleaned up")

                print("All {} checks passed.".format(count))
            except Exception:
                log.flush()
                print((root / "server.log").read_text(encoding="utf-8", errors="replace"))
                if (root / "events.log").exists():
                    print((root / "events.log").read_text(encoding="utf-8", errors="replace"))
                raise
            finally:
                server.terminate()
                try:
                    server.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    server.kill()
                    server.wait()


if __name__ == "__main__":
    main()
