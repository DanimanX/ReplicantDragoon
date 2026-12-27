#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Launch your locally built Panzer Dragoon Orta runner.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")" && pwd)"
exec python3 "$ROOT/tools/run_game.py" "$@"
