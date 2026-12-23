"""Run with python3 tests/test_loopback.py [path/to/linux_client_adapter]."""

import socket
import struct
import subprocess
import sys
import time
import unittest
from pathlib import Path


ADAPTER = Path(__file__).resolve().parent.parent / "build" / "linux_client_adapter"
LOOPBACK = "127.0.0.1"
CLIENT = (LOOPBACK, 5050)
BROADCAST = ("127.255.255.255", CLIENT[1])
SERVER_PORT = 8080

VERSION = 3
REG_REQ, ACK, START_TEST, TEST_DATA, TEST_DONE, REINIT = (
    0x01, 0x02, 0x06, 0x08, 0x09, 0x0C
)
START = struct.Struct("!BBQHHH")
DATA = struct.Struct("!BBHIQB")
DONE = struct.Struct("!BBQQ")
MAX_PAYLOAD = 65507

US_PER_S = 1_000_000
START_LEAD_US = 1_250_000
WINDOW_TOLERANCE_US = 5_000
RATE = 20
IO_TIMEOUT = 4.0


def simulated_tsf_us():
    return time.clock_gettime_ns(time.CLOCK_MONOTONIC) // 1_000


def control(msg_type, *body):
    return bytes((VERSION, msg_type, *body))


class LoopbackTest(unittest.TestCase):
    def start_adapter(self, *, broadcast=False, tag=None):
        self.server = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.addCleanup(self.server.close)
        # Linux delivers loopback broadcasts to the wildcard listener, not a
        # socket bound only to 127.0.0.1. Use one server socket for both paths.
        if broadcast:
            self.server.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        self.server.bind(("" if broadcast else LOOPBACK, SERVER_PORT))

        command = [str(ADAPTER), "--server-ip", LOOPBACK]
        if not broadcast:
            command.extend(("--bind-ip", LOOPBACK))
        if tag is not None:
            command.extend(("--tag", str(tag)))
        self.adapter = subprocess.Popen(command, stdin=subprocess.DEVNULL)
        self.addCleanup(self.reap_adapter)

    def reap_adapter(self):
        if self.adapter.poll() is None:
            self.adapter.kill()
        self.adapter.wait(timeout=IO_TIMEOUT)

    def receive(self, expected, deadline=None):
        remaining = IO_TIMEOUT if deadline is None else deadline - time.monotonic()
        if remaining <= 0:
            self.fail(f"deadline expired while waiting for {expected}")
        self.server.settimeout(remaining)
        try:
            packet, source = self.server.recvfrom(65535)
        except socket.timeout:
            self.fail(f"timed out waiting for {expected}; adapter exit={self.adapter.poll()}")
        received_us = simulated_tsf_us()
        received_at = time.monotonic()
        self.assertEqual(source, CLIENT, f"unexpected source while waiting for {expected}")
        return packet, received_us, received_at

    def expect(self, msg_type, *body):
        expected = control(msg_type, *body)
        packet, _, _ = self.receive(expected.hex())
        self.assertEqual(packet, expected)

    def register(self):
        self.expect(REG_REQ)
        self.server.sendto(control(ACK, REG_REQ), CLIENT)

    def arm_test(self, start_tsf_us, size):
        self.server.sendto(START.pack(VERSION, START_TEST, start_tsf_us, 1, RATE, size), CLIENT)
        self.expect(ACK, START_TEST)

    def collect_report(self, start_tsf_us, size, tag):
        end_tsf_us = start_tsf_us + US_PER_S
        deadline = time.monotonic() + IO_TIMEOUT
        timestamps = []
        while True:
            packet, received_us, received_at = self.receive("TEST_DATA or TEST_DONE", deadline)
            if packet[:2] == control(TEST_DONE):
                break

            self.assertEqual(packet[:2], control(TEST_DATA))
            self.assertEqual(len(packet), size)
            _, _, padding, seq, tx_tsf_us, packet_tag = DATA.unpack_from(packet)
            self.assertEqual(padding, size - DATA.size)
            self.assertEqual(seq, len(timestamps))
            self.assertEqual(packet_tag, tag)
            self.assertFalse(any(packet[DATA.size:]), f"nonzero padding in packet {seq}")
            self.assertGreaterEqual(tx_tsf_us, start_tsf_us - WINDOW_TOLERANCE_US)
            self.assertLess(tx_tsf_us, end_tsf_us + WINDOW_TOLERANCE_US)
            self.assertLessEqual(tx_tsf_us, received_us + WINDOW_TOLERANCE_US)
            self.assertLessEqual(received_us - tx_tsf_us, 500_000)
            if timestamps:
                self.assertGreater(tx_tsf_us, timestamps[-1])
            timestamps.append(tx_tsf_us)
            self.assertLessEqual(len(timestamps), RATE + 1)

        # Leave room for missed send slots or delayed wakeups on a loaded host.
        self.assertGreaterEqual(len(timestamps), RATE - 4)
        self.assertLessEqual(timestamps[0] - start_tsf_us, 250_000)
        self.assertLessEqual(end_tsf_us - timestamps[-1], 250_000)
        self.assertGreaterEqual(timestamps[-1] - timestamps[0], 700_000)
        self.assertGreaterEqual(received_us, end_tsf_us - WINDOW_TOLERANCE_US)
        self.assertEqual(len(packet), DONE.size)
        _, _, generated, submitted = DONE.unpack(packet)
        self.assertEqual((generated, submitted), (len(timestamps), len(timestamps)))
        return packet, received_at

    def ack_report_and_expect_exit(self):
        self.assertIsNone(self.adapter.poll(), "adapter exited before ACK(TEST_DONE)")
        self.server.sendto(control(ACK, TEST_DONE), CLIENT)
        self.assertEqual(self.adapter.wait(timeout=IO_TIMEOUT), 0)

    def test_tagged_max_payload_and_completion_retry(self):
        tag = 0xA5
        self.start_adapter(tag=tag)
        self.register()
        start_tsf_us = simulated_tsf_us() + START_LEAD_US
        self.arm_test(start_tsf_us, MAX_PAYLOAD)
        report, reported_at = self.collect_report(start_tsf_us, MAX_PAYLOAD, tag)

        # Drop the valid ACK. Neither a malformed ACK nor one from another
        # source port may stop the outstanding exchange.
        self.server.sendto(control(ACK, TEST_DONE, 0), CLIENT)
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as wrong_peer:
            wrong_peer.bind((LOOPBACK, 0))
            wrong_peer.sendto(control(ACK, TEST_DONE), CLIENT)

        retry, _, retried_at = self.receive("TEST_DONE retry", reported_at + IO_TIMEOUT)
        self.assertEqual(retry, report)
        self.assertGreaterEqual(retried_at - reported_at, 1.75)
        self.ack_report_and_expect_exit()

    def test_broadcast_reinit_clears_armed_test_and_default_tag(self):
        self.start_adapter(broadcast=True)
        self.register()
        abandoned_start_us = simulated_tsf_us() + START_LEAD_US
        self.arm_test(abandoned_start_us, 64)

        self.server.sendto(control(REINIT), BROADCAST)
        self.register()
        # The abandoned start is before the replacement window. Any leaked
        # packets or final report from the old test must fail this exchange.
        start_tsf_us = max(simulated_tsf_us() + START_LEAD_US, abandoned_start_us + 400_000)
        self.arm_test(start_tsf_us, DATA.size)
        self.collect_report(start_tsf_us, DATA.size, tag=0)
        self.ack_report_and_expect_exit()


if __name__ == "__main__":
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        ADAPTER = Path(sys.argv.pop(1)).resolve()
    unittest.main()
