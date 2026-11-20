#!/bin/bash
echo "=== bin contents ==="
ls -la /var/lib/subhurds/bin/ 2>/dev/null
echo "=== demo dir ==="
ls -la /var/lib/subhurds/demo/ 2>/dev/null || echo "NO_DEMO"
echo "=== slots ==="
ls -la /var/lib/subhurds/.slots/ 2>/dev/null || echo "NO_SLOTS"
echo "=== processes ==="
ps aux | grep -E 'boot|tcpsplice|pfinet|ext2fs' | grep -v grep
echo "=== pfinet cmd ==="
ps -e -o pid,args | grep '[p]finet'
echo "=== eth0m ==="
ls -la /dev/eth0m/ 2>/dev/null
