#!/usr/bin/env bash
# Reproducible download of the frozen text-only DeepSeek V4.1 Flash 1017 GGUF set.
# Usage: download-deepseek-v41-flash-1017-gguf.sh TARGET_DIR
set -euo pipefail
ROOT=${1:?usage: $0 TARGET_DIR}
MODEL=ISTA-DASLab/DeepSeek-V4.1-Flash-1017-GSQ-RCO-GGUF
REVISION=65d53bc8be65123e255ff02f3ded958b6dbf54fd
BASE=https://huggingface.co/${MODEL}/resolve/${REVISION}
SOURCE="$ROOT/source"
mkdir -p "$SOURCE"

# name|bytes|sha256 (HF LFS object ids at the frozen revision)
ROWS=(
'DeepSeek-V4.1-Flash-1017-GSQ-RCO-IQ2_XXS-00001-of-00006.gguf|5780704|f356f198561f56df36f7ab92d7238a926646d76de992c34f15bcb939a5f529b9'
'DeepSeek-V4.1-Flash-1017-GSQ-RCO-IQ2_XXS-00002-of-00006.gguf|39535781184|25af3785ccf925f54137e1ead4c481a8952315dc0b1af6519a99407f67bce8f3'
'DeepSeek-V4.1-Flash-1017-GSQ-RCO-IQ2_XXS-00003-of-00006.gguf|39736712000|8168d0998fc494def2e1952d83c131425a108660aae9d29190f5a8670ab62b48'
'DeepSeek-V4.1-Flash-1017-GSQ-RCO-IQ2_XXS-00004-of-00006.gguf|39036908384|9eb9b4de1968f150dfc207eb31c27be9cd9b5666a9a6246bde8a22b184b4bee0'
'DeepSeek-V4.1-Flash-1017-GSQ-RCO-IQ2_XXS-00005-of-00006.gguf|19923784832|7e35f6b4e6fc46f6c4b152b593d84d683c5ece695ae6ad734f556198c041bec1'
'DeepSeek-V4.1-Flash-Engram-IQ4_NL.gguf|110595290816|3dac4c54893ad7aa89103c0028500eadc78e74112cef3a2930a97e67dc9fb4f3'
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
  curl -fL --retry 8 --retry-delay 5 --continue-at - -o "$partial" "$BASE/$name"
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

python3 - "$ROOT" "$MODEL" "$REVISION" <<'PY'
import hashlib, json, os, sys
from pathlib import Path
root = Path(sys.argv[1]); model = sys.argv[2]; revision = sys.argv[3]
rows = []
for path in sorted((root / "source").glob("*.gguf")):
    if path.is_symlink():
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
link = root / "source/DeepSeek-V4.1-Flash-1017-GSQ-RCO-IQ2_XXS-00006-of-00006.gguf"
engram = root / "source/DeepSeek-V4.1-Flash-Engram-IQ4_NL.gguf"
if link.is_symlink() or link.exists():
    link.unlink()
link.symlink_to(engram.name)
(root / "READY").write_text("sealed\n", encoding="utf-8")
print("ready", manifest["totalBytes"], len(rows))
PY
