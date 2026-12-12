"""Exercise the installed framed xrdp-chansrv in a disposable Linux container."""
import argparse
from contextlib import ExitStack, closing
import os
from pathlib import Path
import socket
import struct
import subprocess
import tempfile
import time


def words(*v):
    return struct.pack("<" + "I" * len(v), *v)


def exact(sock, n):
    block = bytearray()
    while len(block) < n:
        part = sock.recv(n - len(block))
        if not part:
            raise RuntimeError("channel-ended")
        block.extend(part)
    return bytes(block)


def wire(kind, payload):
    return words(0, 16 + len(payload), kind, 8 + len(payload)) + payload


def message(sock, kind):
    version, n, identifier, inner = struct.unpack("<4I", exact(sock, 16))
    if (version, identifier, inner + 8) != (0, kind, n) or not 16 <= n <= 1200000:
        raise RuntimeError("unexpected-chansrv-frame")
    return exact(sock, n - 16)


def ready(path, process):
    for _ in range(150):
        if process.poll() is not None:
            raise RuntimeError("test-process-ended")
        if path.is_socket():
            return
        time.sleep(.02)
    raise RuntimeError("test-endpoint-unavailable")


def end(process):
    process.terminate()
    try:
        process.wait(timeout=3)
    except subprocess.TimeoutExpired:
        process.kill()
        process.wait(timeout=3)


