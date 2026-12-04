#!/usr/bin/env python3
"""Reference forward for a structurally reduced Qwen4 model.

This is an independent PyTorch/Transformers reference for the toy contract. It
uses the official Qwen4 config as a template, reduces only the dimensions needed
for local CPU experiments, and prints logits/digests for comparison. It is not a
production runtime dependency.
"""
import argparse
import hashlib
import json

import torch
from transformers import AutoConfig, Qwen4MoeForCausalLM


def make_config(path):
    config = AutoConfig.from_pretrained(path)
    text = config.text_config
    text.num_hidden_layers = 4
    text.hidden_size = 64
    text.num_attention_heads = 8
    text.num_key_value_heads = 1
    text.head_dim = 8
    text.linear_key_head_dim = 4
    text.linear_value_head_dim = 4
    text.linear_num_key_heads = 4
    text.linear_num_value_heads = 8
    text.num_experts = 8
    text.num_experts_per_tok = 2
    text.moe_intermediate_size = 16
    text.shared_expert_intermediate_size = 16
    text.ple_embed_dim = 128
    text.vocab_size = 256
    text.ple_layer_ids = [2]
    text.ngram_vocab_size_base = 10000
    text.max_position_embeddings = 128
    text.indexer_budget = 8
    text.indexer_compress_ratio = 4
    text.layer_types = [
        "full_attention" if (index + 1) % 4 == 0 else "linear_attention"
        for index in range(text.num_hidden_layers)
    ]
    return text


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--config", required=True)
    parser.add_argument("--tokens", default="1,2,3")
    args = parser.parse_args()
    torch.manual_seed(1234)
    model = Qwen4MoeForCausalLM(make_config(args.config)).eval()
    tokens = torch.tensor([list(map(int, args.tokens.split(",")))], dtype=torch.long)
    with torch.no_grad():
        logits = model(input_ids=tokens, use_cache=False).logits
    payload = logits.to(torch.float32).numpy().tobytes()
    print(json.dumps({
        "parameters": sum(parameter.numel() for parameter in model.parameters()),
        "shape": list(logits.shape),
        "finite": bool(torch.isfinite(logits).all()),
        "logitsSha256": "sha256:" + hashlib.sha256(payload).hexdigest(),
        "first": logits[0, 0, :8].tolist(),
    }, sort_keys=True))


if __name__ == "__main__":
    main()
