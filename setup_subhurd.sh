#!/bin/bash
# Setup networking for subhurds: install multiplexer, re-point pfinet,
# then start subhurd-add demo and verify SSH.
# Run with nohup since re-pointing pfinet breaks the current SSH connection.
set -e

BASE=/var/lib/subhurds
LOGFILE=/tmp/subhurd_setup.log

exec > "$LOGFILE" 2>&1

echo "=== Starting subhurd network setup ==="

# Step 1: Install the multiplexer (ignore "already exists" error)
echo "Installing eth-multiplexer..."
settrans -fg /dev/eth0m /hurd/eth-multiplexer --interface=/dev/eth0 2>/dev/null || true
echo "Multiplexer check done."

# Step 2: Kill old pfinet and restart with multiplexer interface
PFOLD=$(ps -e -o pid,args | grep '[p]finet' | awk '{print $1}')
echo "Killing old pfinet (PID $PFOLD)..."
kill $PFOLD 2>/dev/null || true
sleep 3

# Verify dead
if kill -0 $PFOLD 2>/dev/null; then
  echo "Force killing pfinet..."
  kill -9 $PFOLD 2>/dev/null || true
  sleep 1
fi

echo "Starting pfinet with --interface=/dev/eth0m/0..."
/hurd/pfinet -6 --interface=/dev/eth0m/0 /servers/socket/26 &
sleep 5

# Verify pfinet is running
PFNEW=$(ps -e -o pid,args | grep '[p]finet' | awk '{print $1}')
if [ -z "$PFNEW" ]; then
  echo "ERROR: pfinet failed to start!"
  exit 1
fi
echo "New pfinet running (PID $PFNEW)"

# Step 3: Test network connectivity
echo "Testing loopback..."
nc -v -w 3 127.0.0.1 22 < /dev/null 2>&1 && echo "SSH_PORT_REACHABLE" || echo "SSH_PORT_NOT_REACHABLE"

echo "Testing subhurd IP (10.10.10.2:22)..."
nc -v -w 5 10.10.10.2 22 < /dev/null 2>&1 && echo "SUBHURD_SSH_REACHABLE" || echo "SUBHURD_SSH_NOT_REACHABLE_YET"

# Step 4: Clean up old demo
echo "Cleaning up old demo..."
$BASE/bin/subhurd-del demo 2>/dev/null || true

# Step 5: Run subhurd-add demo
echo "Running subhurd-add demo..."
SUBHURD_BASEDEV='device:@/dev/disk:wd0' $BASE/bin/subhurd-add demo
echo "subhurd-add exit code: $?"

# Step 6: Wait and verify SSH
echo "Waiting for subhurd SSH..."
sleep 10
nc -v -w 5 127.0.0.1 2201 < /dev/null 2>&1 && echo "SUBHURD_VIA_TCPSPLICE_REACHABLE" || echo "SUBHURD_VIA_TCPSPLICE_NOT_REACHABLE"

echo "=== Setup complete ==="
