#!/bin/bash
# external/redwood/build.sh: the nx789j userland pieces the Apple ID / iCloud port and its anisette use, built on
# Linux for ios/arm64e, into $OBJ (darwin/userland/root26-darwin.sh picks each up when it is present):
#   $OBJ/libhakios-icloud.dylib  the real Apple ID / iCloud / GSA / CloudKit / APNs hooks (nx789j
#                                userland/inject_store26.m); inject.conf loads it into akd accountsd cloudd bird ...
#   $OBJ/redwood_fpdec           a FairPlay helper (nx789j userland/redwood_fpdec.c)
#   $OBJ/redwood_anisetted       the device anisette server on 127.0.0.1:6969 that sapd reads (nx789j
#                                userland/redwood_anisetted.mm), with apple-auth and Mbed-TLS
#
# Sources (fetched): https://github.com/GIT-LINCC/nx789j-hakios-ios26 at 64426ec (its userland/, with nx789j-ios27.patch); apple-auth v0.1.6
# e8d4002 (MIT) with nx789j's own patches/apple-auth-store-v1-md.patch (adds the uint64 store_dsid
# ProvisioningSession constructor redwood_anisetted uses); Mbed-TLS v3.6.2 (Apache-2.0 OR GPL-2.0-or-later), its
# release tarball, which carries the generated sources a git checkout does not. Nothing of these projects is kept
# here. redwood_fpdec needs, on the phone, a FairPlay credential the owner makes once (see the guide); redwood_anisetted
# is what darwin/userland/root26-darwin.sh points sapd's anisette_url.txt at.
set -euo pipefail
# shellcheck source=../lib.sh
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"
ext_need sdk ldid git curl
[ -x "$DARWIN_LD" ] || ext_die "no ld64 at $DARWIN_LD (theos' toolchain, or DARWIN_LD=FILE)"
W=$EXT/redwood
mkdir -p "$W" "$OBJ"
AR=$LLVM/llvm-ar

NX_REV=64426ec1a394995c97f447dc77f98b1e6725e902        # nx789j-hakios-ios26 (Phase C zero-VM APNs + NAC + fp_enroll)
AA_REV=e8d4002c6eb51944d5aa05b0f45d035205939e0b        # apple-auth v0.1.6
MB_VER=3.6.2
MB_SHA=8b54fb9bcf4d5a7078028e0520acddefb7900b3e66fec7f7175bb5b7d85ccdca

# --- sources ---------------------------------------------------------------
NX=$W/nx789j
RW_PATCH_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ext_git https://github.com/GIT-LINCC/nx789j-hakios-ios26.git "$NX_REV" "$NX" \
	"$RW_PATCH_DIR/nx789j-ios27.patch"
US=$NX/userland
AA=$W/apple-auth
ext_git https://github.com/apple-auth/apple-auth.git "$AA_REV" "$AA" "$NX/patches/apple-auth-store-v1-md.patch"
MB_TB=$W/mbedtls-$MB_VER.tar.bz2
ext_file "https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-$MB_VER/mbedtls-$MB_VER.tar.bz2" "$MB_SHA" "$MB_TB"
MB=$W/mbedtls
if [ ! -f "$MB/.unpacked" ]; then rm -rf "$MB"; mkdir -p "$MB"; tar -xjf "$MB_TB" -C "$MB" --strip-components=1; : > "$MB/.unpacked"; fi

# The arm64e compile darwin/userland/inj26.sh uses for the other libhakios dylibs (env.sh's $DYN): -arch arm64e brings
# the pointer-authentication ABI, -isysroot the theos iPhoneOS 16.5 SDK, the link through theos' ld64.
CC="xnu-clang -arch arm64e -isysroot $SDK -mios-version-min=16.0 --ld-path=$DARWIN_LD -O1"
CXX="xnu-clang++ -arch arm64e -isysroot $SDK -mios-version-min=16.0 --ld-path=$DARWIN_LD -O1 -std=c++20"

# --- 1. libhakios-icloud.dylib (inject_store26.m) --------------------------
# Hooks by Objective-C class/selector name only (no addresses), so the 16.5 SDK builds the same library iOS 27 loads.
$CC -fobjc-arc -fblocks -dynamiclib -install_name /hakios/lib/libhakios-icloud.dylib \
	-framework Foundation -framework CoreFoundation -framework Security -lobjc \
	-o "$OBJ/libhakios-icloud.dylib" "$US/inject_store26.m"
pac_strip "$OBJ/libhakios-icloud.dylib"
"$LDID" -S "$OBJ/libhakios-icloud.dylib"
echo "  libhakios-icloud.dylib: $(stat -c %s "$OBJ/libhakios-icloud.dylib") bytes"

# --- 2. redwood_fpdec (redwood_fpdec.c) ------------------------------------
$CC -I"$US" -o "$OBJ/redwood_fpdec" "$US/redwood_fpdec.c"
"$LDID" -Cadhoc -S "$OBJ/redwood_fpdec"
echo "  redwood_fpdec: $(stat -c %s "$OBJ/redwood_fpdec") bytes"

