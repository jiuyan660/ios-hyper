#!/bin/bash
# external/nativemetal/build.sh: UniXNU/NativeMetal (iceland/a840-main) direct AIR->NIR->IR3->PM4
# GPU driver for Adreno 840 (boot-arg metal_nm=1; zero Vulkan/Turnip).
#   -> $OBJ/libNativeAdrenoMetalV2.dylib (copied into /hakios/lib/ by root26-darwin.sh and loaded
#      on demand by HakiosMetal.bundle when metal_nm=1 / metal_nm_procs=...).
# Needs first: external/turnip/build.sh (provides Mesa 85fda3b NIR/IR3 static archives under $EXT/turnip/build/tu).
set -euo pipefail
export DARWIN_LD=/nonexistent-use-lld
# shellcheck source=../lib.sh
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"
ext_need llvm sdk ldid cargo

MESA_SRC=$EXT/turnip/mesa
MESA_BLD=$EXT/turnip/build/tu
[ -f "$MESA_BLD/src/freedreno/ir3/libfreedreno_ir3.a" ] ||
	ext_die "no Mesa IR3 archives in $MESA_BLD: external/turnip/build.sh first"

RECIPE_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
NM_URL=https://github.com/zhangxucheng018/NativeMetal.git
NM_COMMIT=5620c19
NM_ROOT=$EXT/nativemetal
NM_SRC=$NM_ROOT/NativeMetal
NM_BLD=$NM_ROOT/build
PATCH=$RECIPE_DIR/nativemetal-a840-ios27.patch

mkdir -p "$NM_ROOT" "$NM_BLD/pm4" "$NM_BLD/air" "$NM_BLD/objc" "$NM_BLD/ios_shim/IOSurface" "$NM_BLD/ios_shim/mach"

if [ ! -d "$NM_SRC/.git" ]; then
	if [ -d "$EXT/nativemetal-m1/NativeMetal/.git" ]; then
		git clone --no-hardlinks "$EXT/nativemetal-m1/NativeMetal" "$NM_SRC"
		(cd "$NM_SRC" && git checkout -f "$NM_COMMIT" && git clean -fdx)
	else
		git clone --depth 1 --branch iceland/a840-main "$NM_URL" "$NM_SRC"
	fi
fi

# Apply our iOS 27 HakiosGPU patch idempotently whenever the patch changes
PATCH_STAMP=$NM_BLD/.patch.sha256
CUR_HASH=$(sha256sum "$PATCH" | awk '{print $1}')
if [ ! -f "$PATCH_STAMP" ] || [ "$(cat "$PATCH_STAMP")" != "$CUR_HASH" ]; then
	(
		cd "$NM_SRC"
		git reset --hard "$NM_COMMIT"
		git clean -fdx
		git apply "$PATCH"
	)
	echo "$CUR_HASH" > "$PATCH_STAMP"
fi

# Generate iPhoneOS 16.5 SDK compile-time shims for iOS 17/18/27 Metal APIs
SHIM=$NM_BLD/ios_shim
cat > "$SHIM/IOSurface/IOSurface.h" <<'EOF'
#pragma once
#include <IOSurface/IOSurfaceRef.h>
EOF

cat > "$SHIM/mach/mach_vm.h" <<'EOF'
#pragma once
#include <mach/mach.h>
#include <mach/vm_region.h>
#include <mach/vm_map.h>
#ifdef __cplusplus
extern "C" {
#endif
kern_return_t mach_vm_region_recurse(
    vm_map_read_t target_task,
    mach_vm_address_t *address,
    mach_vm_size_t *size,
    natural_t *nesting_depth,
    vm_region_recurse_info_t info,
    mach_msg_type_number_t *infoCnt);
kern_return_t mach_vm_allocate(vm_map_t target, mach_vm_address_t *address, mach_vm_size_t size, int flags);
kern_return_t mach_vm_deallocate(vm_map_t target, mach_vm_address_t address, mach_vm_size_t size);
kern_return_t mach_vm_remap(
    vm_map_t target_task, mach_vm_address_t *target_address, mach_vm_size_t size,
    mach_vm_offset_t mask, int flags, vm_map_t src_task, mach_vm_address_t src_address,
    boolean_t copy, vm_prot_t *cur_protection, vm_prot_t *max_protection, vm_inherit_t inheritance);
#ifdef __cplusplus
}
#endif
EOF

