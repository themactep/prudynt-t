#!/bin/sh
# Build and run the host-side unit tests (no IMP SDK or codec libraries).
# test_shared_rotation.c (device probe) and http_auth_matrix.py (live camera)
# are intentionally excluded.
set -eu

cd "$(dirname "$0")/.."

CXX=${CXX:-c++}
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT INT TERM

echo "== test_daynight_algo"
$CXX -std=c++17 -Wall -Wextra tests/test_daynight_algo.cpp -o "$out/daynight"
"$out/daynight"

echo "== test_h264_sps_vui"
$CXX -std=c++17 -Wall -Wextra -Isrc tests/test_h264_sps_vui.cpp \
  src/video/H264SpsRewrite.cpp -o "$out/h264"
"$out/h264"

echo "== test_h265_sps_vui"
$CXX -std=c++17 -Wall -Wextra -Isrc tests/test_h265_sps_vui.cpp \
  src/video/H265SpsRewrite.cpp -o "$out/h265"
"$out/h265"

echo "== test_g711"
$CXX -std=c++20 -Wall -Wextra -Werror -Isrc tests/test_g711.cpp -o "$out/g711"
"$out/g711"

echo "== test_rtsp_addr"
$CXX -std=c++20 -Wall -Wextra -Werror -Isrc tests/test_rtsp_addr.cpp -o "$out/rtspaddr"
"$out/rtspaddr"
$CXX -std=c++20 -Wall -Wextra -Werror -DRTSP_IPV6 -Isrc tests/test_rtsp_addr.cpp -o "$out/rtspaddr6"
"$out/rtspaddr6"

echo "== test_msgchannel"
$CXX -std=c++20 -Wall -Wextra -Werror -Isrc tests/test_msgchannel.cpp -o "$out/msgchannel"
"$out/msgchannel"

echo "== test_keyframe_gate"
$CXX -std=c++20 -Wall -Wextra -Werror -Isrc tests/test_keyframe_gate.cpp \
  src/video/BlackFrame.cpp -o "$out/gate"
"$out/gate"

echo "== test_privacy_cover"
$CXX -std=c++20 -Wall -Wextra -Werror -Itests/privacy_stubs -Isrc \
  tests/test_privacy_cover.cpp src/video/BlackFrame.cpp -o "$out/privacy"
"$out/privacy"

echo "== test_video_loss"
$CXX -std=c++20 -Wall -Wextra -Werror -Isrc tests/test_video_loss.cpp -o "$out/videoloss"
"$out/videoloss"

echo "== test_segment_name"
$CXX -std=c++20 -Wall -Wextra -Werror -Isrc tests/test_segment_name.cpp -o "$out/segname"
"$out/segname"

echo "== test_start_gate"
$CXX -std=c++20 -Wall -Wextra -Werror -Isrc tests/test_start_gate.cpp -pthread -o "$out/startgate"
"$out/startgate"

echo "== test_start_thread"
$CXX -std=c++20 -Wall -Wextra -Werror -Isrc tests/test_start_thread.cpp -pthread -o "$out/startthread"
"$out/startthread"

echo "== test_stdin_guard"
if [ "$(uname)" = Linux ]; then
  # A stand-in for libimp, linked the way the camera builds link it.
  ${CC:-cc} -Wall -Wextra -Werror -fPIC -c tests/fake_imp_close.c -o "$out/fakeimp.o"
  ${CC:-cc} -shared "$out/fakeimp.o" -o "$out/libfakeimp.so"
  ar rcs "$out/libfakeimp.a" "$out/fakeimp.o"
  $CXX -std=c++20 -Wall -Wextra -Werror -Isrc -DWITH_FAKE_LIB tests/test_stdin_guard.cpp \
    src/core/stdin_guard.cpp -L"$out" -lfakeimp -Wl,-rpath,"$out" -ldl -o "$out/stdinguard"
  $CXX -std=c++20 -Wall -Wextra -Werror -Isrc -DWITH_FAKE_LIB tests/test_stdin_guard.cpp \
    src/core/stdin_guard.cpp "$out/libfakeimp.a" -static -o "$out/stdinguard_static"
  "$out/stdinguard_static"
  "$out/stdinguard_static" closed
else
  # macOS binds a library's close() to libSystem, so only the direct case.
  $CXX -std=c++20 -Wall -Wextra -Werror -Isrc tests/test_stdin_guard.cpp \
    src/core/stdin_guard.cpp -Wno-deprecated-declarations -o "$out/stdinguard"
fi
"$out/stdinguard"
"$out/stdinguard" closed

echo "== test_rtsp_send_queue"
$CXX -std=c++20 -Wall -Wextra -Werror -Isrc tests/test_rtsp_send_queue.cpp -o "$out/sendqueue"
"$out/sendqueue"
