#!/usr/bin/env bash
# Copyright (c) 2026 The microtel Authors.
# SPDX-License-Identifier: Apache-2.0
#
# Renders site/assets/og.html to site/assets/og.png (1200 x 630) with headless
# Chrome or Chromium. The fonts are the site's own (site/assets/fonts), so the
# output does not depend on what the host has installed.
#
# Usage:  site/assets/render-og.sh [output.png]
#
# Set CHROME to pick a browser binary; otherwise the first of google-chrome,
# chromium and chromium-browser on PATH is used.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT="${1:-${HERE}/og.png}"

CHROME="${CHROME:-$(command -v google-chrome || command -v chromium || command -v chromium-browser || true)}"
if [[ -z "$CHROME" ]]; then
    echo "render-og: no Chrome or Chromium on PATH; set CHROME" >&2
    exit 1
fi

profile="$(mktemp -d)"
trap 'rm -rf "$profile"' EXIT

# --virtual-time-budget lets the web fonts load and the pin script run before
# the screenshot; --force-device-scale-factor keeps it at 1200 x 630.
"$CHROME" --headless=new --disable-gpu --no-first-run --hide-scrollbars \
    --user-data-dir="$profile" --force-device-scale-factor=1 \
    --window-size=1200,630 --virtual-time-budget=5000 \
    --screenshot="$OUT" "file://${HERE}/og.html" >/dev/null 2>&1

echo "render-og: wrote $OUT"