cat > "$SHIM/ios16-compat-nm.h" <<'EOF'
#pragma once
#include <Availability.h>
#include <os/availability.h>
/* Allow compiling macOS-targeted Metal/IOKit declarations cleanly against iPhoneOS 16.5 SDK */
#undef API_UNAVAILABLE
#define API_UNAVAILABLE(...)
#undef __IOS_PROHIBITED
#define __IOS_PROHIBITED
#undef __IOS_UNAVAILABLE
#define __IOS_UNAVAILABLE

#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
static inline kern_return_t nm_ios_IORegistryEntrySetCFProperties(io_registry_entry_t entry, CFTypeRef properties) {
    typedef kern_return_t (*fn_t)(io_registry_entry_t, CFTypeRef);
    static fn_t fn = (fn_t)dlsym(RTLD_DEFAULT, "IORegistryEntrySetCFProperties");
    return fn ? fn(entry, properties) : kIOReturnUnsupported;
}
#define IORegistryEntrySetCFProperties nm_ios_IORegistryEntrySetCFProperties

#ifdef __OBJC__
#import <Metal/Metal.h>
#if !defined(__IPHONE_17_0) || __IPHONE_OS_VERSION_MAX_ALLOWED < 170000
typedef MTLArgumentAccess MTLBindingAccess;
#define MTLLanguageVersion3_1 ((MTLLanguageVersion)((3 << 16) + 1))
#endif
#ifndef __IPHONE_18_0
#define MTLLanguageVersion3_2 ((MTLLanguageVersion)((3 << 16) + 2))
#define MTLMathModeSafe ((NSInteger)0)
#define MTLMathModeRelaxed ((NSInteger)1)
#define MTLMathModeFast ((NSInteger)2)
#define MTLMathFloatingPointFunctionsFast ((NSInteger)0)
#define MTLMathFloatingPointFunctionsPrecise ((NSInteger)1)
#define MTLTextureUsageShaderAtomic ((MTLTextureUsage)0x0020)
#define MTLDataTypeBFloat  ((MTLDataType)121)
#define MTLDataTypeBFloat2 ((MTLDataType)122)
#define MTLDataTypeBFloat3 ((MTLDataType)123)
#define MTLDataTypeBFloat4 ((MTLDataType)124)
#define MTLAttributeStrideStatic ((NSUInteger)~0UL)
typedef NS_ENUM(NSInteger, MTLShaderValidation) {
    MTLShaderValidationDefault = 0,
    MTLShaderValidationEnabled = 1,
    MTLShaderValidationDisabled = 2,
};
typedef NS_ENUM(NSInteger, MTLTextureSparseTier) {
    MTLTextureSparseTierNone = 0,
    MTLTextureSparseTier1 = 1,
    MTLTextureSparseTier2 = 2,
};
typedef NS_ENUM(NSInteger, MTLBufferSparseTier) {
    MTLBufferSparseTierNone = 0,
    MTLBufferSparseTier1 = 1,
};
@protocol MTLAllocation <NSObject>
@property (readonly) NSUInteger allocatedSize;
@end
@protocol MTLResidencySet <NSObject>
@property (readonly) id<MTLDevice> device;
@property (nullable, readonly) NSString *label;
@property (readonly) uint64_t allocatedSize;
@property (readonly) NSUInteger allocationCount;
- (void)requestResidency;
- (void)endResidency;
- (void)addAllocation:(id<MTLAllocation>)allocation;
- (void)addAllocations:(const id<MTLAllocation> _Nonnull * _Nonnull)allocations count:(NSUInteger)count;
- (void)removeAllocation:(id<MTLAllocation>)allocation;
- (void)removeAllocations:(const id<MTLAllocation> _Nonnull * _Nonnull)allocations count:(NSUInteger)count;
- (void)removeAllAllocations;
- (BOOL)containsAllocation:(id<MTLAllocation>)allocation;
- (void)commit;
@end
@interface MTLResidencySetDescriptor : NSObject <NSCopying>
@property (nullable, copy, nonatomic) NSString *label;
@property (nonatomic) NSUInteger initialCapacity;
@end
@interface MTLFunctionReflection : NSObject
@property (readonly) NSArray<id<MTLBinding>> *bindings;
@end
@interface NSObject (NMV2ResidencyCompat)
- (void)useResidencySet:(id<MTLResidencySet>)residencySet;
- (void)useResidencySets:(const id<MTLResidencySet> _Nonnull * _Nonnull)residencySets count:(NSUInteger)count;
@end
#endif
#endif
EOF

