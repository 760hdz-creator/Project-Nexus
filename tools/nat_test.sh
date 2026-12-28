#!/bin/bash
# Direct play through two simulated home routers (Linux / WSL, root): network namespaces, NAT that drops unknown packets.
# Usage: nat_test.sh <pm_net built for Linux>    Everything it makes is a namespace nxt_* and is removed at the end.
# Expected: two homes and one home connect only with the meeting point; a wrong code is reported.
PM=$(readlink -f "$1"); DIR=$(cd "$(dirname "$0")" && pwd); T=$(mktemp -d)
N="nxt_net nxt_ra nxt_rb nxt_a nxt_a2 nxt_b"
clean() { for n in $N; do ip netns pids $n 2>/dev/null | xargs -r kill 2>/dev/null; ip netns del $n 2>/dev/null; done; }
trap 'clean; rm -rf "${T:?}"' EXIT; clean
for n in $N; do ip netns add $n; ip -n $n link set lo up; done
ip -n nxt_net link add name br0 type bridge; ip -n nxt_net addr add 203.0.113.1/24 dev br0; ip -n nxt_net link set br0 up
router() # name public lan-prefix
{
    ip link add w_$1 netns nxt_net type veth peer name wan netns nxt_$1
    ip -n nxt_net link set w_$1 master br0 up
    ip -n nxt_$1 addr add $2/24 dev wan; ip -n nxt_$1 link set wan up
    ip -n nxt_$1 link add name lan type bridge; ip -n nxt_$1 addr add $3.1/24 dev lan; ip -n nxt_$1 link set lan up
    ip netns exec nxt_$1 sysctl -qw net.ipv4.ip_forward=1
    ip netns exec nxt_$1 iptables -t nat -A POSTROUTING -o wan -j MASQUERADE
    ip netns exec nxt_$1 iptables -A INPUT -j DROP
    ip netns exec nxt_$1 iptables -A FORWARD -i wan -m conntrack ! --ctstate ESTABLISHED,RELATED -j DROP
}
pc() # name router address gateway
{
    ip link add l_$1 netns nxt_$2 type veth peer name eth netns nxt_$1
    ip -n nxt_$2 link set l_$1 master lan up
    ip -n nxt_$1 addr add $3/24 dev eth; ip -n nxt_$1 link set eth up; ip -n nxt_$1 route add default via $4
}
router ra 203.0.113.10 192.168.1; router rb 203.0.113.20 192.168.2
pc a ra 192.168.1.2 192.168.1.1; pc a2 ra 192.168.1.3 192.168.1.1; pc b rb 192.168.2.2 192.168.2.1
cat > $T/stun.py <<'P'
import socket, struct
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.bind(("203.0.113.1", 3478))
while True:
    d, a = s.recvfrom(100)
    s.sendto(b"\x01\x01\x00\x0c" + d[4:20] + b"\x00\x01\x00\x08\x00\x01" + struct.pack(">H", a[1]) + socket.inet_aton(a[0]), a)
P
ip netns exec nxt_net python3 $T/stun.py & ip netns exec nxt_net python3 "$DIR/meet_server.py" > $T/meet.log & sleep 0.5
export PM_DIRECT_STUN=203.0.113.1:3478 PM_DIRECT_UPNP=0
try() # label joiner-pc port meet expected [code]; the cases run at the same time, each with its own ports and logs
{
    export PM_DIRECT_MEET=$4
    local h=$T/h$3.log j=$T/j$3.log r ok=ok
    ip netns exec nxt_a timeout 16 "$PM" --direct-host 2 --direct-port $3 --tag t --game-connect 1 > $h 2>&1 & local pid=$!
    sleep 1.5
    ip netns exec $2 timeout 12 "$PM" --direct-join ${6:-203.0.113.10:$3} --tag t --game-listen $3 > $j 2>&1
    grep -q "JOINED" $j && r=joined || r=blocked
    [ $r = $5 ] || { ok=FAIL; touch $T/failed; }
    echo "$ok  $1: $r | host: $(grep -a 'meeting' $h | tail -1) | joiner: $(grep -a 'meeting' $j | tail -1)"
    [ $ok = ok ] || cat $h $j
    kill $pid 2>/dev/null; wait $pid 2>/dev/null
}
ON=203.0.113.1:28130
try "two homes, no meeting point" nxt_b 28121 0 blocked & p="$!"
try "two homes, meeting point" nxt_b 28122 $ON joined & p="$p $!"
try "one home, no meeting point" nxt_a2 28123 0 blocked & p="$p $!"
try "one home, meeting point" nxt_a2 28124 $ON joined & p="$p $!"
try "meeting point down" nxt_b 28125 203.0.113.1:9 blocked & p="$p $!"
try "wrong code" nxt_b 28126 $ON blocked 203.0.113.10:4444 & p="$p $!"
wait $p
[ ! -e $T/failed ]
