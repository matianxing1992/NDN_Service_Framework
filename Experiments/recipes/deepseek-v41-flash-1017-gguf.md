# DeepSeek V4.1 Flash 1017 GGUF (text-only) source recipe

Frozen source for Spec 273 T50/T51/T52. Text AR only: five `IQ2_XXS` model
shards plus the `IQ4_NL` Engram table. The vision `mmproj` file is intentionally
excluded.

| field | value |
| --- | --- |
| Hugging Face model | `ISTA-DASLab/DeepSeek-V4.1-Flash-1017-GSQ-RCO-GGUF` |
| frozen revision | `65d53bc8be65123e255ff02f3ded958b6dbf54fd` |
| files | 6 GGUF shards |
| payload total | 248,834,257,920 bytes (248.83 GB, decimal) |
| Tiger target | `/project/tma1/ndnsf-di/models/deepseek-v41-flash-1017-gsq-rco-65d53bc8` |
| extraction | `Experiments/recipes/download-deepseek-v41-flash-1017-gguf.sh <target>` |

## File identities

| file | bytes | SHA-256 (HF LFS oid) |
| --- | ---: | --- |
| `DeepSeek-V4.1-Flash-1017-GSQ-RCO-IQ2_XXS-00001-of-00006.gguf` | 5,780,704 | `f356f198561f56df36f7ab92d7238a926646d76de992c34f15bcb939a5f529b9` |
| `...-IQ2_XXS-00002-of-00006.gguf` | 39,535,781,184 | `25af3785ccf925f54137e1ead4c481a8952315dc0b1af6519a99407f67bce8f3` |
| `...-IQ2_XXS-00003-of-00006.gguf` | 39,736,712,000 | `8168d0998fc494def2e1952d83c131425a108660aae9d29190f5a8670ab62b48` |
| `...-IQ2_XXS-00004-of-00006.gguf` | 39,036,908,384 | `9eb9b4de1968f150dfc207eb31c27be9cd9b5666a9a6246bde8a22b184b4bee0` |
| `...-IQ2_XXS-00005-of-00006.gguf` | 19,923,784,832 | `7e35f6b4e6fc46f6c4b152b593d84d683c5ece695ae6ad734f556198c041bec1` |
| `DeepSeek-V4.1-Flash-Engram-IQ4_NL.gguf` | 110,595,290,816 | `3dac4c54893ad7aa89103c0028500eadc78e74112cef3a2930a97e67dc9fb4f3` |

The download script resumes partial files, verifies each size and SHA-256 before
renaming it into `source/`, then writes `source-manifest.json` and `READY`.
It intentionally does not download model variants other than the text-only
`IQ2_XXS` + Engram pair.

## Use

```bash
scp Experiments/recipes/download-deepseek-v41-flash-1017-gguf.sh itiger:/tmp/
ssh itiger '/tmp/download-deepseek-v41-flash-1017-gguf.sh /project/tma1/ndnsf-di/models/deepseek-v41-flash-1017-gsq-rco-65d53bc8'
```

The target is outside Git; the recipe and identities above are the tracked input
authority. Local hosts may keep only headers/fixtures; full cold-start execution
must use the Tiger copy.
