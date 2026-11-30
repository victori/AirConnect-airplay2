#!/bin/sh
# Smoke-test the ACAP-patched Shairport Sync child on the Linux host:
# the patched binary must select the "acap" backend from an
# adapter-style config and connect to the receiver IPC socket.
# Framing itself is covered by tests/receiver_airplay2_test against
# acap_fake_child; audio records need a real sender (hardware probe).
#
# Run from tests/airplay2/ on the host that has shairport-sync -V
# reporting ACAP1. Needs nqptp for service_type airplay2.
set -e
cd "$(dirname "$0")"

shairport-sync -V | grep -q ACAP1 || {
    echo "FAIL: installed shairport-sync lacks ACAP1"; exit 1; }

cc -O1 -o /tmp/acap_listener acap_listener.c

SOCK=/tmp/acap-smoke.$$.sock
CONF=/tmp/acap-smoke.$$.conf
trap 'kill $LPID $SPID $NPID 2>/dev/null || true; rm -f "$SOCK" "$CONF"' EXIT

/tmp/acap_listener "$SOCK" > /tmp/acap-smoke.out 2>&1 &
LPID=$!
sleep 1

cat > "$CONF" <<CONFEOF
general = {
  name = "acap-smoke";
  service_type = "airplay2";
  output_backend = "acap";
  ignore_volume_control = "yes";
};
acap = {
  socket = "$SOCK";
  output_rate = 44100;
  output_format = "S16_LE";
  output_channels = 2;
};
CONFEOF

nqptp -d 1 > /tmp/acap-smoke-nqptp.log 2>&1 &
NPID=$!
sleep 1

shairport-sync -c "$CONF" -v > /tmp/acap-smoke-sp.log 2>&1 &
SPID=$!

ok=0
for i in 1 2 3 4 5 6 7 8 9 10; do
    sleep 1
    grep -q CONNECTED /tmp/acap-smoke.out && { ok=1; break; }
    kill -0 $SPID 2>/dev/null || break
done

kill -0 $SPID 2>/dev/null || {
    echo "FAIL: shairport-sync exited"; tail -5 /tmp/acap-smoke-sp.log; exit 1; }
[ "$ok" = 1 ] || { echo "FAIL: child never connected"; \
    tail -5 /tmp/acap-smoke-sp.log; exit 1; }

kill $SPID 2>/dev/null || true
wait $SPID 2>/dev/null || true
grep -q CLOSED /tmp/acap-smoke.out || { echo "FAIL: listener saw no close"; exit 1; }
grep -q 'acap: connected' /tmp/acap-smoke-sp.log || {
    echo "FAIL: acap module did not log the connection"; exit 1; }

echo "acap child smoke ok: patched shairport-sync selected acap and connected to $SOCK"
