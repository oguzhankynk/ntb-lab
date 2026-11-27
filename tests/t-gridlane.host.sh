#!/bin/sh
# Host side of t-gridlane.sh: compare both runs with gridlane's Python
# reference, and print the halo exchange time of each.
SHARE="$1"
GL="${GRIDLANE:?}"
for dp in ntb tcp; do
    echo "== data plane: $dp"
    python3 "$GL/python/compare.py" --run "$SHARE/gs-$dp" | tail -n 1 || exit 1
    python3 -c "import json,sys; r=json.load(open(sys.argv[1])); x=[k['exchange_ms'] for k in r['ranks'] if k['exchange_ms']]; print('wall %.1f ms, halo exchange %.1f ms per simulation rank (mean)' % (r['wall_ms'], sum(x)/len(x)))" "$SHARE/gs-$dp/report.json"
done
