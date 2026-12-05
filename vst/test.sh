#!/usr/bin/env bash
# Offline x86 host test under ASan/UBSan (no device needed). See host_test.c.
set -euo pipefail
cd "$(dirname "$0")"
docker run --rm -v "$PWD/..":/w -w /w/vst gcc:12 bash -euxc '
  apt-get update -qq && apt-get install -y -qq libasound2-dev >/dev/null
  mkdir -p /tmp/t
  gcc -O0 -g -fsanitize=address,undefined -std=gnu11 -I../src -c ../src/acid_core.c -o /tmp/t/core.o
  g++ -O0 -g -fsanitize=address,undefined -std=c++17 -I../src -Ibuild -c acid_vst.cpp -o /tmp/t/vst.o
  gcc -O0 -g -fsanitize=address,undefined -std=gnu11 -I../src -Ibuild -c host_test.c -o /tmp/t/host_test.o
  g++ -fsanitize=address,undefined -o /tmp/t/atest /tmp/t/core.o /tmp/t/vst.o /tmp/t/host_test.o -lasound -lpthread -lm
  /tmp/t/atest
  # TO CLIP against a fake mpc-clip-bridge (clip_test.cpp, fake_bridge.h); NO_ALSA counts the live line
  g++ -O0 -g -fsanitize=address,undefined -std=c++17 -DNO_ALSA -I../src -Ibuild -I. -c acid_vst.cpp -o /tmp/t/vst_na.o
  g++ -O0 -g -fsanitize=address,undefined -std=c++17 -DNO_ALSA -I../src -Ibuild -I. -c clip_test.cpp -o /tmp/t/clip_test.o
  g++ -fsanitize=address,undefined -o /tmp/t/ctest /tmp/t/core.o /tmp/t/vst_na.o /tmp/t/clip_test.o -lpthread -lm
  ASAN_OPTIONS=detect_leaks=0 /tmp/t/ctest
'
echo "PASSED"
