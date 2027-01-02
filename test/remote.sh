#!/bin/bash
# Agents on separate networks: a relay, and two members that have no route to each other. Linux only, needs root and iproute2.
# usage: remote.sh BINARY [BINARY_OF_THE_MEMBERS]      A second, older binary tests that the versions work together.
set -u
bin=$(realpath "$1") member=$(realpath "${2:-$1}") dir=$(mktemp -d) net=sw$$ bad=0 pids=()
finish() {
  kill "${pids[@]}" 2>/dev/null; wait 2>/dev/null
  for h in hub a b; do ip netns del $net$h; done
  [ $bad = 0 ] || tail -n 20 "$dir"/*.log
  rm -rf "${dir:?}"
}
trap finish EXIT
for h in hub a b; do ip netns add $net$h && ip -n $net$h link set lo up || exit 2; done
link() {  # name, number
  ip link add $net$1 netns $net$1 type veth peer name to-$1 netns ${net}hub
  ip -n $net$1 addr add 10.77.$2.2/24 dev $net$1; ip -n $net$1 link set $net$1 up; ip -n $net$1 route add default via 10.77.$2.1
  ip -n ${net}hub addr add 10.77.$2.1/24 dev to-$1; ip -n ${net}hub link set to-$1 up
}
link a 1; link b 2
run() { local h=$1 x=$member; shift; [ $h = hub ] && x=$bin; ${replace:-} ip netns exec $net$h "$x" --home "$dir/$h" "$@"; }
start() { local h=$1; shift; replace=exec run $h node -v --name $h --skill "who=echo $h" "$@" 2>>"$dir/$h.log" & pids+=($!); }
start_hub() { start hub --advertise 10.77.1.1 --listen '*:7400'; hub=$!; }
check() {  # text, limit in seconds: a must reach b
  local s=$SECONDS
  until [ "$(run a ask b who x --timeout 4 2>/dev/null)" = b ]; do
    if [ $((SECONDS - s)) -gt $2 ]; then echo "FAIL $1"; bad=1; return; fi
    sleep 1
  done
  echo "ok   $1 ($((SECONDS - s)) s)"
}
start_hub; sleep 2
for h in a b; do run $h team join "$(run hub team invite crew)" --name $h >/dev/null || exit 2; done
start a --no-listen
start b --no-listen --skill "back=sh -c '$member --home $dir/b ask a who x'"
check "through the relay" 15
[ "$(run a ask b back x --timeout 15)" = a ] && echo "ok   b delegates back to a" || { echo "FAIL b delegates back to a"; bad=1; }
before=$(grep -c dial "$dir/b.log"); sleep 45
[ "$before" = "$(grep -c dial "$dir/b.log")" ] && echo "ok   a quiet connection stays open" || { echo "FAIL a quiet connection closed"; bad=1; }
kill $hub; wait $hub 2>/dev/null; start_hub
check "the relay starts again" 15
ip -n ${net}hub link set to-b down; sleep 5; ip -n ${net}hub link set to-b up
check "the cable of b was out" 15
ip -n ${net}b addr del 10.77.2.2/24 dev ${net}b; ip -n ${net}b addr add 10.77.2.9/24 dev ${net}b; ip -n ${net}b route add default via 10.77.2.1
check "b has a new address" 50
exit $bad
