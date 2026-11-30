#!/bin/sh
# Manual smoke: fetch a live stream with curl, validate with python wave.
set -e
cd "$(dirname "$0")"

./build/stream_smoke wav 3 > build/smoke_url.txt &
SMOKE=$!

URL=""
for _ in $(seq 1 100); do
    [ -s build/smoke_url.txt ] && URL=$(head -1 build/smoke_url.txt) && break
    sleep 0.05
done
[ -n "$URL" ] || { echo "no URL"; kill $SMOKE 2>/dev/null; exit 1; }

curl --fail --max-time 10 --output build/stream.wav "$URL"
wait $SMOKE 2>/dev/null || true

python3 -c "
import wave
w = wave.open('build/stream.wav')
assert (w.getframerate(), w.getnchannels(), w.getsampwidth()) == (44100, 2, 2)
f = w.readframes(4410)
assert len(f) == 17640, len(f)
print('smoke ok: 44100Hz stereo s16,', len(f), 'bytes decoded from', '$URL')
"
