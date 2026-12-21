#!/bin/sh
# Pull and decode the XNU eMMC kernel log (GPT partition "xnulog") from a phone in recovery
# or rooted Android. Writes text to OUT.txt (default: xnulog.txt).
#   ADB=/path/to/adb ./pull-xnulog.sh [OUT.txt]
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
exec "$HERE/xnu-kernel-mtk-helio/tools/xnulog-pull.sh" "$@"
