#!/bin/bash
echo "=== Setup log ==="
cat /tmp/subhurd_setup.log 2>/dev/null || echo "NO_SETUP_LOG"
echo "=== nohup.out ==="
cat /tmp/nohup.out 2>/dev/null || echo "NO_NOHUP"
echo "=== Processes ==="
ps aux | grep -E 'boot|tcpsplice|pfinet|multiplexer' | grep -v grep
echo "=== Demo ==="
ls -la /var/lib/subhurds/demo/ 2>/dev/null || echo "NO_DEMO"
echo "=== Config ==="
cat /var/lib/subhurds/demo/config 2>/dev/null || echo "NO_CONFIG"
echo "=== Pids ==="
ls -la /var/lib/subhurds/demo/pids/ 2>/dev/null || echo "NO_PIDS"
