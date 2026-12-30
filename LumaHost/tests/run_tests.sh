#!/bin/sh
#
# Builds and runs the tests of LumaHost (and the tests of the session code of Luma).
# Run it from anywhere, it changes to the root of the repository itself:
#
#   LumaHost/tests/run_tests.sh [output directory]      (default: $TMPDIR/luma-tests)
#
# Needs a C++17 compiler and the THAP submodule (headers of CLAP and VST3):
#
#   git submodule update --init THAP
#
# The two plugins of the tests (a CLAP and a VST3 plugin with a GUI, parameters,
# state and a latency) are built from LumaHost/tests/*TestPlugin.cpp. Not run here
# (they need Luma.clap, a session and an LV2 plugin, see the header of the file):
# ClapHostTest.cpp. With the JACK and lilv headers Luma without GUI is built too.
#
# SPDX-License-Identifier: BSD-3-Clause

cd "$(dirname "$0")/../.." || exit 2
OUT="${1:-${TMPDIR:-/tmp}/luma-tests}"
CXX="${CXX:-g++}"
FLAGS="-std=c++17 -O1 -g -Wall -Wextra -pthread"

if [ ! -f THAP/clap/clap/clap.h ] || [ ! -d THAP/vst3/travesty ]; then
    echo "THAP is missing: git submodule update --init THAP"
    exit 2
fi

HOST="-ILumaHost/InterFaces -ILumaHost/Engines"
CLAP="-ITHAP/clap -ILumaHost/ClapHost $HOST"
VST2="-ITHAP/vst2 -ILumaHost/Vst2Host $HOST"
VST3="-ITHAP/vst3 -ILumaHost/Vst3Host $HOST -ILumaHost/tests"

JSFX="-ILumaHost/JsfxHost -Iysfx/include $HOST"
LADSPA="-ILumaHost/LadspaHost $HOST"

mkdir -p "$OUT/clap" "$OUT/vst3/Test.vst3/Contents/x86_64-linux" || exit 2
pass=0
fail=0

# step NAME COMMAND...: the result is shown, the output of a failing step too
step() {
    name="$1"; shift
    if "$@" > "$OUT/$name.log" 2>&1; then
        printf '  ok     %s\n' "$name"
        pass=$((pass + 1))
    else
        printf '  FAILED %s   (%s/%s.log)\n' "$name" "$OUT" "$name"
        tail -n 8 "$OUT/$name.log" | sed 's/^/           /'
        fail=$((fail + 1))
    fi
}

echo "building into $OUT"
step build-clap-test-plugin  $CXX -std=c++17 -shared -fPIC -ITHAP/clap LumaHost/tests/ClapTestPlugin.cpp -o "$OUT/clap/test.clap"
mkdir -p "$OUT/vst2"
step build-vst2-test-plugin  $CXX -std=c++17 -shared -fPIC $VST2 LumaHost/tests/Vst2TestPlugin.cpp -o "$OUT/vst2/vst2test.so"
# the scanner has to survive these two
for kind in CRASH HANG; do
    step build-vst2-$kind  $CXX -std=c++17 -shared -fPIC $VST2 -DBAD_$kind LumaHost/tests/Vst2BadPlugin.cpp -o "$OUT/vst2/bad_$kind.so"
done
step build-vst3-test-plugin  $CXX -std=c++17 -shared -fPIC -ITHAP/vst3 LumaHost/tests/Vst3TestPlugin.cpp -o "$OUT/vst3/Test.vst3/Contents/x86_64-linux/Test.so"

# the JSFX engine, built like Luma does it
step build-ysfx       make -f ysfx.mk ysfx-lib YSFX_GFX=0

# the build without GUI, it needs the JACK and lilv headers
if pkg-config --exists jack lilv-0 2>/dev/null; then
    step build-nogui  $CXX -std=c++17 -Wall -Wextra -pthread -DNOGUI $CLAP $VST3 $VST2 $JSFX $LADSPA \
        -ILuma -ILumaHost -ILumaHost/LV2Host -ILumaHost/BackEnds \
        $(pkg-config --cflags jack lilv-0) Luma/NoGui/main.cpp -o "$OUT/luma-nogui" \
        bin/ysfx-gfx0/libysfx.a \
        $(pkg-config --libs jack lilv-0) -ldl
else
    echo "  skip   build-nogui (no JACK or lilv headers)"
fi

echo "running"
step internal-graph   sh -c "$CXX $FLAGS $HOST LumaHost/tests/InternalGraphTest.cpp -o '$OUT/graph_test' && '$OUT/graph_test'"
step session          sh -c "$CXX $FLAGS -ILuma LumaHost/tests/SessionTest.cpp -o '$OUT/session_test' && '$OUT/session_test'"
step plugin-state     sh -c "$CXX $FLAGS -ILuma LumaHost/tests/PluginStateTest.cpp -o '$OUT/plugin_state_test' && '$OUT/plugin_state_test'"
step param-slots      sh -c "$CXX $FLAGS -ILuma $HOST -ITHAP LumaHost/tests/ParamSlotsTest.cpp -o '$OUT/param_slots_test' && '$OUT/param_slots_test'"
step clap-scanner     sh -c "$CXX -std=c++17 $CLAP LumaHost/tests/ClapScanTest.cpp -o '$OUT/clap_scan' -ldl && '$OUT/clap_scan' '$OUT/clap'"
step vst3-scanner     sh -c "$CXX -std=c++17 $VST3 LumaHost/tests/Vst3ScanTest.cpp -o '$OUT/vst3_scan' -ldl && '$OUT/vst3_scan' '$OUT/vst3'"
step clap-host        sh -c "$CXX $FLAGS $CLAP LumaHost/tests/ClapHostProcessTest.cpp -o '$OUT/clap_host_test' -ldl && '$OUT/clap_host_test' '$OUT/clap/test.clap'"
step vst3-proxy       sh -c "$CXX $FLAGS $VST3 LumaHost/tests/Vst3ProxyTest.cpp -o '$OUT/vst3_proxy_test' && '$OUT/vst3_proxy_test'"
step vst3-host        sh -c "$CXX $FLAGS $VST3 LumaHost/tests/Vst3HostTest.cpp -o '$OUT/vst3_host_test' -ldl && '$OUT/vst3_host_test' '$OUT/vst3/Test.vst3'"
step vst2-host        sh -c "$CXX $FLAGS $VST2 LumaHost/tests/Vst2HostTest.cpp -o '$OUT/vst2_host_test' -ldl && '$OUT/vst2_host_test' '$OUT/vst2'"
step jsfx-host        sh -c "$CXX $FLAGS -DNOGUI $JSFX LumaHost/tests/JsfxHostTest.cpp bin/ysfx-gfx0/libysfx.a -o '$OUT/jsfx_host_test' -ldl && '$OUT/jsfx_host_test' '$OUT/jsfx'"
mkdir -p "$OUT/ladspa"
step ladspa-plugin    sh -c "cc -shared -fPIC -ILumaHost/LadspaHost LumaHost/tests/LadspaTestPlugin.c -o '$OUT/ladspa/ladspa_test.so'"
step ladspa-host      sh -c "$CXX $FLAGS $LADSPA LumaHost/tests/LadspaHostTest.cpp -o '$OUT/ladspa_host_test' -ldl && '$OUT/ladspa_host_test' '$OUT/ladspa'"

echo
echo "$pass passed, $fail failed"
[ "$fail" -eq 0 ]
