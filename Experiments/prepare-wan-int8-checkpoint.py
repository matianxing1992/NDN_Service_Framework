#!/usr/bin/env python3
"""Prepare Wan2.2-TI2V-5B weight-only INT8 SafeTensors assets.

Subcommands:
  dit    quantize the released FP32 DiT shards (2D block linear weights only)
  umt5   convert the UMT5 encoder archive into an INT8 SafeTensors file
  recipe derive an int8 metadata recipe from the pinned fp32 recipe

The produced identities feed ``Experiments/prepare-wan22-checkpoint-request.py``
and the native ``di-prepare-wan-checkpoint`` preparer.
"""
import argparse
import hashlib
import json
import mmap
import os
import re
import struct
import sys

import numpy as np

ALIGN = 64
DIT_QUANTIZED_WEIGHT = re.compile(
    r'blocks\.\d+\.(ffn\.[02]|(self_attn|cross_attn)\.(v|o))\.weight')
UMT5_QUANTIZED_SUFFIXES = ('attn.q.weight', 'attn.k.weight', 'attn.v.weight',
                           'attn.o.weight', 'ffn.fc1.weight', 'ffn.fc2.weight',
                           'ffn.gate.0.weight')


def digest(path):
    value = hashlib.sha256()
    with open(path, 'rb') as stream:
        for chunk in iter(lambda: stream.read(1 << 20), b''):
            value.update(chunk)
    return value.hexdigest()


def quantize_matrix(raw, shape):
    """Per-output-channel symmetric int8 quantization of a [N, K] matrix."""
    weights = np.frombuffer(raw, dtype=np.float32).reshape(shape)
    amax = np.abs(weights).max(axis=1)
    scale = np.maximum(amax / 127.0, 1e-8).astype(np.float32)
    quantized = np.clip(np.rint(weights / scale[:, None]), -127, 127).astype(np.int8)
    return quantized.tobytes(), scale.tobytes()


def read_safetensors_header(stream):
    size = struct.unpack('<Q', stream.read(8))[0]
    return size, json.loads(stream.read(size))


def write_safetensors(path, entries, payloads):
    wire = json.dumps(entries, separators=(',', ':')).encode()
    wire += b' ' * (-len(wire) % ALIGN)
    temporary = path + '.tmp'
    with open(temporary, 'wb') as out:
        out.write(struct.pack('<Q', len(wire)))
        out.write(wire)
        for payload in payloads:
            out.write(payload)
    os.replace(temporary, path)
    return len(wire) + sum(len(payload) for payload in payloads)


def prepare_dit(args):
    source = os.path.abspath(args.source_dir)
    output = os.path.abspath(args.output_dir)
    if os.path.exists(output):
        sys.exit('output directory already exists: ' + output)
    os.makedirs(output)
    index = json.load(open(os.path.join(source, args.index)))
    weight_map = index['weight_map']
    shards = sorted(set(weight_map.values()))
    output_map = {}
    total = 0
    for shard in shards:
        source_path = os.path.join(source, shard)
        with open(source_path, 'rb') as stream:
            header_size, header = read_safetensors_header(stream)
        payload_start = 8 + header_size
        names = sorted(name for name in header if name != '__metadata__')
        entries, plan = {}, []
        offset = 0
        for name in names:
            row = header[name]
            shape = row['shape']
            begin, end = row['data_offsets']
            quantized = (row['dtype'] == 'F32' and len(shape) == 2 and
                         DIT_QUANTIZED_WEIGHT.fullmatch(name) is not None)
            if quantized:
                quantized_bytes = int(np.prod(shape, dtype=np.int64))
                scale_bytes = 4 * shape[0]
                entries[name] = {'dtype': 'I8', 'shape': shape,
                                 'data_offsets': [offset, offset + quantized_bytes]}
                plan.append(('quant', name, begin, end, shape))
                offset += quantized_bytes
                scale_name = name + '.scale'
                entries[scale_name] = {'dtype': 'F32', 'shape': [shape[0]],
                                       'data_offsets': [offset, offset + scale_bytes]}
                offset += scale_bytes
                output_map[scale_name] = shard
            else:
                entries[name] = {'dtype': row['dtype'], 'shape': shape,
                                 'data_offsets': [offset, offset + (end - begin)]}
                plan.append(('copy', name, begin, end, None))
                offset += end - begin
            output_map[name] = shard
        with open(source_path, 'rb') as stream:
            mapped = mmap.mmap(stream.fileno(), 0, prot=mmap.PROT_READ)
            payloads = []
            for kind, name, begin, end, shape in plan:
                raw = mapped[payload_start + begin:payload_start + end]
                if kind == 'copy':
                    payloads.append(raw)
                    continue
                quantized, scale = quantize_matrix(raw, shape)
                payloads.append(quantized)
                payloads.append(scale)
            mapped.close()
        target = os.path.join(output, shard)
        total += write_safetensors(target, entries, payloads)
        print(f'{shard}: {len(plan)} tensors, {os.path.getsize(target)/1e9:.2f} GB', flush=True)
    with open(os.path.join(output, args.index), 'w') as stream:
        json.dump({'metadata': {'total_size': total}, 'weight_map': output_map},
                  stream, indent=2, sort_keys=True)
        stream.write('\n')
    print('total bytes', total)


