"""Summarize outbound IPv4/UDP MiniNDN traffic without retaining packets or names.

Consume one in-memory tcpdump stream per experiment namespace. Join outer SVS
Interests to publications across namespaces before discarding the name hashes.
Keep shared sync and unattributable traffic separate from probe-specific bytes.
"""
import collections
import hashlib
import re
import struct


_SERVICE = b'\x08\x05NDNSF\x08\x07Network\x08\x05Probe\x08\x02v1'
_RPC = b'\x08\x05NDNSF\x08\x03RPC'


def _number(data, offset):
    if offset >= len(data):
        raise ValueError('short TLV number')
    first = data[offset]
    if first < 253:
        return first, offset + 1
    end = offset + 1 + (1 << (first - 252))
    if end > len(data):
        raise ValueError('short TLV number')
    return int.from_bytes(data[offset + 1:end], 'big'), end


def _block(data, offset=0):
    kind, start = _number(data, offset)
    size, start = _number(data, start)
    if size > len(data) - start:
        raise ValueError('short TLV value')
    return kind, data[start:start + size], start + size


def _packet(data):
    kind, body, size = _block(data)
    if size != len(data):
        raise ValueError('unexpected trailing bytes')
    if kind == 100:
        offset, fragment = 0, None
        while offset < len(body):
            field, value, offset = _block(body, offset)
            if field == 83 and int.from_bytes(value, 'big') != 1:
                raise ValueError('fragmented LP packet')
            if field == 80:
                fragment = value
        if fragment is None:
            return 'lp', 'Other', None, 0, 0
        kind, body, size = _block(fragment)
        if size != len(fragment):
            raise ValueError('invalid LP fragment')
    if kind not in (5, 6):
        raise ValueError('unknown network packet')
    field, name, offset = _block(body)
    if field != 7:
        raise ValueError('missing name')
    category = 'shared'
    for component in (b'PROBE-GOODPUT', b'PROBE-RTT', b'PROBE-READY'):
        if _RPC + bytes([8, len(component)]) + component in name:
            category = component[6:].decode().lower()
    content = 0
    if kind == 6:
        while offset < len(body):
            field, value, offset = _block(body, offset)
            if field == 21:
                content = len(value)
                if _SERVICE in value:
                    category = 'control'
    # SVS can piggyback a publication in Interest ApplicationParameters.
    if _SERVICE in name or (kind == 5 and _SERVICE in body[offset:]):
        category = 'control'
    return (category, 'Interest' if kind == 5 else 'Data',
            hashlib.sha256(name).digest(), size, content)


def _add(counter, key, values):
    row = counter.setdefault(key, [0] * len(values))
    for i, amount in enumerate(values):
        row[i] += amount


