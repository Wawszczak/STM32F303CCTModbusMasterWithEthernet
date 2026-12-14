#!/bin/sh
# Prepare the /data volume, then hand over to supervisord.
set -e
: "${GWMAN_DATA:=/data}"
export GWMAN_DATA
mkdir -p "$GWMAN_DATA/tftp" "$GWMAN_DATA/logs/_tftp" "$GWMAN_DATA/syslog-ng" /run/gwman
# included by syslog-ng.conf; the panel rewrites it (central syslog forwarding)
[ -f "$GWMAN_DATA/syslog-ng/forward.conf" ] || echo "# no forwarding" > "$GWMAN_DATA/syslog-ng/forward.conf"
chmod 0755 "$GWMAN_DATA/tftp"
exec /usr/bin/supervisord -c /etc/supervisor/supervisord.conf
