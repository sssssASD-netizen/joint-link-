import binascii
import csv
import os
from pathlib import Path
import pty
import select
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time


def read_exact(fd, count, deadline):
    data = bytearray()
    while len(data) < count:
        remaining = deadline - time.monotonic()
        if remaining <= 0 or not select.select([fd], [], [], remaining)[0]:
            raise AssertionError("timed out waiting for the next frame")
        chunk = os.read(fd, count - len(data))
        if not chunk:
            raise AssertionError("virtual serial port closed mid-frame")
        data.extend(chunk)
    return bytes(data)


def read_frame(fd, deadline):
    header = read_exact(fd, 6, deadline)
    assert header[:3] == b"\xaa\x55\x01", header.hex(" ")
    kind, sequence, size = header[3:]
    assert size <= 16, header.hex(" ")
    payload_and_crc = read_exact(fd, size + 2, deadline)
    payload = payload_and_crc[:size]
    expected_crc = binascii.crc_hqx(header[2:] + payload, 0xFFFF)
    assert int.from_bytes(payload_and_crc[size:], "big") == expected_crc
    return kind, sequence, payload


def wait_for_csv(path, expected_count):
    deadline = time.monotonic() + 3
    while time.monotonic() < deadline:
        with path.open(newline="") as file:
            rows = list(csv.DictReader(file))
        if len(rows) >= expected_count and rows[-1]["s"] is not None:
            return rows
        time.sleep(0.02)
    raise AssertionError(f"timed out waiting for {expected_count} CSV rows")


def receive_until_type(fd, expected_type, expected_sequence):
    deadline = time.monotonic() + 3
    while True:
        kind, sequence, payload = read_frame(fd, deadline)
        assert sequence == expected_sequence, (sequence, expected_sequence)
        expected_sequence = (expected_sequence + 1) & 0xFF
        if kind == expected_type:
            return payload, expected_sequence


def pick_free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def verify(binary, path):
    master, slave = pty.openpty()
    process = None
    tcp_client = None
    tcp_port = pick_free_port()
    try:
        process = subprocess.Popen(
            [str(binary), os.ttyname(slave), str(path), str(tcp_port)],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
        )
        assert read_frame(master, time.monotonic() + 3) == (1, 0, b"")
        os.write(master, b"t=7 st=SAFE m=0 ")
        assert read_frame(master, time.monotonic() + 3) == (1, 1, b"")
        os.write(
            master,
            b"tgt=0 pos=0 vel=0 d=0 f=0x0000 s=0\r\n"
            b"boot message\n"
            b"t=8 st=BAD m=0 tgt=0 pos=0 vel=0 d=0 f=0x0000 s=0\n"
            b"t=8 st=FAULT m=0 tgt=0 pos=0 vel=0 d=0 f=0x0001 s=1\n",
        )

        rows = wait_for_csv(path, 2)
        assert [row["t"] for row in rows] == ["7", "8"], rows
        assert [row["st"] for row in rows] == ["SAFE", "FAULT"], rows
        assert [row["f"] for row in rows] == ["0x0000", "0x0001"], rows

        expected_sequence = 2

        # 1. 发送 c 清除故障 -> 状态回 SAFE
        process.stdin.write("c\n")
        process.stdin.flush()
        payload, expected_sequence = receive_until_type(master, 4, expected_sequence)
        assert payload == b"", payload
        os.write(master, b"t=9 st=SAFE m=0 tgt=0 pos=0 vel=0 d=0 f=0x0000 s=0\r\n")
        rows = wait_for_csv(path, 3)
        assert rows[-1]["st"] == "SAFE", rows[-1]

        # 2. 发送 t 0 -500 设定开环反转目标
        process.stdin.write("t 0 -500\n")
        process.stdin.flush()
        payload, expected_sequence = receive_until_type(master, 3, expected_sequence)
        mode, target = struct.unpack("<Bi", payload)
        assert (mode, target) == (0, -500), (mode, target)

        # 3. 发送 1 使能 -> RUN d=-500
        process.stdin.write("1\n")
        process.stdin.flush()
        payload, expected_sequence = receive_until_type(master, 2, expected_sequence)
        assert payload == b"\x01", payload
        os.write(master, b"t=10 st=RUN m=0 tgt=-500 pos=0 vel=0 d=-500 f=0x0000 s=0\r\n")
        rows = wait_for_csv(path, 4)
        assert rows[-1]["st"] == "RUN" and rows[-1]["d"] == "-500", rows[-1]

        # 4. 超时与恢复验证
        silent_deadline = time.monotonic() + 0.7
        noise_sent = False
        while time.monotonic() < silent_deadline:
            kind, sequence, payload = read_frame(master, time.monotonic() + 1)
            assert (kind, payload) == (1, b""), (kind, payload)
            assert sequence == expected_sequence, (sequence, expected_sequence)
            expected_sequence = (expected_sequence + 1) & 0xFF
            if not noise_sent:
                os.write(master, b"noise while silent\n")
                noise_sent = True

        os.write(master, b"t=11 st=RUN m=0 tgt=-500 pos=0 vel=0 d=-500 f=0x0000 s=0\r\n")
        rows = wait_for_csv(path, 5)
        assert rows[-1]["t"] == "11", rows

        # 5. TCP 远程控制与状态广播验证（含粘包测试：一次发两条命令）
        tcp_client = socket.create_connection(("127.0.0.1", tcp_port), timeout=3)
        tcp_client.sendall(b"t 0 400\n0\n")
        payload, expected_sequence = receive_until_type(master, 3, expected_sequence)
        mode, target = struct.unpack("<Bi", payload)
        assert (mode, target) == (0, 400), (mode, target)

        payload, expected_sequence = receive_until_type(master, 2, expected_sequence)
        assert payload == b"\x00", payload

        os.write(master, b"t=12 st=SAFE m=0 tgt=400 pos=0 vel=0 d=0 f=0x0000 s=0\r\n")
        tcp_data = tcp_client.recv(1024).decode("ascii")
        assert "t=12 st=SAFE m=0 tgt=400" in tcp_data, tcp_data
        tcp_client.close()
        tcp_client = None

        process.send_signal(signal.SIGINT)
        output, _ = process.communicate(timeout=3)
        assert process.returncode == 0, (process.returncode, output)
        print(output, end="")
        lines = output.splitlines()
        assert lines.count("status timeout") == 1, lines
        assert lines.count("status recovered") == 1, lines
        assert lines.index("status timeout") < lines.index("status recovered"), lines
        print("PASS: v1.0 protocol, clear_fault, target (-500), enable, timeout/recovery, TCP remote, clean exit")
    finally:
        if tcp_client is not None:
            tcp_client.close()
        if process is not None:
            if process.poll() is None:
                process.kill()
                process.wait()
            if process.stdin is not None:
                process.stdin.close()
            if process.stdout is not None:
                process.stdout.close()
        os.close(master)
        os.close(slave)


if __name__ == "__main__":
    executable = Path(sys.argv[1] if len(sys.argv) >= 2 else "./out/gateway").resolve()
    with tempfile.TemporaryDirectory() as directory:
        verify(executable, Path(directory) / "status.csv")