def count_stream(stream, *, incomplete=None):
    """Accept classic little-endian Linux cooked v1/v2 full-snaplen pcap."""
    header = stream.read(24)
    if len(header) != 24 or header[:4] != b'\xd4\xc3\xb2\xa1':
        raise ValueError('invalid capture header')
    skip = {113: 16, 276: 20}[struct.unpack_from('<I', header, 20)[0]]
    rows, pending = {}, {}
    while True:
        hdr = stream.read(16)
        if not hdr:
            if pending and incomplete is None:
                raise ValueError('incomplete IP datagram')
            for chunks in pending.values():
                # netem may discard some fragments before the egress tap.
                # Never infer the original NDN size, name or service of a loss.
                incomplete.append(sum(len(part) + head for part, _, head in chunks.values()))
            return rows
        if len(hdr) != 16:
            raise ValueError('short packet header')
        _, _, size, original = struct.unpack('<IIII', hdr)
        if size != original or size > 65555 or size < skip + 21:
            raise ValueError('truncated capture')
        ip = stream.read(size)[skip:]
        ihl = (ip[0] & 15) * 4 if ip else 0
        if (len(ip) != size - skip or ip[0] >> 4 != 4 or ip[9] != 17 or ihl < 20 or
                len(ip) != int.from_bytes(ip[2:4], 'big') or len(ip) <= ihl):
            raise ValueError('invalid IP')
        flags = int.from_bytes(ip[6:8], 'big')
        offset, more = (flags & 0x1fff) * 8, flags & 0x2000
        udp = ip[ihl:]
        ip_bytes, fragments = len(ip), 1
        if offset or more:
            # An outgoing veth can split one signed Data packet at the IPv4 MTU.
            # Account for each header. Never classify a partial UDP datagram.
            key = ip[12:20], ip[4:6]
            chunks = pending.setdefault(key, {})
            if (len(pending) > 2048 or len(chunks) >= 64 or offset in chunks or
                    offset + len(udp) > 65535 or (more and len(udp) % 8)):
                raise ValueError('invalid IP fragments')
            chunks[offset] = (udp, more, ihl)
            pos = 0
            parts = []
            ip_bytes = 0
            while pos in chunks:
                part, cont, header_len = chunks[pos]
                ip_bytes += header_len + len(part)
                parts.append(part)
                pos += len(part)
                if not cont:
                    break
            else:
                continue
            if len(parts) != len(chunks):
                raise ValueError('overlapping IP fragments')
            del pending[key]
            fragments = len(parts)
            udp = b''.join(parts)
        if len(udp) < 8 or len(udp) != int.from_bytes(udp[4:6], 'big'):
            raise ValueError('invalid UDP')
        if 6363 not in struct.unpack_from('!HH', udp):
            continue
        kind, direction, name, ndn, content = _packet(udp[8:])
        if len(rows) >= 262144:
            raise ValueError('capture exceeds experiment budget')
        _add(rows, (kind, direction, name), [1, ndn, len(udp) - 8, ip_bytes, content, fragments])


def account_queue_losses(incomplete, drop_counts):
    """Report partial bytes separately only when independent egress drops explain them."""
    losses = {}
    for node, sizes in incomplete.items():
        drops = drop_counts.get(node, 0)
        if len(sizes) > drops:
            raise ValueError('unexplained incomplete IP datagrams')
        losses[node] = dict(netemDrops=drops, incompleteDatagrams=len(sizes),
                            unclassifiedIpBytes=sum(sizes))
    return losses


def summarize(streams):
    controls = {name for rows in streams.values() for kind, _, name in rows if kind == 'control'}
    result = {}
    for node, rows in streams.items():
        totals = {}
        for (kind, direction, name), values in rows.items():
            if name in controls:
                kind = 'control'
            _add(totals, kind + direction, values + [values[0] - 1])
        result[node] = totals
    return dict(columns=['packets', 'ndnBytes', 'udpPayloadBytes', 'ipBytes', 'dataContentBytes',
                         'ipPackets', 'sameNameRepeats'], nodes=result)


def publication_counts(directory):
    """Count distinct local publications too, independently of cross-node traffic."""
    result = {}
    observations = collections.Counter()
    for file in [directory / 'requester.log', *directory.glob('provider-[0-9].log')]:
        with file.open() as lines:
            for line in lines:
                if 'event=SVS_PUBLISH_DONE ' in line and 'serviceName=/NDNSF/Network/Probe/v1 ' in line:
                    fields = dict(re.findall(r'(\w+)=(\S+)', line))
                    _add(result, fields['messageType'], [1, int(fields['contentBytes'])])
                for marker in ('PROBE_REFRESH', 'PROVIDER_PEER_PROBE_RESULT',
                               'PROVIDER_PEER_PROBE_RESPONSE', 'PROVIDER_PEER_PROBE_INTEREST',
                               'PROVIDER_PEER_GOODPUT_TRAIN'):
                    if 'NDNSF_DI_' + marker + ' ' in line:
                        fields = dict(re.findall(r'(\w+)=(\S+)', line))
                        observations['/'.join([marker, fields.get('kind', '-'),
                                               fields.get('status', '-')])] += 1
    return dict(publicationsCountContentBytes=result, events=observations)
