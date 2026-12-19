#!/usr/bin/env python3
"""Generate an independent unfused ONNX Runtime reference for a frozen Qwen3-4B input.

The reference runs the sealed canonical graph directly (no NDNSF code, no graph
fusion) with greedy decoding, so a later TP/PP run can be compared token by
token. It is a reference generator only: it does not qualify any deployment.
"""
import argparse
import hashlib
import json
from pathlib import Path

import numpy as np
import onnxruntime as ort


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--model', required=True, type=Path)
    parser.add_argument('--prompt-tokens', required=True, type=Path,
                        help='JSON array of input token ids')
    parser.add_argument('--max-new-tokens', type=int, required=True)
    parser.add_argument('--eos', type=int, nargs='+', default=[151645, 151643])
    parser.add_argument('--provider', default='CUDAExecutionProvider')
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()

    prompt = json.loads(args.prompt_tokens.read_text())
    options = ort.SessionOptions()
    options.graph_optimization_level = ort.GraphOptimizationLevel.ORT_DISABLE_ALL
    options.intra_op_num_threads = 8
    session = ort.InferenceSession(str(args.model), options, providers=[args.provider])
    names = [i.name for i in session.get_inputs()]
    past_names = [n for n in names if n.startswith('past_key_values.')]
    past = {n: np.zeros((1, 8, 0, 128), dtype=np.float16) for n in past_names}
    eos = set(args.eos)
    generated = []
    ids = np.asarray([prompt], dtype=np.int64)
    mask = np.ones((1, len(prompt)), dtype=np.int64)
    position = np.arange(len(prompt), dtype=np.int64)[None, :]
    for step in range(args.max_new_tokens):
        feeds = {'input_ids': ids, 'attention_mask': mask, 'position_ids': position}
        feeds.update(past)
        outputs = session.run(None, feeds)
        logits = outputs[0]
        token = int(np.argmax(logits[0, -1]))
        generated.append(token)
        if token in eos:
            break
        past = {name: outputs[1 + index] for index, name in enumerate(past_names)}
        ids = np.asarray([[token]], dtype=np.int64)
        position = np.asarray([[len(prompt) + step]], dtype=np.int64)
        mask = np.ones((1, len(prompt) + step + 1), dtype=np.int64)
    reference = {
        'schema': 'ndnsf-spec283-qwen4b-reference-v1',
        'provider': args.provider,
        'modelSha256': hashlib.sha256(args.model.read_bytes()).hexdigest(),
        'promptTokenIds': prompt,
        'tokenIds': generated,
        'maxNewTokens': args.max_new_tokens,
        'eosTokenIds': sorted(eos),
        'state': {'generated': len(generated), 'stoppedOnEos': generated[-1] in eos},
    }
    args.output.write_text(json.dumps(reference, indent=1, sort_keys=True) + '\n')
    print(json.dumps({'generated': len(generated), 'tokens': generated[:8],
                      'output': str(args.output)}))


if __name__ == '__main__':
    main()
