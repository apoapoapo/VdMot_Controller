#!/bin/sh
# Runs as root: restricts the outgoing traffic, then starts the command as
# the unprivileged user "node" without any capabilities (so the rules
# cannot be changed from inside).
set -eu

if [ -z "${CONTROLLER_IP:-}" ]; then
    echo "CONTROLLER_IP is not set (see .env.example)" >&2
    exit 1
fi

# Local networks are blocked except DNS and the controller's web server;
# the internet stays reachable (Claude needs it).
iptables -F OUTPUT
iptables -A OUTPUT -o lo -j ACCEPT
iptables -A OUTPUT -m conntrack --ctstate ESTABLISHED,RELATED -j ACCEPT
iptables -A OUTPUT -p udp --dport 53 -j ACCEPT
iptables -A OUTPUT -p tcp --dport 53 -j ACCEPT
iptables -A OUTPUT -d "$CONTROLLER_IP" -p tcp --dport 80 -j ACCEPT
for net in 10.0.0.0/8 172.16.0.0/12 192.168.0.0/16 169.254.0.0/16 100.64.0.0/10; do
    iptables -A OUTPUT -d "$net" -j REJECT
done
if command -v ip6tables >/dev/null 2>&1; then
    ip6tables -F OUTPUT 2>/dev/null || true
    ip6tables -A OUTPUT -o lo -j ACCEPT 2>/dev/null || true
    for net in fc00::/7 fe80::/10; do
        ip6tables -A OUTPUT -d "$net" -j REJECT 2>/dev/null || true
    done
fi

# instructions for Claude in the working directory
if [ ! -f /work/CLAUDE.md ]; then
    cp /opt/vdmot/CLAUDE.md /work/CLAUDE.md
fi
chown -R node:node /work /home/node

exec setpriv --reuid=node --regid=node --init-groups \
    --inh-caps=-all --bounding-set=-all \
    env HOME=/home/node "$@"
