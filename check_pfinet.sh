#!/bin/bash
ps aux | grep '[p]finet'
echo "---"
gettrans /servers/socket/2 2>/dev/null || echo "NO_GETTRANS_SOCKET2"
echo "---"
gettrans /dev/eth0 2>/dev/null || echo "NO_GETTRANS_ETH0"
