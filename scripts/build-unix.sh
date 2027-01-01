#!/usr/bin/env bash
set -euo pipefail
g++ -O3 -std=c++17 src/spinel.cpp -o spinel
echo "Built ./spinel ($(du -h spinel | awk '{print $1}'))"
echo "Compile worker with:"
echo "  javac -cp <kotlin-build-tools-api.jar>:<r8.jar> worker/SpinelWorker.java"
