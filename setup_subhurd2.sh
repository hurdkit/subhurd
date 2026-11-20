#!/bin/bash
# Re-point pfinet to multiplexer and set up subhurd demo.
# Run with nohup: killing pfinet breaks SSH.
set -e

BASE=/var/lib/subhurds
LOGFILE=/tmp/subhurd_setup2.log

exec > "$LOGFILE" 2>&1

echo "=== Step 1: Kill old pfinet ==="
PFOLD=$(ps -e -o pid,args | grep '[p]finet' | awk '{print $1}')
echo "Old pfinet PID: $PFOLD"
kill $PFOLD 2>/dev/null || true
sleep 3
if kill -0 $PFOLD 2>/dev/null; then
  kill -9 $PFOLD 2>/dev/null || true
  sleep 1
fi
echo "Old pfinet killed."

echo "=== Step 2: Start pfinet with multiplexer interface ==="
/hurd/pfinet -6 --interface=/dev/eth0m/0 /servers/socket/26 &
sleep 5

PFNEW=$(ps -e -o pid,args | grep '[p]finet' | awk '{print $1}')
echo "New pfinet: $PFNEW"
if [ -z "$PFNEW" ]; then
  echo "ERROR: pfinet failed to start!"
  exit 1
fi

echo "=== Step 3: Test network ==="
nc -v -w 3 127.0.0.1 22 < /dev/null 2>&1 && echo "LOOPBACK_SSH_OK" || echo "LOOPBACK_SSH_FAIL"
nc -v -w 5 10.10.10.2 22 < /dev/null 2>&1 && echo "SUBHURD_SSH_OK" || echo "SUBHURD_SSH_FAIL_YET"

echo "=== Step 4: Clean up demo ==="
$BASE/bin/subhurd-del demo 2>/dev/null || true

echo "=== Step 5: Run subhurd-add demo ==="
SUBHURD_BASEDEV='device:@/dev/disk:wd0' $BASE/bin/subhurd-add demo
echo "subhurd-add exit code: $?"

echo "=== Step 6: Verify SSH via tcpsplice ==="
sleep 10
nc -v -w 5 127.0.0.1 2201 < /dev/null 2>&1 && echo "TCPSPLICE_OK" || echo "TCPSPLICE_FAIL"

echo "=== Setup complete ==="