# --- 3. redwood_anisetted (redwood_anisetted.mm + apple-auth + Mbed-TLS) ----
# Mbed-TLS: the release tarball's library/*.c, one static archive (crypto + x509 + tls; redwood needs crypto/x509).
MBOBJ=$W/mbedtls-obj; rm -rf "$MBOBJ"; mkdir -p "$MBOBJ"
for c in "$MB"/library/*.c; do
	$CC -I"$MB/include" -I"$MB/library" -c "$c" -o "$MBOBJ/$(basename "$c" .c).o"
done
"$AR" rcs "$W/libmbed_arm64e.a" "$MBOBJ"/*.o

# apple-auth: the export header CMake's generate_export_header would make (static build -> the macros are empty),
# then the core library's own source list (its CMakeLists' apple_auth target) plus src/store/core.cpp, which holds
# generate_kbsync and is header-only but for crypto:: (already in the core); CMake compiles it only with TestFlight on.
cat > "$AA/include/apple_auth/export.h" <<'EOF'
#ifndef APPLE_AUTH_EXPORT_H
#define APPLE_AUTH_EXPORT_H
#ifdef APPLE_AUTH_STATIC_DEFINE
#  define APPLE_AUTH_EXPORT
#  define APPLE_AUTH_NO_EXPORT
#else
#  define APPLE_AUTH_EXPORT __attribute__((visibility("default")))
#  define APPLE_AUTH_NO_EXPORT __attribute__((visibility("hidden")))
#endif
#ifndef APPLE_AUTH_DEPRECATED
#  define APPLE_AUTH_DEPRECATED __attribute__((__deprecated__))
#endif
#ifndef APPLE_AUTH_DEPRECATED_EXPORT
#  define APPLE_AUTH_DEPRECATED_EXPORT APPLE_AUTH_EXPORT APPLE_AUTH_DEPRECATED
#endif
#ifndef APPLE_AUTH_DEPRECATED_NO_EXPORT
#  define APPLE_AUTH_DEPRECATED_NO_EXPORT APPLE_AUTH_NO_EXPORT APPLE_AUTH_DEPRECATED
#endif
#endif
EOF
AA_SRCS="adi/core adi/key_derivation adi/file_key/mutation adi/state adi/otp adi/mac adi/android adi/ios adi/parameters adi/provisioning adi/provisioning/mixer adi/provisioning/seed api/c_api crypto/crypto crypto/session_crypto crypto/srp sap/session sap/certificate store/core"
AAOBJ=$W/apple-auth-obj; rm -rf "$AAOBJ"; mkdir -p "$AAOBJ"
for s in $AA_SRCS; do
	$CXX -fvisibility=hidden -fvisibility-inlines-hidden -DAPPLE_AUTH_STATIC_DEFINE \
		-I"$AA/include" -I"$AA/src" -I"$MB/include" \
		-c "$AA/src/$s.cpp" -o "$AAOBJ/$(echo "$s" | tr '/' '_').o"
done
"$AR" rcs "$W/libapple_auth_arm64e.a" "$AAOBJ"/*.o

sed 's|"/redwood/bin/redwood_fpdec"|"/hakios/bin/redwood_fpdec"|g' "$US/redwood_anisetted.mm" > "$W/redwood_anisetted_ioshyper.mm"
$CXX -fobjc-arc -I"$US" -I"$AA/include" -I"$MB/include" \
	"$W/redwood_anisetted_ioshyper.mm" "$US/redwood_fp_enroll.cpp" \
	"$W/libapple_auth_arm64e.a" "$W/libmbed_arm64e.a" \
	-framework Foundation -framework Security -lobjc \
	-o "$OBJ/redwood_anisetted"
"$LDID" -Cadhoc -S "$OBJ/redwood_anisetted"
echo "  redwood_anisetted: $(stat -c %s "$OBJ/redwood_anisetted") bytes"

# --- 4. redwood_nacd (redwood_nacd.mm, plain arm64 non-PAC, optional when static deps exist) ---
NAC_DEPS="$W/nac-deps"
NAC_LIB_UC=""
NAC_LIB_IOS=""
for d in "$NAC_DEPS/lib" "$NAC_DEPS"; do
	[ -f "$d/libunicorn_arm64.a" ] && [ -f "$d/libipa_nac_ios.a" ] && {
		NAC_LIB_UC="$d/libunicorn_arm64.a"
		NAC_LIB_IOS="$d/libipa_nac_ios.a"
		break
	}
done
NAC_INC_UC=""
for d in "$NAC_DEPS/include" "$NAC_DEPS/unicorn-src/include"; do
	[ -d "$d/unicorn" ] && { NAC_INC_UC="$d"; break; }
done
NAC_INC_CPP=""
for d in "$NAC_DEPS/stage/iOSStore/app/src/main/cpp" "$NAC_DEPS/iOSStore/app/src/main/cpp" "$NAC_DEPS/iOSStore/src"; do
	[ -f "$d/assets/apfs.h" ] && { NAC_INC_CPP="$d"; break; }
done
if [ -n "$NAC_LIB_UC" ] && [ -n "$NAC_LIB_IOS" ] && [ -n "$NAC_INC_UC" ] && [ -n "$NAC_INC_CPP" ]; then
	"$LLVM/clang++" -target arm64-apple-ios16.5 -isysroot "$SDK" -O2 -std=c++20 \
		-fobjc-arc --ld-path="$DARWIN_LD" -D_LIBCPP_DISABLE_AVAILABILITY \
		-I"$US" -I"$NAC_INC_CPP" -isystem "$NAC_INC_UC" -I"$MB/include" \
		"$US/redwood_nacd.mm" \
		"$NAC_LIB_IOS" "$NAC_LIB_UC" \
		-framework Foundation -framework Security -lobjc -lz -lpthread \
		-o "$OBJ/redwood_nacd"
	"$LDID" -Cadhoc -S "$OBJ/redwood_nacd"
	echo "  redwood_nacd: $(stat -c %s "$OBJ/redwood_nacd") bytes"
fi

# --- 5. libhakios-assistantd.dylib (Siri), now that its archives are there ---
bash "$(dirname "${BASH_SOURCE[0]}")/../../darwin/userland/siri.sh"
pac_strip "$OBJ/libhakios-assistantd.dylib"
"$LDID" -S "$OBJ/libhakios-assistantd.dylib"
