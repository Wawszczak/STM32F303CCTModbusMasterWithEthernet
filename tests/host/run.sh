#!/bin/sh
# Run one host test binary the safe way: without ASLR and with a time limit.
#   ./run.sh build/test_telemetry [args]
# With ASLR on, as WSL2 has it (vm.mmap_rnd_bits = 32), gcc-9 AddressSanitizer
# hangs in its own start-up about one run in four, printing
# "AddressSanitizer:DEADLYSIGNAL" forever, whatever the test does.
# Exit code: the binary's, or 124 if it ran out of time.
exec timeout "${RUN_TIMEOUT_S:-600}" setarch "$(uname -m)" -R "$@"
