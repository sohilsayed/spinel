#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DEST="${HOME}/.local/share/spinel"
BIN="${HOME}/.local/bin"

cd "$ROOT"
./scripts/build-unix.sh
mkdir -p "$DEST/worker" "$DEST/extractor" "$BIN"
cp spinel "$DEST/spinel"
cp worker/SpinelWorker.java "$DEST/worker/SpinelWorker.java"
cp worker/AndroidStubResolver.java "$DEST/worker/AndroidStubResolver.java"
cp worker/SpinelTestRunner.java "$DEST/worker/SpinelTestRunner.java"
cp worker/*.class "$DEST/worker/" 2>/dev/null || true
cp extractor/spinel-extract.gradle.kts "$DEST/extractor/spinel-extract.gradle.kts"
ln -sf "$DEST/spinel" "$BIN/spinel"
echo "Installed spinel -> $BIN/spinel"
echo "Run 'spinel apk' inside any Android/Kotlin project!"
