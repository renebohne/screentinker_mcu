#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
export SKIP_FIRMWARE_BUILD=1
exec "$SCRIPT_DIR/run_tests.sh" "$@"
