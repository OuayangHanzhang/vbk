#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."

SERVER=./vblk-server
CLI=./vblk-cli-short
SOCK=/tmp/vblk.sock

if pgrep -f vblk-server >/dev/null 2>&1; then
  echo "[INFO] kill old server" >&2
  pkill -f vblk-server || true
  sleep 0.2
fi
rm -f "$SOCK"
$SERVER &
SVPID=$!
echo "[INFO] server pid=$SVPID"
sleep 0.5

# Prepare input data (aligned sizes)
python3 - <<'PY'
open('file1.bin','wb').write(bytes([i%256 for i in range(65536)]))
open('file2.bin','wb').write(bytes([(255-i)%256 for i in range(65536)]))
PY

# Drive CLI via here-doc
$CLI <<'EOF'
create dev1 268435456 32
start dev1
create dev2 268435456 32
start dev2
use dev1
write file1.bin 0
read out1.bin 0 65536
use dev2
write file2.bin 0
read out2.bin 0 65536
quit
EOF

cmp file1.bin out1.bin && echo "[OK] dev1 data verified" || { echo "[FAIL] dev1 mismatch"; exit 1; }
cmp file2.bin out2.bin && echo "[OK] dev2 data verified" || { echo "[FAIL] dev2 mismatch"; exit 1; }

echo "[INFO] reconnect test"
$CLI <<'EOF'
reconnect dev1
status
quit
EOF

kill $SVPID || true
echo "[DONE] multi device test passed"