def connect(path, process):
    sock = socket.socket(socket.AF_UNIX)
    try:
        sock.settimeout(4)
        sock.connect(str(path))
        pid, uid, _ = struct.unpack("3i", sock.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
        if not (pid == process.pid and uid == os.getuid()):
            raise RuntimeError("foreign-test-endpoint")
        return sock
    except BaseException:
        sock.close()
        raise


def open_channel(stack, api_path, process, server, wire_id, *, priority=1):
    api = stack.enter_context(closing(connect(api_path, process)))
    api.sendall(struct.pack("=III372s", 2, 0, priority, b"FRAME-TEST"))
    create = message(server, 12)
    n, = struct.unpack_from("<I", create)
    if create[4:4 + n] != b"FRAME-TEST":
        raise RuntimeError("unexpected-listener")
    flags, local = struct.unpack_from("<II", create, 4+n)
    if flags != priority:
        raise RuntimeError("bad-create-flags")
    fields = (local, 0) if wire_id is None else (local, 0, wire_id)
    server.sendall(wire(13, words(*fields)))
    reply = struct.pack("=II", 0, wire_id if wire_id is not None else 0xffffffff)
    if exact(api, len(reply)) != reply:
        raise RuntimeError("wire-id-or-create-status")
    return api, local


def check_wts_echo(simple, env, server):
    """Run the existing WTS example unchanged, acting as its ECHO peer."""
    client = subprocess.Popen([simple, "echo"], env=env)
    try:
        create = message(server, 12)
        if create[:-4] != words(4) + b"ECHO" + words(1):
            raise RuntimeError("echo-create")
        cid, = struct.unpack_from("<I", create, len(create) - 4)
        server.sendall(wire(13, words(cid, 0, 45)))
        # simple.c writes 8192 bytes in blocks of up to 1700 bytes.
        data = bytes(range(256)) * 32
        for offset in range(0, len(data), 1700):
            block = data[offset:offset + 1700]
            if len(block) > 1590:
                if message(server, 16) != words(cid, 1590, len(block)) + block[:1590]:
                    raise RuntimeError("echo-data-first")
                server.sendall(wire(17, words(cid, len(block)) + block[:1590]))
                block = block[1590:]
            if message(server, 18) != words(cid, len(block)) + block:
                raise RuntimeError("echo-data")
            server.sendall(wire(19, words(cid) + block))
        if message(server, 14) != words(cid) or client.wait(timeout=4) != 0:
            raise RuntimeError("echo-close")
        server.sendall(wire(15, words(cid)))
    finally:
        end(client)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--isolated-container", required=True, action="store_true")
    parser.add_argument("--chansrv", default="/usr/bin/xrdp-chansrv")
    parser.add_argument("--simple", help="also run the built xrdp-xrdpapi-simple ECHO client")
    args = parser.parse_args()
    if not Path("/.dockerenv").is_file() or os.getuid() == 0:
        raise SystemExit("Use a non-root identity in a disposable test container.")
    display = 239
    directory = Path("/run/xrdp") / str(os.getuid())
    api = directory / f"xrdpapi_X11-{display}"
    chansrv = directory / f"xrdp_chansrv_socket_X11-{display}"
    x_socket = Path(f"/tmp/.X11-unix/X{display}")
    if any(p.exists() for p in (api, chansrv, x_socket)):
        raise SystemExit("Dedicated test endpoints are already in use.")
    with ExitStack() as stack:
        tmp = stack.enter_context(tempfile.TemporaryDirectory())
        env = dict(os.environ, DISPLAY=f":{display}", XDG_DATA_HOME=tmp, HOME=tmp)
        x = subprocess.Popen(["/usr/bin/Xvfb", env["DISPLAY"], "-nolisten", "tcp"],
                             env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        stack.callback(end, x)
        ready(x_socket, x)
        proc = subprocess.Popen([args.chansrv], env=env,
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        stack.callback(end, proc)
        ready(chansrv, proc)
        ready(api, proc)
        server = stack.enter_context(closing(connect(chansrv, proc)))
        endpoint, local = open_channel(stack, api, proc, server, 33)
        if args.simple:
            check_wts_echo(args.simple, env, server)
        other, other_id = open_channel(stack, api, proc, server, 41)
        if other_id == local:
            raise RuntimeError("two-accepted-channels-share-a-local-id")
        server.sendall(wire(19, words(other_id) + b"other") +
                       wire(19, words(local) + b"one"))
        if exact(endpoint, 7) != words(3) + b"one" or exact(other, 9) != words(5) + b"other":
            raise RuntimeError("crossed-channels")
        other.sendall(words(0))
        if message(server, 14) != words(other_id):
            raise RuntimeError("other-close-request")
        server.sendall(wire(15, words(other_id)))
        if exact(other, 4) != words(0):
            raise RuntimeError("other-close")
        other.close()
        # Do not silently interpret unframed bytes as length prefixes.
        with closing(connect(api, proc)) as old:
            old.sendall(struct.pack("=III372s", 1, 0, 1, b"FRAME-TEST"))
            if old.recv(1) != b"":
                raise RuntimeError("unframed-dvc-accepted")
        # A server without a wire ID is distinct from an old local client.
        medium, mid = open_channel(stack, api, proc, server, None, priority=2)
        server.sendall(wire(19, words(mid) + b"two"))
        if exact(medium, 7) != words(3) + b"two":
            raise RuntimeError("medium-priority-data")
        medium.close()
        if message(server, 14) != words(mid):
            raise RuntimeError("medium-priority-close")
        server.sendall(wire(15, words(mid)))
        # One fragmented DVC and a separate complete message, deliberately coalesced on IPC.
        server.sendall(wire(17, words(local, 6) + b"ab") +
                       wire(19, words(local) + b"cdef") +
                       wire(19, words(local) + b"end"))
        if exact(endpoint, 17) != words(6) + b"abcdef" + words(3) + b"end":
            raise RuntimeError("receive-framing")
        # Splits and adjacent frames on the Unix stream remain two distinct DVC messages.
        payload = bytes(1800)
        tx = words(len(payload)) + payload + words(3) + b"end"
        endpoint.sendall(tx[:2])
        endpoint.sendall(tx[2:444])
        endpoint.sendall(tx[444:])
        if (message(server, 16) != words(local, 1590, 1800) + payload[:1590]
                or message(server, 18) != words(local, 210) + payload[1590:]
                or message(server, 18) != words(local, 3) + b"end"):
            raise RuntimeError("send-framing")
        endpoint.sendall(words(0))
        if message(server, 14) != words(local):
            raise RuntimeError("close-request")
        server.sendall(wire(15, words(local)))
        if exact(endpoint, 4) != words(0):
            raise RuntimeError("missing-explicit-close-ack")
        endpoint.close()
        partial, cid = open_channel(stack, api, proc, server, 36)
        server.sendall(wire(17, words(cid, 6) + b"ab"))
        if exact(partial, 6) != words(6) + b"ab":
            raise RuntimeError("partial-prefix")
        partial.sendall(words(0))
        if message(server, 14) != words(cid):
            raise RuntimeError("partial-close-request")
        server.sendall(wire(15, words(cid)))
        if partial.recv(4) != b"":
            raise RuntimeError("ack-inside-partial-message")
        remote, cid = open_channel(stack, api, proc, server, 34)
        server.sendall(wire(15, words(cid)))
        if remote.recv(4) != b"":
            raise RuntimeError("unsolicited-close-ack")
        lost, cid = open_channel(stack, api, proc, server, 35)
        server.close()
        if lost.recv(4) != b"":
            raise RuntimeError("stale-channel-after-disconnect")
        print("PASS framed DVC creation, wire ID, bidirectional fragmentation, explicit close, peer close, disconnect")


if __name__ == "__main__":
    main()
