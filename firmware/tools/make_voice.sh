#!/usr/bin/env bash
# Voice prompts for the DK lock prototype's DFPlayer Mini (docs/ble/dk-lock-prototype.md).
# macOS: uses `say` (Chinese voice Tingting) and ffmpeg (brew install ffmpeg).
#   firmware/tools/make_voice.sh /Volumes/TF
# writes <dir>/MP3/0001.mp3 ... 0020.mp3: 0001-0006 match VOICE_* in the
# ports' board.h, 0007 (key beep) and 0008-0020 match LOCK_VOICE_* in
# firmware/lock/app/lock_voice.h. Any TTS or recording works as long as the
# files keep these names.
set -euo pipefail
out=${1:?usage: make_voice.sh <TF card or output directory>}
voice=${VOICE:-Tingting}
command -v say >/dev/null || { echo "needs macOS 'say'"; exit 1; }
command -v ffmpeg >/dev/null || { echo "needs ffmpeg: brew install ffmpeg"; exit 1; }
say -v '?' | grep -q "^$voice " || { echo "voice $voice not installed: System Settings > Accessibility > Spoken Content > System voice > Manage Voices > Chinese (China)"; exit 1; }
mkdir -p "$out/MP3"
tmp=$(mktemp -d)
n=0
for text in "已开门" "验证失败" "电量低，请更换电池" "警报" "门锁未绑定" "门已关" \
            "<beep>" "卡片添加成功" "卡片已删除" "密码添加成功" "密码已删除" "指纹添加成功" "指纹已删除" \
            "人脸添加成功" "人脸已删除" "添加失败，存储已满" "用户已删除" "全部凭证已清空" "添加成功" "删除成功"; do
  n=$((n + 1))
  f=$(printf '%04d' "$n")
  if [[ $text == "<beep>" ]]; then
    # key beep: 80 ms at 2.7 kHz with 5 ms fades (no click)
    ffmpeg -loglevel error -y -f lavfi -i "sine=frequency=2700:duration=0.08:sample_rate=44100" \
      -af "afade=t=in:d=0.005,afade=t=out:st=0.075:d=0.005,volume=0.6" -ac 1 -b:a 128k "$out/MP3/$f.mp3"
  else
    say -v "$voice" -o "$tmp/$f.aiff" "$text"
    ffmpeg -loglevel error -y -i "$tmp/$f.aiff" -ar 44100 -ac 1 -b:a 128k "$out/MP3/$f.mp3"
  fi
  echo "$out/MP3/$f.mp3  $text"
done
rm -r "$tmp"
# macOS leaves ._ files on FAT cards; the DFPlayer counts them as tracks
command -v dot_clean >/dev/null && dot_clean -m "$out" || true
