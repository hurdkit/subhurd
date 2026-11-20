#!/bin/bash
# Complete setup: multiplexer + pfinet re-point + subhurd-add demo
# Runs with nohup since pfinet re-point breaks SSH.
BASE=/var/lib/subhurds
LOGFILE=/tmp/subhurd_final.log

exec > "$LOGFILE" 2>&1

echo "=== Step 1: Install eth-multiplexer ==="
settrans -fg /dev/eth0m /hurd/eth-multiplexer --interface=/dev/eth0 2>/dev/null || true
settrans -c /dev/eth0m /hurd/eth-multiplexer --interface=/dev/eth0 2>&1 || true
echo "Multiplexer installed."

echo "=== Step 2: Kill old pfinet ==="
PFOLD=$(ps -e -o pid,args | grep '[p]finet' | awk '{print $1}')
echo "Old pfinet PID: $PFOLD"
kill $PFOLD 2>/dev/null || true
sleep 3
if kill -0 $PFOLD 2>/dev/null; then
  kill -9 $PFOLD 2>/dev/null || true
  sleep 1
fi
echo "Old pfinet killed."

echo "=== Step 3: Start pfinet with multiplexer interface ==="
/hurd/pfinet -6 --interface=/dev/eth0m/0 /servers/socket/26 &
sleep 5

PFNEW=$(ps -e -o pid,args | grep '[p]finet' | awk '{print $1}')
echo "New pfinet: $PFNEW"
if [ -z "$PFNEW" ]; then
  echo "ERROR: pfinet failed to start!"
  exit 1
fi

echo "=== Step 4: Test network connectivity ==="
nc -v -w 3 127.0.0.1 22 < /dev/null 2>&1 && echo "LOOPBACK_SSH_OK" || echo "LOOPBACK_SSH_FAIL"
nc -v -w 5 10.10.10.2 22 < /dev/null 2>&1 && echo "SUBHURD_SSH_OK" || echo "SUBHURD_SSH_FAIL_YET"

echo "=== Step 5: Clean up old demo ==="
$BASE/bin/subhurd-del demo 2>/dev/null || true

echo "=== Step 6: Run subhurd-add demo ==="
SUBHURD_BASEDEV='device:@/dev/disk:wd0' $BASE/bin/subhurd-add demo
echo "subhurd-add exit code: $?"

echo "=== Step 7: Verify SSH via tcpsplice ==="
sleep 15
nc -v -w 5 127.0.0.1 2201 < /dev/null 2>&1 && echo "TCPSPLICE_OK" || echo "TCPSPLICE_FAIL"

echo "=== Setup complete ==="
