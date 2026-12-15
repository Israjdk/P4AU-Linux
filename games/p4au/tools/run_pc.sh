#!/usr/bin/env bash
# One P4AU run on the PC (Linux), the same as run_pc.ps1 on Windows:
#   games/p4au/tools/run_pc.sh <name> [seconds=60] [--headless] [--docked] [--dump-every N]
#       [--env "K=V;K=V"] [--keys "30:A:0.3;40:DOWN:0.3"] [--frame-keys "600:A,900:Right:4"]
#       [--deterministic] [--hash-every N] [--exe private/p4au/build/p4au]
# Writes private/p4au/runs/<name>/nx.log (+ stdout/stderr), kills the process after <seconds>.
set -euo pipefail
root="$(cd "$(dirname "$0")/../../.." && pwd)"
cd "$root"
name="$1"; shift
seconds=60; headless=0; docked=0; dump=0; envs=""; keys=""; framekeys=""; det=0; hash=0
exe="private/p4au/build/p4au"
while [ $# -gt 0 ]; do
    case "$1" in
        --headless) headless=1; shift ;;
        --docked) docked=1; shift ;;
        --dump-every) dump="$2"; shift 2 ;;
        --env) envs="$2"; shift 2 ;;
        --keys) keys="$2"; shift 2 ;;
        --frame-keys) framekeys="$2"; shift 2 ;;
        --deterministic) det=1; shift ;;
        --hash-every) hash="$2"; shift 2 ;;
        --exe) exe="$2"; shift 2 ;;
        *) seconds="$1"; shift ;;
    esac
done
run="private/p4au/runs/$name"
rm -rf "$run"; mkdir -p "$run/frames"
rm -rf private/p4au/frames

envs_arr=(NX_LOG="$run/nx.log" NX_MEM_LIMIT_GB=10 NX_GPU=discrete NX_FPS_CAP=60)
[ "$headless" = 1 ] && envs_arr+=(NX_HEADLESS=1 NX_MUTE=1)
[ "$docked" = 0 ] && envs_arr+=(NX_HANDHELD=1)
[ "$dump" -gt 0 ] && envs_arr+=(NX_DUMP_FRAMES="$dump")
[ -n "$keys" ] && envs_arr+=(NX_INPUT_SCRIPT="$keys")
[ -n "$framekeys" ] && envs_arr+=(NX_INPUT="$framekeys")
[ "$det" = 1 ] && envs_arr+=(NX_DETERMINISTIC=1 NX_DET_HASH_EVERY="${hash:-10}")
[ "$hash" -gt 0 ] && [ "$det" = 0 ] && envs_arr+=(NX_DET_HASH_EVERY="$hash")
if [ -n "$envs" ]; then IFS=';' read -ra extra <<< "$envs"; envs_arr+=("${extra[@]}"); fi
env -u NX_DETERMINISTIC -u NX_DET_HASH_EVERY -u NX_DET_TRACE -u NX_FS_DELAY_US -u NX_DATA_ROOT \
    "${envs_arr[@]}" "$exe" > "$run/stdout.txt" 2> "$run/stderr.txt" &
pid=$!
sleep "$seconds"
if kill -0 "$pid" 2>/dev/null; then kill "$pid"; wait "$pid" 2>/dev/null; echo "killed after ${seconds}s"; else wait "$pid"; echo "exited $?"; fi
sleep 0.5
[ -d private/p4au/frames ] && mv private/p4au/frames/* "$run/frames/" 2>/dev/null || true
[ -f private/p4au/profile.txt ] && mv private/p4au/profile.txt "$run/profile.txt"
log="$run/nx.log"
if [ -f "$log" ]; then echo "nx.log: $(wc -c < "$log") bytes, $(wc -l < "$log") lines"; fi
echo "frames: $(ls "$run/frames" 2>/dev/null | wc -l)"
