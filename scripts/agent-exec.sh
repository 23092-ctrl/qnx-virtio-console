#!/usr/bin/env bash
# Runs a command in the QNX guest through the guest agent (no network, no ssh) and prints its
# output: guest-exec, then guest-exec-status until it exits.
#   scripts/agent-exec.sh uname -a
set -euo pipefail
V=(virsh -c qemu:///session qemu-agent-command "${DOMAIN:-qnx}")
args=$(python3 -c 'import json,sys; print(json.dumps(sys.argv[1:]))' "${@:2}")
pid=$("${V[@]}" "{\"execute\":\"guest-exec\",\"arguments\":{\"path\":\"$1\",\"arg\":$args,\"capture-output\":true}}" |
	python3 -c 'import json,sys; print(json.load(sys.stdin)["return"]["pid"])')
for i in $(seq 1 50); do
	out=$("${V[@]}" "{\"execute\":\"guest-exec-status\",\"arguments\":{\"pid\":$pid}}")
	if python3 -c 'import json,sys; sys.exit(0 if json.loads(sys.argv[1])["return"]["exited"] else 1)' "$out"; then
		python3 -c 'import json,sys,base64; r=json.loads(sys.argv[1])["return"]
sys.stdout.write(base64.b64decode(r.get("out-data","")).decode(errors="replace"))
sys.stderr.write(base64.b64decode(r.get("err-data","")).decode(errors="replace"))
sys.exit(r.get("exitcode", 1))' "$out"
		exit $?
	fi
	sleep 0.1
done
echo "timed out" >&2; exit 1
