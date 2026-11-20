#!/bin/bash
# Fix subhurd-add SSH poll target: poll 127.0.0.1:$PORT instead of $IP:22
sed -i 's|exec 3<>/dev/tcp/$IP/22|exec 3<>/dev/tcp/127.0.0.1/$PORT|' /var/lib/subhurds/bin/subhurd-add
grep 'dev/tcp' /var/lib/subhurds/bin/subhurd-add
