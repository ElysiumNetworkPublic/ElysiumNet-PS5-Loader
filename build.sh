#!/bin/bash
# Usage: PS5_PAYLOAD_SDK=/path/to/ps5-payload-sdk bash build.sh
# Output: ElysiumNet.elf in this folder. Set DEBUG=1 for a logging build.
set -e
cd "$(dirname "$0")"
: "${PS5_PAYLOAD_SDK:?set PS5_PAYLOAD_SDK to your installed PS5 payload SDK}"
"$PS5_PAYLOAD_SDK/bin/prospero-clang" -O2 -Wall -Wextra -Wno-sign-compare -Wno-unused-parameter -DELYSIUMNET_DEBUG=${DEBUG:-0} main.c pt.c -lkernel_sys -o ElysiumNet.elf
"$PS5_PAYLOAD_SDK/bin/prospero-strip" --strip-unneeded ElysiumNet.elf
