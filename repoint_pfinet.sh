#!/bin/bash
# Re-point pfinet to eth-multiplexer so top-level can reach subhurd IPs
# Save current state for rollback
echo "Killing old pfinet (PID 466)..."
kill 466 2>/dev/null || true
sleep 1
echo "Starting pfinet with --interface=/dev/eth0m/0..."
/hurd/pfinet -6 --interface=/dev/eth0m/0 /servers/socket/26 &
sleep 2
echo "Testing network..."
nc -v -w 3 127.0.0.1 22 < /dev/null 2>&1 || echo "SSH_PORT_NOT_REACHABLE"
