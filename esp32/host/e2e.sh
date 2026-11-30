#!/bin/sh
# End to end: esp32_sim against the real Teensy dispatcher
# (teensy_sim --bridge, teensy/lib/bridge_slave), both on virtual time.
# Smooth and 60 ms bursts: hand-shake, stream.control acked, no hold drops,
# no underruns while streaming. Then the link test, once teensy_sim has it.
set -u
SOCK="$1"
TEENSY_SIM="$2"
status=0
fail() { echo "FAIL: $1"; status=1; }

if ! "$TEENSY_SIM" --help 2>&1 | grep -q -- "--virtual"; then
  echo "e2e: $TEENSY_SIM has no --virtual yet (mantra-radio-ae is adding it); skipping"
  exit 0
fi

for BURST in 0 60; do
  "$TEENSY_SIM" --bridge "$SOCK" --virtual > /dev/null 2> build/teensy.log &
  PEER=$!
  sleep 0.3
  ./build/esp32_sim --sock "$SOCK" --seconds 5 --quiet --virtual --burst "$BURST" 2> build/sim.log
  SIM=$?
  wait $PEER
  echo "--- teensy_sim, burst ${BURST} ms"
  grep -E "done|drift" build/sim.log | sed 's/^/  /'
  [ $SIM -eq 0 ] || fail "handshake"
  grep -q "batches acked [1-9]" build/sim.log || fail "stream.control start never acked"
  grep -q "hold drops 0," build/sim.log || fail "hold buffer dropped audio"
  if grep -q "teensy underruns" build/sim.log; then
    grep -q "teensy underruns 0," build/sim.log || fail "teensy_sim underran while streaming"
  else
    fail "no engine.stats received"
  fi
done
# Settings over the bridge (the ESP32's /set path): typed synth, fx and
# engine messages in reliable batches, acked by the real dispatcher.
"$TEENSY_SIM" --bridge "$SOCK" --virtual > /dev/null 2> build/teensy.log &
PEER=$!
sleep 0.3
./build/esp32_sim --sock "$SOCK" --seconds 2 --quiet --virtual \
  --set filter=1200,0.3 --set reverb=0.7,0.25 --set adsr=0.01,0.3,0.6,0.8 --set gain=0.8 2> build/sim.log
SIM=$?
wait $PEER
echo "--- teensy_sim, settings"
grep -E "done" build/sim.log | sed 's/^/  /'
grep -iE "busy|bad msg|error" build/teensy.log | sed 's/^/  teensy: /' | head -3
[ $SIM -eq 0 ] || fail "handshake (settings run)"
grep -q "settings acked 4 (pending 0)" build/sim.log || fail "settings not all acked"
if grep -qE "busy [1-9]|bad msgs [1-9]" build/teensy.log; then fail "teensy_sim rejected settings"; fi

# Link test (bench bring-up path) against the real dispatcher. Skipped,
# not failed, until teensy_sim answers link.test (no report comes back).
"$TEENSY_SIM" --bridge "$SOCK" --virtual > /dev/null 2> build/teensy.log &
PEER=$!
sleep 0.3
./build/esp32_sim --sock "$SOCK" --seconds 3 --quiet --virtual --link-test 2> build/sim.log
SIM=$?
kill $PEER 2>/dev/null; wait $PEER 2>/dev/null
echo "--- teensy_sim, link test"
grep "linktest" build/sim.log | sed 's/^/  /'
if grep -q "teensy no report" build/sim.log; then
  echo "  (teensy_sim doesn't answer link.test yet; skipped)"
elif [ $SIM -ne 0 ]; then
  fail "link test"
fi

[ $status -eq 0 ] && echo "e2e: ok"
exit $status
