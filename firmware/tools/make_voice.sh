#!/usr/bin/env bash
# Voice prompts for the DK lock prototype's DFPlayer Mini (docs/ble/dk-lock-prototype.md).
# macOS: uses `say` (Chinese voice Tingting) and ffmpeg (brew install ffmpeg).
#   firmware/tools/make_voice.sh /Volumes/TF
# writes <dir>/MP3/0001.mp3 ... 0006.mp3; the numbers match VOICE_* in
# firmware/lock/port/nrf52/board_dk.h. Any TTS or recording works as long as
# the files keep these names.
set -euo pipefail
out=${1:?usage: make_voice.sh <TF card or output directory>}
voice=${VOICE:-Tingting}
command -v say >/dev/null || { echo "needs macOS 'say'"; exit 1; }
command -v ffmpeg >/dev/null || { echo "needs ffmpeg: brew install ffmpeg"; exit 1; }
say -v '?' | grep -q "^$voice " || { echo "voice $voice not installed: System Settings > Accessibility > Spoken Content > System voice > Manage Voices > Chinese (China)"; exit 1; }
mkdir -p "$out/MP3"
tmp=$(mktemp -d)
n=0
for text in "已开门" "验证失败" "电量低，请更换电池" "警报" "门锁未绑定" "门已关"; do
  n=$((n + 1))
  f=$(printf '%04d' "$n")
  say -v "$voice" -o "$tmp/$f.aiff" "$text"
  ffmpeg -loglevel error -y -i "$tmp/$f.aiff" -ar 44100 -ac 1 -b:a 128k "$out/MP3/$f.mp3"
  echo "$out/MP3/$f.mp3  $text"
done
rm -r "$tmp"
