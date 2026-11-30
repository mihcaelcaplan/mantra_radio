#!/bin/sh
# Runs esp32_sim against dummy_peer: smooth, then 60 ms bursts.
# Fails if the handshake fails, the hold buffer drops audio, or the peer
# underruns while streaming (from the last engine.stats the sim received;
# the peer's own exit line also counts the drain after the sim stops).
# Drift corrections are reported, not judged: see docs/bridge/ open
# questions on bursty arrival.
set -u
SOCK="$1"
status=0
for BURST in 0 60; do
  ./build/dummy_peer --sock "$SOCK" --seconds 6 2> build/peer.log &
  PEER=$!
  sleep 0.3
  ./build/esp32_sim --sock "$SOCK" --burst "$BURST" --seconds 5 --quiet 2> build/sim.log
  SIM=$?
  wait $PEER
  echo "--- burst ${BURST} ms"
  tail -2 build/sim.log
  if [ $SIM -ne 0 ]; then echo "FAIL: handshake"; status=1; fi
  if ! grep -q "hold drops 0," build/sim.log; then echo "FAIL: hold buffer dropped audio"; status=1; fi
  if ! grep -q "teensy underruns 0," build/sim.log; then echo "FAIL: peer underran while streaming"; status=1; fi
done
[ $status -eq 0 ] && echo "check: ok"
exit $status
