#!/bin/sh
set -e
if [ $# -ne 2 ]; then
    echo "usage: $0 TEXT OUTPUT.raw" >&2
    exit 1
fi
text=$1
output=$2
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
say -o "$work/speech.aiff" "$text"
afconvert -f WAVE -d LEI16@44100 -c 1 "$work/speech.aiff" "$work/speech.wav"
python3 -I - "$work/speech.wav" "$output" <<'EOF'
import sys
import wave

with wave.open(sys.argv[1], "rb") as source:
    assert source.getnchannels() == 1 and source.getsampwidth() == 2 and source.getframerate() == 44100
    frames = source.readframes(source.getnframes())
with open(sys.argv[2], "wb") as output:
    output.write(frames)
print(f"{sys.argv[2]}: {len(frames) // 2} samples, {len(frames) / 88200:.2f} s")
EOF
