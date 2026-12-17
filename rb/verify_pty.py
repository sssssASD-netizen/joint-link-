import binascii
import csv
import os
from pathlib import Path
import pty
import select
import signal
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
    assert (kind, size) in {(1, 0), (2, 1)}, header.hex(" ")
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
        if len(rows) >= expected_count and rows[-1]["host_enable"] is not None:
            return rows
        time.sleep(0.02)
    raise AssertionError(f"timed out waiting for {expected_count} CSV rows")


def receive_command(fd, expected_sequence):
    deadline = time.monotonic() + 3
    while True:
        kind, sequence, payload = read_frame(fd, deadline)
        assert sequence == expected_sequence, (sequence, expected_sequence)
        expected_sequence = (expected_sequence + 1) & 0xFF
        if kind == 2:
            enabled = payload[0]
            assert enabled in (0, 1), payload
            return enabled, expected_sequence


def verify(binary, path):
    master, slave = pty.openpty()
    process = None
    try:
        process = subprocess.Popen(
            [str(binary), os.ttyname(slave), str(path)],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
        )
        assert read_frame(master, time.monotonic() + 3) == (1, 0, b"")
        os.write(master, b"t=7 a=14 ")
        assert read_frame(master, time.monotonic() + 3) == (1, 1, b"")
        os.write(
            master,
            b"d=12 RUN c=1 s=0 h=0\r\n"
            b"boot message\n"
            b"t=4294967296 a=14 d=12 RUN c=1 s=0 h=0\n"
            b"t=8 a=15 d=13 SAFE c=0 s=1 h=0\n",
        )

        rows = wait_for_csv(path, 2)
        assert [row["t"] for row in rows] == ["7", "8"], rows
        assert [row["state"] for row in rows] == ["RUN", "SAFE"], rows
        assert [row["c"] for row in rows] == ["1", "0"], rows
        assert [row["d"] for row in rows] == ["12", "13"], rows
        expected_history = ["0", "0"]
        assert [row["host_enable"] for row in rows] == expected_history, rows

        expected_sequence = 2
        for tick, requested in enumerate((1, 0), start=9):
            process.stdin.write(f"{requested}\n")
            process.stdin.flush()

            # Report the value decoded from the serial frame, not the keyboard input.
            enabled, expected_sequence = receive_command(master, expected_sequence)
            assert enabled == requested, (enabled, requested)
            status = f"t={tick} a=15 d=0 SAFE c=1 s=0 h={enabled}\r\n"
            os.write(master, status.encode("ascii"))

            expected_history.append(str(requested))
            rows = wait_for_csv(path, len(expected_history))
            assert rows[-1]["t"] == str(tick), rows
            assert [row["host_enable"] for row in rows] == expected_history, rows

        # Keep consuming heartbeats for >500ms without sending valid status
        # to trigger a single "status timeout".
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

        # Send a valid status again to trigger "status recovered".
        os.write(master, b"t=11 a=15 d=0 RUN c=1 s=0 h=0\r\n")
        expected_history.append("0")
        rows = wait_for_csv(path, len(expected_history))
        assert rows[-1]["t"] == "11", rows

        process.send_signal(signal.SIGINT)
        output, _ = process.communicate(timeout=3)
        assert process.returncode == 0, (process.returncode, output)
        print(output, end="")
        lines = output.splitlines()
        assert lines.count("status timeout") == 1, lines
        assert lines.count("status recovered") == 1, lines
        assert lines.index("status timeout") < lines.index("status recovered"), lines
        print(
            "PASS: heartbeat, command-to-status readback (0 -> 1 -> 0), "
            "status timeout/recovery, clean exit"
        )
    finally:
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
    executable = Path(sys.argv[1] if len(sys.argv) >= 2 else "./gateway").resolve()
    with tempfile.TemporaryDirectory() as directory:
        verify(executable, Path(directory) / "status.csv")
