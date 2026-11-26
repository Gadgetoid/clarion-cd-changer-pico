#!/bin/sh
set -e
if [ $# -ne 2 ]; then
    echo "usage: $0 TEXT OUTPUT.mp3" >&2
    exit 1
fi
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
say -o "$work/speech.aiff" "$1"
afconvert -f WAVE -d LEI16@44100 -c 1 "$work/speech.aiff" "$work/speech.wav"
lame --quiet -m m -b 64 "$work/speech.wav" "$2"
echo "$2: $(wc -c < "$2" | tr -d ' ') bytes"
