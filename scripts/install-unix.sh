#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DEST="${HOME}/.local/share/spinel"
BIN="${HOME}/.local/bin"

cd "$ROOT"
./scripts/build-unix.sh
mkdir -p "$DEST/worker" "$BIN"
cp spinel "$DEST/spinel"
cp worker/SpinelWorker.java "$DEST/worker/SpinelWorker.java"
cp worker/AndroidStubResolver.java "$DEST/worker/AndroidStubResolver.java"
cp worker/MavenResolver.java "$DEST/worker/MavenResolver.java"
cp worker/CodegenRunner.java "$DEST/worker/CodegenRunner.java"
cp worker/GradleTaskRunner.java "$DEST/worker/GradleTaskRunner.java"
cp worker/AarUnpacker.java "$DEST/worker/AarUnpacker.java"
cp worker/SqlDelightRunner.java "$DEST/worker/SqlDelightRunner.java"
cp worker/ManagedTaskRunner.java "$DEST/worker/ManagedTaskRunner.java"
cp worker/ArchiveOps.java "$DEST/worker/ArchiveOps.java"
cp worker/SpinelTestRunner.java "$DEST/worker/SpinelTestRunner.java"
cp worker/*.class "$DEST/worker/" 2>/dev/null || true
ln -sf "$DEST/spinel" "$BIN/spinel"
echo "Installed spinel -> $BIN/spinel"
echo "Run 'spinel apk' inside any Android/Kotlin project!"
