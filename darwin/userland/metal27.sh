#!/bin/bash
# darwin/userland/metal27.sh: the iOS 27 CoreAnimation Metal plug-in (HakiosMetal, components/metal/plugin) for the
# phone (SM8850 / Adreno 840):
#   - dispatches to NativeMetal V2 (/hakios/lib/libNativeAdrenoMetalV2.dylib, boot-arg metal_nm=1)
#   - optionally links Metal on Vulkan (LEGACY_M2V=1, default 0: pure NativeMetal V2 thin shell)
#   - strips the unused Adreno A6xx core & Mesa 25 compiler archives by default (HAKIOS_METAL_NO_A6XX=1; set 0 to restore)
#   -> $OBJ/HakiosMetal (root26-darwin.sh: /hakios/lib/HakiosMetal.bundle; the system image's
#      /System/Library/Extensions/HakiosMetal.bundle)
set -euo pipefail
export DARWIN_LD=/nonexistent-use-lld
# shellcheck source=../../external/lib.sh
source "$(dirname "${BASH_SOURCE[0]}")/../../external/lib.sh"
ext_need llvm sdk ldid
M=$IOS_REPO/components/metal/plugin
V=$EXT/m2v/out
export IOS_ARCH=arm64
NO_A6XX=${HAKIOS_METAL_NO_A6XX:-1}
WITH_M2V=${LEGACY_M2V:-0}

EXTRA_CFLAGS=()
EXTRA_OBJS=()
EXTRA_LDFLAGS=()

if [ "$NO_A6XX" = "1" ]; then
	EXTRA_CFLAGS+=(-DHAKIOS_METAL_NO_A6XX=1)
else
	ext_need bison flex
	ext_venv "$EXT/mesa-venv"
	"$M/tools/mk-mesa.sh" > "$OBJ/mk-mesa.log" 2>&1 || { tail -20 "$OBJ/mk-mesa.log" >&2; ext_die "Mesa's compiler did not build ($OBJ/mk-mesa.log)"; }
	# the core is always built again: its compiled-stage cache key (Makefile: IOS_CACHE_BUILD) is a hash of the Mesa archives,
	# passed as a define, and make does not rebuild compiler.o when only those archives changed
	rm -rf "$M/out/ios"
	make -s -C "$M" ios MESA=1 IOS_ARCH=$IOS_ARCH XNUDEPS="$XNUDEPS" -j"$(nproc)"
	MESA_LIBS=$(make -s -C "$M" -f /dev/stdin IOS_ARCH=$IOS_ARCH XNUDEPS="$XNUDEPS" print <<'MK'
include tools/compiler.mk
print:
	@echo $(HAKIOS_METAL_IOS_MESA_LIBS)
MK
	)
	EXTRA_OBJS+=("$M/plugin/ca_paths.c" "$M/plugin/mtlb_llvm35_upgrade.c" "$M/out/ios/libhakios-metal.a")
	# shellcheck disable=SC2206
	EXTRA_LDFLAGS+=($MESA_LIBS)
fi

if [ "$WITH_M2V" = "1" ]; then
	[ -f "$V/frontend.o" ] && [ -f "$V/libadreno_metal_bridge.a" ] || ext_die "no metal2vulkan objects in $V: external/metal2vulkan/build.sh first"
	EXTRA_OBJS+=("$V/frontend.o" "$V/libadreno_metal_bridge.a")
else
	for f in open first_problem status formats telemetry variant_hook; do
		EXTRA_LDFLAGS+=(-Wl,-U,_native_bridge_metal_"$f")
	done
fi

# shellcheck disable=SC2086
$DYN -bundle -framework Foundation -framework IOKit -framework IOSurface -framework Metal -framework CoreFoundation -lobjc \
	-I"$M/include" -I"$M/plugin" "${EXTRA_CFLAGS[@]}" -o "$OBJ/HakiosMetal" "$M/plugin/HakiosMetalCA.m" \
	"${EXTRA_OBJS[@]}" "${EXTRA_LDFLAGS[@]}" -lc++ -Wl,-dead_strip
cp "$OBJ/HakiosMetal" "$OBJ/HakiosMetal.unstripped"
"$LLVM/llvm-strip" -x "$OBJ/HakiosMetal"
pac_strip "$OBJ/HakiosMetal"
"$LDID" -S "$OBJ/HakiosMetal"
echo "  HakiosMetal (no_a6xx=$NO_A6XX, m2v=$WITH_M2V): $(file -b "$OBJ/HakiosMetal" | cut -c1-60), $(stat -c %s "$OBJ/HakiosMetal") bytes"
