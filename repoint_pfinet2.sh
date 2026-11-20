#!/bin/bash
# Re-point pfinet to eth-multiplexer port 0
# This allows top-level Hurd to reach subhurd IPs (10.10.10.x)
set -e

echo "Current pfinet:"
ps -e -o pid,args | grep '[p]finet' || true

# Kill old pfinet
echo "Killing old pfinet..."
kill 466 2>/dev/null || true
sleep 2

# Verify it's dead
if kill -0 466 2>/dev/null; then
  echo "WARNING: pfinet still running, forcing..."
  kill -9 466 2>/dev/null || true
  sleep 1
fi

# Start new pfinet with multiplexer interface
echo "Starting pfinet with --interface=/dev/eth0m/0..."
/hurd/pfinet -6 --interface=/dev/eth0m/0 /servers/socket/26 &
PFNEW=$!
sleep 3

# Check if new pfinet is alive
if kill -0 $PFNEW 2>/dev/null; then
  echo "New pfinet started (PID $PFNEW)"
else
  echo "ERROR: New pfinet failed to start!"
  echo "Rolling back: starting old pfinet without --interface..."
  /hurd/pfinet -6 /servers/socket/26 &
  sleep 2
  exit 1
fi

# Test network connectivity
echo "Testing loopback SSH..."
nc -v -w 3 127.0.0.1 22 < /dev/null 2>&1 && echo "SSH_PORT_REACHABLE" || echo "SSH_PORT_NOT_REACHABLE"

echo "Testing subhurd SSH (10.10.10.2:22)..."
nc -v -w 5 10.10.10.2 22 < /dev/null 2>&1 && echo "SUBHURD_SSH_REACHABLE" || echo "SUBHURD_SSH_NOT_REACHABLE"
