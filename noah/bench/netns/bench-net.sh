#!/bin/sh
# Sunshine-NOAH bench network path in the gaming PC's WSL (run as root).
#
#   bench-net.sh up | down | status
#
# Topology (two netem stages per direction, so the static stage A keeps its seeded PRNG and
# loss state while the scheduler changes stage B):
#
#   root ns                     netns bench-r (router)              netns bench-c (client)
#   relays on 10.99.0.1  bh0 ==== br0 10.99.0.2   br1 10.99.1.1 ==== bc0 10.99.1.2  noah-bench-client
#
#   down (PC -> client): bh0 egress = stage A (delay, jitter, loss)
#                        br1 egress = stage B (capacity, queue, delay spikes)
#   up   (client -> PC): bc0 egress = stage A,  br0 egress = stage B
#
# Relays (root ns, userspace, as in production): WSL mirrored networking shares one port space
# with Windows, so nothing here may bind a Sunshine port (47984, 47989, 47990, 47998-48000,
# 48010) on any address. The bench relays listen on 10.99.0.1 at port - 10000 (37984, 37989,
# 38010 TCP via socat; 37998-38000 UDP via moonlight-udp-relay.py) and forward to Sunshine on
# 127.0.0.1. (+20000 would exceed 65535, and +10000 is production's.) Inside bench-c, nftables
# DNAT maps 10.99.0.1:<standard port> to the relay port, so the client uses the standard ports.
# The production units (dafleet-moonlight-*) are never touched.
#
# MTU 1300 on every bench link, as on the Cloudflare Mesh path. Offloads are disabled so netem
# sees real packets.
set -eu
TC=${TC:-/opt/noah-bench/iproute2/sbin/tc}
RELAY=${RELAY:-/usr/local/libexec/dafleet/moonlight-udp-relay.py}
HOST_IP=10.99.0.1 R0_IP=10.99.0.2 R1_IP=10.99.1.1 CLIENT_IP=10.99.1.2
TCP_PORTS="47984 47989 48010" UDP_PORTS="47998 47999 48000" OFFSET=-10000
MTU=1300

relay_port() { echo $(($1 + OFFSET)); }

units() { systemctl list-units --all --plain --no-legend 'noah-bench-relay-*' | awk '{print $1}'; }

up() {
  [ -x "$TC" ] || { echo "missing $TC (see noah/bench/README.md)" >&2; exit 1; }
  [ -r "$RELAY" ] || { echo "missing $RELAY" >&2; exit 1; }
  if ip netns list | grep -qw bench-c; then echo "already up"; return 0; fi
  ip netns add bench-r
  ip netns add bench-c
  ip link add bh0 type veth peer name br0 netns bench-r
  ip -n bench-r link add br1 type veth peer name bc0 netns bench-c
  ip addr add $HOST_IP/30 dev bh0
  ip -n bench-r addr add $R0_IP/30 dev br0
  ip -n bench-r addr add $R1_IP/30 dev br1
  ip -n bench-c addr add $CLIENT_IP/30 dev bc0
  for spec in ":bh0" "bench-r:br0" "bench-r:br1" "bench-c:bc0"; do
    ns=${spec%%:*} dev=${spec#*:}
    if [ -n "$ns" ]; then nx="ip netns exec $ns"; else nx=""; fi
    $nx ip link set "$dev" mtu $MTU up
    $nx ethtool -K "$dev" gro off gso off tso off tx off rx off >/dev/null 2>&1 || true
  done
  ip -n bench-r link set lo up
  ip -n bench-c link set lo up
  ip netns exec bench-r sysctl -qw net.ipv4.ip_forward=1
  ip route add 10.99.1.0/30 via $R0_IP dev bh0
  ip -n bench-c route add default via $R1_IP
  # Client-side DNAT: standard Sunshine ports on 10.99.0.1 -> relay ports.
  {
    echo "table ip noah_bench_nat {"
    echo "  chain output { type nat hook output priority -100; policy accept;"
    for p in $TCP_PORTS; do echo "    ip daddr $HOST_IP tcp dport $p dnat to $HOST_IP:$(relay_port $p)"; done
    for p in $UDP_PORTS; do echo "    ip daddr $HOST_IP udp dport $p dnat to $HOST_IP:$(relay_port $p)"; done
    echo "  }"
    echo "}"
  } | ip netns exec bench-c nft -f -
  # Relays as transient units, so they are easy to find, log and stop.
  for p in $TCP_PORTS; do
    systemd-run --quiet --unit "noah-bench-relay-tcp-$p" --property=Restart=on-failure \
      socat TCP4-LISTEN:"$(relay_port $p)",bind=$HOST_IP,reuseaddr,fork,range=$CLIENT_IP/32 TCP4:127.0.0.1:$p
  done
  maps=""
  for p in $UDP_PORTS; do maps="$maps $(relay_port $p):$p"; done
  # shellcheck disable=SC2086
  systemd-run --quiet --unit noah-bench-relay-udp --property=Restart=on-failure --property=Nice=-5 \
    /usr/bin/python3 -I "$RELAY" --listen $HOST_IP --upstream 127.0.0.1 --allow $CLIENT_IP --idle 30 $maps
  sleep 1
  status
}

down() {
  for u in $(units); do systemctl stop "$u" 2>/dev/null || true; systemctl reset-failed "$u" 2>/dev/null || true; done
  ip link del bh0 2>/dev/null || true
  ip netns del bench-c 2>/dev/null || true
  ip netns del bench-r 2>/dev/null || true
  echo "down"
}

status() {
  ip netns list | grep -E 'bench-(r|c)' || echo "no bench namespaces"
  for u in $(units); do printf '%s %s\n' "$u" "$(systemctl is-active "$u")"; done
  ss -lntu | awk -v ip=$HOST_IP '$5 ~ ip {print "listen", $1, $5}'
  for spec in ":bh0" "bench-r:br0" "bench-r:br1" "bench-c:bc0"; do
    ns=${spec%%:*} dev=${spec#*:}
    if [ -n "$ns" ]; then nx="ip netns exec $ns"; else nx=""; fi
    $nx "$TC" qdisc show dev "$dev" 2>/dev/null | sed "s/^/$dev: /" || true
  done
}

case "${1:-}" in
  up) up ;;
  down) down ;;
  status) status ;;
  *) echo "usage: $0 up|down|status" >&2; exit 2 ;;
esac
