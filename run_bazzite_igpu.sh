#!/usr/bin/env bash
# Same arguments and settings as run_tlg.sh, with the paired iGPU experiment enabled.
export TLG_JOB_BLOCKED_SLEEP=1 TLG_SR2_EDGE=1
exec "$(dirname -- "$(realpath -- "$0")")/run_tlg.sh" "$@"
