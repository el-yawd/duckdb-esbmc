#!/bin/sh
# Run all ESBMC scalar-kernel harnesses in this directory.
# Requires `esbmc` on $PATH (tested with ESBMC 8.3.0).
set -e

DIR="$(cd "$(dirname "$0")" && pwd)"

for harness in "$DIR"/*.cpp; do
	echo "=== $harness ==="
	esbmc "$harness" --overflow-check --std c++17
done
