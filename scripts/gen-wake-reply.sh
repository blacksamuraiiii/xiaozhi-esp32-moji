#!/bin/bash
# 生成唤醒回应「我在」（main/assets/common/wake_reply.ogg，编译时自动嵌入）。
# 文本固定；改话术就改 TEXT 再跑本脚本，重编固件即生效。
#
# 用法：bash scripts/gen-wake-reply.sh
# 依赖：中台 venv 里的 edge_tts（或 PATH 里的 edge-tts）、ffmpeg。
set -euo pipefail

REPO="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$REPO/main/assets/common/wake_reply.ogg"
TEXT="我在"
VOICE="zh-CN-XiaoxiaoNeural"   # 与中台 config.yaml 的 EdgeTTS.voice 一致

PY="$HOME/.venvs/xiaozhi-server/bin/python"
FFMPEG="$HOME/.hermes/tools/ffmpeg-9.0.1-linux-x64/bin/ffmpeg"
[ -x "$FFMPEG" ] || FFMPEG="$(command -v ffmpeg || true)"
[ -n "$FFMPEG" ] || { echo "找不到 ffmpeg" >&2; exit 1; }

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

"$PY" -m edge_tts --voice "$VOICE" --text "$TEXT" --write-media "$TMP/wake.mp3" >/dev/null
# 掐掉首尾静音，留 ~0.5 s，喊醒后要快；格式与 assets/common 里的 popup 一致（48 kHz Opus）。
"$FFMPEG" -y -loglevel error -i "$TMP/wake.mp3" \
    -af "silenceremove=start_periods=1:start_silence=0.05:start_threshold=-45dB,areverse,silenceremove=start_periods=1:start_silence=0.05:start_threshold=-45dB,areverse" \
    -c:a libopus -b:a 32k -ar 48000 -ac 1 "$OUT"

"$FFMPEG" -hide_banner -i "$OUT" 2>&1 | grep -E "Duration|Audio:" || true
echo "完成：$OUT"
