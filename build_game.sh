#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Build your local Panzer Dragoon Orta runner from a user-owned Xbox ISO or disc directory.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")" && pwd)"
exec python3 "$ROOT/tools/build_game.py" "$@"
