#!/bin/bash
echo "=== Setup3 log ==="
cat /tmp/setup3.out 2>/dev/null || echo "NO_SETUP3_OUT"
echo "=== Setup log ==="
cat /tmp/subhurd_setup.log 2>/dev/null || echo "NO_SETUP_LOG"
echo "=== Processes ==="
ps aux | grep -E 'boot|tcpsplice|pfinet|multiplexer|subhurd|eth-mux' | grep -v grep
echo "=== pfinet cmd ==="
ps -e -o pid,args | grep '[p]finet'
echo "=== Demo ==="
ls -la /var/lib/subhurds/demo/ 2>/dev/null || echo "NO_DEMO"
echo "=== Config ==="
cat /var/lib/subhurds/demo/config 2>/dev/null || echo "NO_CONFIG"
echo "=== Pids ==="
ls -la /var/lib/subhurds/demo/pids/ 2>/dev/null || echo "NO_PIDS"
echo "=== eth0m ==="
ls -la /dev/eth0m/ 2>/dev/null || echo "NO_ETH0M"
