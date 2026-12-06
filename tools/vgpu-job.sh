#!/bin/bash
# Run a PowerShell script in the guest's interactive session (scheduled task vgpu-run) and print its output.
#   VGPU_SSH="-i <key> -p <port> <user>@<host>" tools/vgpu-job.sh job.ps1 [timeout_s] [file ...]
# The extra files are copied to C:\vgpu\ first.  The task runs C:\vgpu\run1.ps1
# (tools/windows/run1.ps1), which writes the output to C:\vgpu\job.txt and ends it with "--- done".
set -euo pipefail
: "${VGPU_SSH:?set VGPU_SSH to the ssh arguments for the guest}"
JOB=$1; TIMEOUT=${2:-300}; shift $(($# >= 2 ? 2 : 1))
read -ra A <<< "$VGPU_SSH"
DEST=${A[-1]}; OPTS=("${A[@]:0:${#A[@]}-1}")
SCP_OPTS=(); for ((i = 0; i < ${#OPTS[@]}; i++)); do
  [ "${OPTS[i]}" = -p ] && { SCP_OPTS+=(-P "${OPTS[i+1]}"); i=$((i+1)); continue; }; SCP_OPTS+=("${OPTS[i]}"); done
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
sed 's/$/\r/' "$JOB" > "$T/job.ps1"
scp -O -q -o BatchMode=yes "${SCP_OPTS[@]}" "$T/job.ps1" "$(dirname "$0")/windows/runjob.ps1" "$@" "$DEST:C:/vgpu/"
ssh -o BatchMode=yes "${OPTS[@]}" "$DEST" "powershell -NoProfile -ExecutionPolicy Bypass -File C:\\vgpu\\runjob.ps1 -TimeoutSec $TIMEOUT"
