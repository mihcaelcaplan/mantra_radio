# PlatformIO pre-build script (extra_scripts = pre:../tools/pio_gen_pins.py in
# both projects): regenerates bridge_pins.h from pins.json and stops the build
# if the wiring is invalid. Docs are only checked here; gen_pins.py run by
# hand rewrites them.
import os
import sys

Import("env")  # noqa: F821 (provided by PlatformIO)

sys.path.insert(0, os.path.join(env.subst("$PROJECT_DIR"), "..", "tools"))  # noqa: F821
import gen_pins  # noqa: E402

try:
    gen_pins.generate(write_docs=False)
except gen_pins.PinError as err:
    sys.stderr.write(f"{err}\n")
    env.Exit(1)  # noqa: F821
