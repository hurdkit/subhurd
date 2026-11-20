#!/bin/bash
cat /var/lib/subhurds/net-fallback.sh 2>/dev/null || echo "NO_FALLBACK_SCRIPT"