COMMON_CXX=(-target arm64-apple-ios16.0 -isysroot "$SDK" -O2 -DNDEBUG -std=c++20 -D_LIBCPP_DISABLE_AVAILABILITY)

# 1. pm4-a740 (Adreno 7xx/840 PM4 emitter)
PM4_INC=(
	-I"$NM_SRC/schema/include"
	-I"$NM_SRC/cpp/pm4-a740/include"
	-I"$NM_SRC/cpp/pm4-a740/third_party/mesa-registers"
	-I"$NM_SRC/cpp/pm4-a740/third_party/mesa-registers/generated"
)
PM4_OBJS=()
for src in "$NM_SRC"/cpp/pm4-a740/src/*.cpp; do
	obj="$NM_BLD/pm4/$(basename "$src" .cpp).o"
	PM4_OBJS+=("$obj")
	if [ ! -f "$obj" ] || [ "$src" -nt "$obj" ] || [ "$PATCH_STAMP" -nt "$obj" ] || [ "$RECIPE_DIR/build.sh" -nt "$obj" ]; then
		"$LLVM/clang++" "${COMMON_CXX[@]}" "${PM4_INC[@]}" -c "$src" -o "$obj"
	fi
done
"$LLVM/llvm-ar" rcs "$NM_BLD/libpm4_a740.a" "${PM4_OBJS[@]}"

# 2. air-to-nir (AIR 2.9 -> NIR -> Mesa IR3 compiler)
AIR_INC=(
	-DNM_AIR_HAS_MESA=1
	-I"$NM_SRC/schema/include"
	-I"$NM_SRC/cpp/air-to-nir/include"
	-I"$MESA_SRC/include"
	-I"$MESA_SRC/src"
	-I"$MESA_SRC/src/compiler"
	-I"$MESA_SRC/src/compiler/nir"
	-I"$MESA_SRC/src/freedreno"
	-I"$MESA_SRC/src/freedreno/ir3"
	-I"$MESA_SRC/src/freedreno/common"
	-I"$MESA_SRC/src/freedreno/isa"
	-I"$MESA_SRC/src/util"
	-I"$MESA_BLD/src"
	-I"$MESA_BLD/src/compiler"
	-I"$MESA_BLD/src/compiler/nir"
	-I"$MESA_BLD/src/freedreno/ir3"
	-I"$MESA_BLD/src/freedreno/isa"
	-I"$MESA_BLD/src/freedreno/common"
	-I"$MESA_BLD/src/util"
)
AIR_OBJS=()
for src in "$NM_SRC"/cpp/air-to-nir/src/*.cpp; do
	obj="$NM_BLD/air/$(basename "$src" .cpp).o"
	AIR_OBJS+=("$obj")
	if [ ! -f "$obj" ] || [ "$src" -nt "$obj" ] || [ "$PATCH_STAMP" -nt "$obj" ] || [ "$RECIPE_DIR/build.sh" -nt "$obj" ]; then
		"$LLVM/clang++" "${COMMON_CXX[@]}" "${AIR_INC[@]}" -c "$src" -o "$obj"
	fi
done
"$LLVM/llvm-ar" rcs "$NM_BLD/libair_to_nir.a" "${AIR_OBJS[@]}"

# 3. Rust core + HakiosGPU IOKit transport
(
	cd "$NM_SRC"
	CARGO_TARGET_DIR="$NM_BLD/target" \
	IPHONEOS_DEPLOYMENT_TARGET=16.0 \
	SDKROOT="$SDK" \
	cargo build --release --offline --target aarch64-apple-ios -p native-metal-v2-ffi
)

# 4. Objective-C++ NativeAdrenoMetalV2 frontend
OBJC_SRC="$NM_SRC/objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm"
OBJC_OBJ="$NM_BLD/objc/NativeAdrenoMetalV2.o"
if [ ! -f "$OBJC_OBJ" ] || [ "$OBJC_SRC" -nt "$OBJC_OBJ" ] || [ "$PATCH_STAMP" -nt "$OBJC_OBJ" ]; then
	"$LLVM/clang++" "${COMMON_CXX[@]}" -fobjc-arc -x objective-c++ \
		-I"$SHIM" \
		-I"$NM_SRC/schema/include" \
		-I"$NM_SRC/objc/NativeAdrenoMetalV2" \
		-I"$NM_SRC/cpp/pm4-a740/include" \
		-I"$NM_SRC/cpp/air-to-nir/include" \
		-include "$SHIM/ios16-compat-nm.h" \
		-c "$OBJC_SRC" -o "$OBJC_OBJ"
fi

# 5. Link standalone arm64e (pac_strip) dylib into $OBJ
OUT_DYLIB="$OBJ/libNativeAdrenoMetalV2.dylib"
"$LLVM/clang++" -target arm64-apple-ios16.0 -isysroot "$SDK" -fuse-ld=lld -dynamiclib \
	-install_name /hakios/lib/libNativeAdrenoMetalV2.dylib \
	-F"$SDK/System/Library/PrivateFrameworks" \
	-Wl,-dead_strip \
	-Wl,-exported_symbol,_nm_v2_create_device_for_hakios \
	-Wl,-U,_OBJC_CLASS_\$_MTLFunctionReflection \
	-Wl,-U,_OBJC_METACLASS_\$_MTLFunctionReflection \
	-framework Foundation -framework Metal -framework IOGPU -framework QuartzCore \
	-framework IOKit -framework IOSurface -framework CoreFoundation -framework CoreGraphics \
	-lobjc -lc++ -lz \
	-o "$OUT_DYLIB" \
	"$OBJC_OBJ" \
	"$NM_BLD/target/aarch64-apple-ios/release/libnative_metal_v2_ffi.a" \
	"$NM_BLD/libpm4_a740.a" \
	"$NM_BLD/libair_to_nir.a" \
	"$MESA_BLD/src/freedreno/ir3/libfreedreno_ir3.a" \
	"$MESA_BLD/src/freedreno/isa/libir3encode.a" \
	"$MESA_BLD/src/freedreno/isa/libir3decode.a" \
	"$MESA_BLD/src/compiler/isaspec/libisaspec.a" \
	"$MESA_BLD/src/freedreno/common/libfreedreno_common.a" \
	"$MESA_BLD/src/compiler/nir/libnir.a" \
	"$MESA_BLD/src/compiler/libcompiler.a" \
	"$MESA_BLD/src/util/libmesa_util.a" \
	"$MESA_BLD/src/util/libmesa_util_simd.a" \
	"$MESA_BLD/src/util/blake3/libblake3.a" \
	"$MESA_BLD/src/c11/impl/libmesa_util_c11.a"

"$LLVM/llvm-strip" -x "$OUT_DYLIB"
pac_strip "$OUT_DYLIB"
"$LDID" -S "$OUT_DYLIB"
echo "  libNativeAdrenoMetalV2.dylib: $(file -b "$OUT_DYLIB" | cut -c1-60), $(stat -c %s "$OUT_DYLIB") bytes"
