#!/bin/bash
echo "=== eth0m contents ==="
ls -la /dev/eth0m/ 2>/dev/null || echo "NO_ETH0M"
echo "=== eth-multiplexer process ==="
ps aux | grep '[e]th-multiplexer'
echo "=== pfinet process ==="
ps -e -o pid,args | grep '[p]finet'
