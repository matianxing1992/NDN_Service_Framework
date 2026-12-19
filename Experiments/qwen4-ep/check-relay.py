import argparse
from pathlib import Path
import socket
import struct

ap = argparse.ArgumentParser()
ap.add_argument('config')
ap.add_argument('output', type=Path)
for arg in ('rounds', 'layer', 'remote-slots'):
    ap.add_argument('--' + arg)
ap.add_argument('--relay-fds', type=int, nargs=2, required=True)
args = ap.parse_args()
args.output.mkdir()
def take(endpoint, size):
    data = bytearray()
    while len(data) < size:
        chunk = endpoint.recv(size - len(data))
        if not chunk: raise EOFError("relay closed early")
        data.extend(chunk)
    return data

with socket.socket(fileno=args.relay_fds[0]) as main, socket.socket(fileno=args.relay_fds[1]) as expert:
    for i in range(3):
        inputs = struct.pack('<2q2048f', 6, 25, *(float(i + k % 4) for k in range(2048)))
        main.sendall(inputs)
        assert take(expert, len(inputs)) == inputs
        outputs = struct.pack('<2q4096f', 6, 25, *(float(i + k % 7) for k in range(4096)))
        expert.sendall(outputs)
        assert take(main, len(outputs)) == outputs
(args.output / "relay-check.txt").write_text("3 distinct activations and contributions returned bitwise\n")
