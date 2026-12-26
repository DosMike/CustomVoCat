#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MODEL_DIR="${SCRIPT_DIR}/models"
mkdir -p "${MODEL_DIR}"

VARIANT="${1:-9b}"
case "${VARIANT}" in
    9b|9B)
        REPO="unsloth/Qwen3.5-9B-GGUF"
        FILE="Qwen3.5-9B-Q4_K_M.gguf"
        ;;
    4b|4B)
        REPO="unsloth/Qwen3.5-4B-GGUF"
        FILE="Qwen3.5-4B-Q4_K_M.gguf"
        ;;
    *)
        echo "Usage: $0 [9b|4b]" >&2
        exit 1
        ;;
esac

URL="https://huggingface.co/${REPO}/resolve/main/${FILE}"
DST="${MODEL_DIR}/${FILE}"

echo "Downloading ${FILE} from ${REPO}..."
curl -fL -C - --progress-bar -o "${DST}" "${URL}"
echo "Ready: ${DST}"
ls -lh "${DST}"
