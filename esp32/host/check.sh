#!/bin/sh
# Runs esp32_sim against dummy_peer on virtual time (--virtual), so the
# result doesn't depend on machine load. Cases:
#   smooth, 60, 100 ms bursts : hand-shake, no hold drops, no underruns
#   150 ms bursts        : reported only, to show where the limit is
#   peer reset at 2 s    : the sim notices, re-hand-shakes, keeps streaming
#   version mismatch     : the handshake must fail, with link.error 1
# Drift corrections are reported, not judged (docs/bridge/open-questions.md).
set -u
SOCK="$1"
status=0
fail() { echo "FAIL: $1"; status=1; }

run() {  # run NAME "peer args" "sim args"
  ./build/dummy_peer --sock "$SOCK" --virtual $2 2> build/peer.log &
  PEER=$!
  sleep 0.3
  ./build/esp32_sim --sock "$SOCK" --seconds 5 --quiet --virtual $3 2> build/sim.log
  SIM=$?
  wait $PEER
  echo "--- $1"
  grep -E "done|drift|reset|mismatch|linktest" build/sim.log | sed 's/^/  /'
}

streams_cleanly() {
  [ $SIM -eq 0 ] || fail "handshake"
  grep -q "hold drops 0," build/sim.log || fail "hold buffer dropped audio"
  if grep -q "teensy underruns" build/sim.log; then
    grep -q "teensy underruns 0," build/sim.log || fail "peer underran while streaming"
  else
    fail "no engine.stats received"
  fi
}

run "smooth" "" "--burst 0";        streams_cleanly
run "60 ms bursts" "" "--burst 60";   streams_cleanly
run "100 ms bursts" "" "--burst 100"; streams_cleanly

# The limit: reported, not judged. Bursts longer than the 186 ms hold
# buffer must drop audio; this shows how 150 ms fares.
run "150 ms bursts (limit, not judged)" "" "--burst 150"

run "peer reset at 2 s" "--reset-at 2" "--burst 0"
streams_cleanly
grep -q "peer resets 1," build/sim.log || fail "peer reset not detected"

# Master::set() end to end: a synth.param and an fx.param reach the peer,
# and are sent again after the peer resets (errors.md: peer reset).
run "settings, peer reset at 2 s" "--reset-at 2" "--burst 0 --set filter=1200,0.3 --set reverb=0.7,0.25"
grep "settings" build/peer.log | sed 's/^/  /'
streams_cleanly
grep -q "peer resets 1," build/sim.log || fail "peer reset not detected"
grep -q "settings 4," build/peer.log || fail "settings not re-sent after the reset (want 2 + 2)"

run "version mismatch" "--version 2" "--burst 0"
[ $SIM -ne 0 ] || fail "mismatched versions hand-shook"
grep -q "version mismatch" build/sim.log || fail "mismatch not reported"
grep -q "version mismatch" build/peer.log || fail "peer didn't see the mismatch"

run "link test" "" "--link-test"
[ $SIM -eq 0 ] || fail "link test"
grep -q "linktest PASS" build/sim.log || fail "link test did not pass"

[ $status -eq 0 ] && echo "check: ok"
exit $status
