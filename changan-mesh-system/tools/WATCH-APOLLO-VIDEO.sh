#!/usr/bin/env bash
# 兼容旧命令，统一入口为 WATCH-APOLLO.sh。
set -euo pipefail
exec "$(dirname "${BASH_SOURCE[0]}")/WATCH-APOLLO.sh" --video "$@"
