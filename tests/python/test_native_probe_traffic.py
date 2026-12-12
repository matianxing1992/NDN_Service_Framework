"""Offline wire accounting for signed probe and nested publication traffic."""
import importlib.util
import io
import json
from pathlib import Path
import struct
import unittest


path = Path(__file__).resolve().parents[2] / 'Experiments/native_probe_traffic.py'
spec = importlib.util.spec_from_file_location('native_probe_traffic', path)
traffic = importlib.util.module_from_spec(spec)
spec.loader.exec_module(traffic)


def block(kind, value):
    return bytes([kind, len(value)]) + value


def capture(*packets):
    stream = bytearray(struct.pack('<I16xI', 0xa1b2c3d4, 276))
    for packet in packets:
        udp = struct.pack('!HHHH', 6363, 6363, len(packet) + 8, 0) + packet
        ip = struct.pack('!BxH5xB10x', 0x45, 20 + len(udp), 17) + udp
        length = len(ip) + 20
        stream.extend(struct.pack('<8xII20x', length, length) + ip)
    return io.BytesIO(stream)


class ProbeTrafficTest(unittest.TestCase):
    def test_join_publication_and_retries_across_interfaces(self):
        name = block(7, block(8, b'private'))
        interest = block(5, name)
        data = block(6, name + block(21, b'outer' + traffic._SERVICE))
        a = traffic.count_stream(capture(interest, interest))
        b = traffic.count_stream(capture(data))
        report = traffic.summarize(dict(a=a, b=b))
        self.assertNotIn('private', json.dumps(report))
        self.assertEqual(report['nodes']['a']['controlInterest'],
                         [2, 2 * len(interest), 2 * len(interest), 2 * (len(interest) + 28), 0, 2, 1])
        self.assertEqual(report['nodes']['b']['controlData'][4], len(traffic._SERVICE) + 5)

    def test_interest_piggyback(self):
        interest = block(5, block(7, block(8, b'sync')) + block(36, traffic._SERVICE))
        report = traffic.summarize(dict(a=traffic.count_stream(capture(interest))))
        self.assertEqual(report['nodes']['a']['controlInterest'][1], len(interest))

    def test_lp_and_content_are_different_sizes(self):
        for component in (b'GOODPUT', b'RTT', b'READY'):
            name = block(7, traffic._RPC + block(8, b'PROBE-' + component))
            packet = block(6, name + block(21, b'body'))
            lp = block(100, block(80, packet))
            report = traffic.summarize(dict(n=traffic.count_stream(capture(lp))))
            self.assertEqual(report['nodes']['n'][component.decode().lower() + 'Data'],
                             [1, len(packet), len(lp), len(lp) + 28, 4, 1, 0])

    def test_fragmented_ip_requires_complete_capture_including_final_fragment(self):
        packet = block(6, block(7, traffic._SERVICE) + block(21, b'data'))
        raw = capture(packet).getvalue()
        header, datagram = raw[:24], raw[80:]

        def fragment(offset, payload, more):
            flags = offset // 8 + (0x2000 if more else 0)
            ip = struct.pack('!BxH2xH1xB10x', 0x45, 20 + len(payload), flags, 17) + payload
            length = len(ip) + 20
            return struct.pack('<8xII20x', length, length) + ip

        first = fragment(0, datagram[:16], True)
        last = fragment(16, datagram[16:], False)
        rows = traffic.count_stream(io.BytesIO(header + last + first))
        short_tail = fragment(0, datagram[:32], True) + fragment(32, datagram[32:], False)
        self.assertEqual(rows, traffic.count_stream(io.BytesIO(header + short_tail)))
        self.assertEqual(traffic.summarize(dict(n=rows))['nodes']['n']['controlData'],
                         [1, len(packet), len(packet), len(packet) + 48, 4, 2, 0])
        for incomplete in [first, last, first + first]:
            with self.assertRaises(ValueError):
                traffic.count_stream(io.BytesIO(header + incomplete))

        lost = []
        self.assertEqual(traffic.count_stream(io.BytesIO(header + first), incomplete=lost), {})
        with self.assertRaisesRegex(ValueError, 'unexplained'):
            traffic.account_queue_losses({'n': lost}, {'other': 3})
        loss = traffic.account_queue_losses({'n': lost}, {'n': 1})['n']
        self.assertEqual(loss, dict(netemDrops=1, incompleteDatagrams=1, unclassifiedIpBytes=36))

    def test_incomplete_capture_cannot_pass(self):
        for packet in (b'\x06\xfd', b'\x06\x06\x07', block(100, block(83, b'\x02'))):
            with self.assertRaises(ValueError):
                traffic.count_stream(capture(packet))
        with self.assertRaises(ValueError):
            traffic.count_stream(io.BytesIO(capture(b'abc').getvalue()[:-1]))
