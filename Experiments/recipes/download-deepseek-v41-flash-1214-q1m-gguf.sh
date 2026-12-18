#!/usr/bin/env bash
# Reproducible download of the frozen text-only DeepSeek V4.1 Flash 1214 Q1_M set.
# Usage: download-deepseek-v41-flash-1214-q1m-gguf.sh TARGET_DIR
set -euo pipefail
ROOT=${1:?usage: $0 TARGET_DIR}
MODEL=unsloth/DeepSeek-V4.1-Flash-1214-GGUF
REVISION=d84dcdef7b153330554f89c54070152486b12b8f
OFFICIAL=deepseek-ai/DeepSeek-V4.1-Flash-1214
OFFICIAL_REVISION=1589ebaad349c28fa53ee02584ff0b48c1728522
SOURCE="$ROOT/source"
mkdir -p "$SOURCE"

# name|bytes|sha256 (Unsloth Q1_M shards at the frozen revision)
ROWS=(
'DeepSeek-V4.1-Flash-1214-UD-IQ1_M-00001-of-00005.gguf|5782365|0043c09c0d63783321477d5fafd0193f005630fb1c57e949b491e33548cbb183'
'DeepSeek-V4.1-Flash-1214-UD-IQ1_M-00002-of-00005.gguf|49707334240|36bc7270971093bad1e2300ef99302121973e85c5b124c96bbc5608fa4f406eb'
'DeepSeek-V4.1-Flash-1214-UD-IQ1_M-00003-of-00005.gguf|49292779104|630f1151db692d98b0f40d3c24c780233f741e5de2be0379454b51c57e3e3dc4'
'DeepSeek-V4.1-Flash-1214-UD-IQ1_M-00004-of-00005.gguf|40803169120|0d67a5048cb6c18923149553d6690c5baf0b7fa4870aaf356b88d43ffd06e751'
'DeepSeek-V4.1-Flash-1214-UD-IQ1_M-00005-of-00005.gguf|110595290592|64315411878314acf0910127e2c8693ad854d37517953218bf9570ac8bff5371'
)

for row in "${ROWS[@]}"; do
  IFS='|' read -r name bytes sha <<<"$row"
  final="$SOURCE/$name"
  partial="$SOURCE/.$name.part"
  if [[ -f "$final" ]]; then
    if [[ "$(stat -c %s "$final")" == "$bytes" ]] && \
       [[ "$(sha256sum "$final" | cut -d' ' -f1)" == "$sha" ]]; then
      echo "present $name"
      continue
    fi
    echo "invalid existing $name; moving aside" >&2
    mv "$final" "$SOURCE/.$name.invalid.$(date +%s)"
  fi
  echo "fetching $name ($bytes bytes)"
  curl -fL --retry 8 --retry-delay 5 --continue-at - -o "$partial" \
    "https://huggingface.co/${MODEL}/resolve/${REVISION}/UD-IQ1_M/$name"
  actual_bytes=$(stat -c %s "$partial")
  if [[ "$actual_bytes" != "$bytes" ]]; then
    echo "SIZE_MISMATCH $name expected=$bytes actual=$actual_bytes" >&2
    exit 3
  fi
  actual_sha=$(sha256sum "$partial" | cut -d' ' -f1)
  if [[ "$actual_sha" != "$sha" ]]; then
    echo "SHA256_MISMATCH $name expected=$sha actual=$actual_sha" >&2
    exit 4
  fi
  mv "$partial" "$final"
done

# Official tokenizer/config identities, kept beside the GGUF source.
for name in tokenizer.json tokenizer_config.json config.json; do
  curl -fL --retry 8 --retry-delay 5 --continue-at - -o "$SOURCE/$name" \
    "https://huggingface.co/${OFFICIAL}/resolve/${OFFICIAL_REVISION}/$name"
done

python3 - "$ROOT" "$MODEL" "$REVISION" <<'PY'
import hashlib, json, sys
from pathlib import Path
root = Path(sys.argv[1]); model = sys.argv[2]; revision = sys.argv[3]
rows = []
for path in sorted((root / "source").glob("*")):
    if path.is_symlink() or not path.is_file() or path.name.startswith("."):
        continue
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    rows.append({"path": str(path.relative_to(root / "source")),
                 "bytes": path.stat().st_size,
                 "sha256": digest.hexdigest()})
manifest = {"schema": "ndnsf-model-source-manifest-v1", "model": model,
            "revision": revision, "files": rows,
            "totalBytes": sum(row["bytes"] for row in rows)}
(root / "source-manifest.json").write_text(
    json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8")
(root / "READY").write_text("sealed\n", encoding="utf-8")
print("ready", manifest["totalBytes"], len(rows))
PY