def prepare_umt5(args):
    import torch

    output = os.path.abspath(args.output)
    if os.path.exists(output):
        sys.exit('output already exists: ' + output)
    os.makedirs(os.path.dirname(output), exist_ok=True)
    state = torch.load(args.input, map_location='cpu', mmap=True, weights_only=True)
    entries, payloads, offset = {}, [], 0
    for name in sorted(state):
        tensor = state[name]
        if tensor.dtype not in (torch.bfloat16, torch.float16, torch.float32):
            sys.exit('unsupported dtype ' + str(tensor.dtype))
        quantized = tensor.ndim == 2 and any(name.endswith(suffix)
                                             for suffix in UMT5_QUANTIZED_SUFFIXES)
        if quantized:
            value, scale = quantize_matrix(tensor.float().numpy().astype(np.float32).tobytes(),
                                           list(tensor.shape))
            entries[name] = {'dtype': 'I8', 'shape': list(tensor.shape),
                             'data_offsets': [offset, offset + len(value)]}
            payloads.append(value)
            offset += len(value)
            entries[name + '.scale'] = {'dtype': 'F32', 'shape': [tensor.shape[0]],
                                        'data_offsets': [offset, offset + len(scale)]}
            payloads.append(scale)
            offset += len(scale)
        else:
            value = tensor.float().numpy().astype(np.float32).tobytes()
            entries[name] = {'dtype': 'F32', 'shape': list(tensor.shape),
                             'data_offsets': [offset, offset + len(value)]}
            payloads.append(value)
            offset += len(value)
    write_safetensors(output, entries, payloads)
    print('wrote', output, os.path.getsize(output) / 1e9, 'GB, tensors', len(entries))


def update_recipe(args):
    recipe = json.load(open(args.recipe))
    asset_root = os.path.abspath(args.asset_root)
    updated = 0
    for row in recipe['sources']:
        path = os.path.join(asset_root, row['file'])
        if os.path.exists(path):
            row['bytes'] = os.path.getsize(path)
            row['sha256'] = digest(path)
            updated += 1
    for key in ('converted_umt5', 'converted_vae'):
        row = recipe.get(key)
        if not row:
            continue
        path = os.path.join(asset_root, os.path.basename(row['file']))
        if os.path.exists(path):
            row['file'] = os.path.basename(path)
            row['bytes'] = os.path.getsize(path)
            row['sha256'] = digest(path)
            updated += 1
    recipe['id'] = recipe['id'] + '-int8'
    recipe['quantization'] = 'weight_only_int8'
    json.dump(recipe, open(args.output, 'w'), indent=2, sort_keys=True)
    print('updated', updated, 'rows ->', args.output)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest='command', required=True)
    dit = sub.add_parser('dit')
    dit.add_argument('--source-dir', required=True)
    dit.add_argument('--output-dir', required=True)
    dit.add_argument('--index', default='diffusion_pytorch_model.safetensors.index.json')
    dit.set_defaults(run=prepare_dit)
    umt5 = sub.add_parser('umt5')
    umt5.add_argument('--input', required=True)
    umt5.add_argument('--output', required=True)
    umt5.set_defaults(run=prepare_umt5)
    recipe = sub.add_parser('recipe')
    recipe.add_argument('--recipe', required=True)
    recipe.add_argument('--asset-root', required=True)
    recipe.add_argument('--output', required=True)
    recipe.set_defaults(run=update_recipe)
    args = parser.parse_args()
    args.run(args)


if __name__ == '__main__':
    main()
