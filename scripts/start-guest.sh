#!/usr/bin/env bash
# Copies devc-virtio-console and qnx-ga to the QNX guest and starts them (logs in /tmp on QNX).
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
SSH=(ssh -o LogLevel=ERROR -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -p 2222 root@localhost)
for i in $(seq 1 40); do "${SSH[@]}" -o BatchMode=yes -o ConnectTimeout=2 true 2>/dev/null && break; sleep 2; done
"${SSH[@]}" 'slay -f -s KILL qnx-ga >/dev/null 2>&1; slay -f -s KILL devc-virtio-console >/dev/null 2>&1; sleep 0.3; true'
scp -q -o LogLevel=ERROR -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -P 2222 \
	"$ROOT"/build/devc-virtio-console root@localhost:/tmp/dvc.new
scp -q -o LogLevel=ERROR -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -P 2222 \
	"$ROOT"/build/qnx-ga root@localhost:/tmp/qga.new
[ -x "$ROOT"/build/vport-test ] && scp -q -o LogLevel=ERROR -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
	-P 2222 "$ROOT"/build/vport-test root@localhost:/tmp/vport-test.new
"${SSH[@]}" 'cd /tmp && mv -f dvc.new devc-virtio-console && mv -f qga.new qnx-ga &&
	{ [ -f vport-test.new ] && mv -f vport-test.new vport-test; true; } &&
	nohup ./devc-virtio-console > vc.log 2>&1 & sleep 1;
	nohup /tmp/qnx-ga > /tmp/ga.log 2>&1 & sleep 0.5; cat /tmp/vc.log /tmp/ga.log'
