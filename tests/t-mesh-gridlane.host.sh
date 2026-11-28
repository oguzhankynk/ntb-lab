#!/bin/sh
# Host side of t-mesh-gridlane.sh: the same checks as for two VMs.
exec "$(dirname "$0")/t-gridlane.host.sh" "$@"
