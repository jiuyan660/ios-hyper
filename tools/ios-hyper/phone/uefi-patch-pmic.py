#!/usr/bin/env python3
"""Write PmicDxeLa.patched.efi for popsicle from the phone's stock PmicDxeLa.efi.

The stock driver is patched at three sites:
1. the call site: nop the three calls (OnePlus nops them at their 0x41c4);
2. the SDAM "BOOT Error Code" routine: return EFI_SUCCESS (it writes locked SPMI/PMIC registers);
3. the ADC bring-up routine: return success (its SPMI channel is locked too; the ADC only feeds
   battery/temperature readings to the charger and this UEFI does not need it).

Two offset sets are known:
- HyperOS 3 (the firmware the port was built and tested on): 0x4208, 0x1F834, 0x43A0.
- HyperOS 4.0.8.0.XPBCNXM: the same code, moved: 0x42CC, 0x1F980, 0x4464.
Every site's original bytes are checked before anything is written ("prologue": must start a function).
"""
import os
import struct
import sys
from pathlib import Path

D = Path(os.environ["DEVICE"]) / "QcomPkg/Drivers/PmicDxe"
STOCK, OUT, INF = D / "PmicDxeLa.efi", D / "PmicDxeLa.patched.efi", D / "PmicDxeLa.inf"

NOP, MOV_W0_WZR, RET = "1f2003d5", "e0031f2a", "c0035fd6"
PATCH_SETS = [
    [
        # (offset, expected original words, replacement)
        (0x4208, None, NOP + "f303002a" + NOP + "1400132a" + NOP),
        (0x1F834, "fd7bbea9" + "f30b00f9", MOV_W0_WZR + RET),
        (0x43A0, "prologue", MOV_W0_WZR + RET),
    ],
    [
        (0x42CC, None, NOP + "f303002a" + NOP + "1400132a" + NOP),
        (0x1F980, "fd7bbea9" + "f30b00f9", MOV_W0_WZR + RET),
        (0x4464, "prologue", MOV_W0_WZR + RET),
    ],
]


def is_prologue(data, off):
    """off begins a function: the previous instruction is ret/b, this one is 'stp x29, x30, [sp, #-N]!' or 'sub sp, sp, #N'."""
    if off < 4:
        return False
    w = int.from_bytes(data[off:off + 4], "little")
    prev = int.from_bytes(data[off - 4:off], "little")
    stp_fp_lr_pre = (w & 0xFFC07FFF) == 0xA9807BFD
    sub_sp = (w & 0xFF8003FF) == 0xD10003FF
    prev_ret_or_b = prev == 0xD65F03C0 or (prev & 0xFC000000) == 0x14000000
    return (stp_fp_lr_pre or sub_sp) and prev_ret_or_b


def find_enclosing_func(data, off):
    fn = off & ~3
    while fn >= 4:
        if is_prologue(data, fn):
            return fn
        fn -= 4
    return None


def find_string_xrefs(data, needle):
    pos = data.find(needle)
    if pos < 0:
        return []
    page, lo12 = pos & ~0xFFF, pos & 0xFFF
    hits = []
    for off in range(0, len(data) - 8, 4):
        w = struct.unpack_from("<I", data, off)[0]
        if (w & 0x9F000000) == 0x90000000:
            imm = (((w >> 5) & 0x7FFFF) << 2) | ((w >> 29) & 3)
            if imm & (1 << 20):
                imm -= 1 << 21
            if ((off & ~0xFFF) + (imm << 12)) == page:
                rd = w & 0x1F
                for k in range(1, 6):
                    if off + k * 4 >= len(data):
                        break
                    w2 = struct.unpack_from("<I", data, off + k * 4)[0]
                    if (w2 & 0xFFC00000) == 0x91000000 and ((w2 >> 5) & 0x1F) == rd and ((w2 >> 10) & 0xFFF) == lo12:
                        hits.append(off)
    return hits


def find_bl_callers(data, target):
    callers = []
    for off in range(0, len(data) - 4, 4):
        w = struct.unpack_from("<I", data, off)[0]
        if (w & 0xFC000000) == 0x94000000:
            imm26 = w & 0x03FFFFFF
            if imm26 & (1 << 25):
                imm26 -= 1 << 26
            if off + imm26 * 4 == target:
                callers.append(off)
    return callers


def resolve_dynamic_patches(stock):
    s1_hits = []
    for off in range(0, len(stock) - 20, 4):
        if stock[off + 4:off + 8] == bytes.fromhex("f303002a") and stock[off + 12:off + 16] == bytes.fromhex("1400132a"):
            w = [struct.unpack_from("<I", stock, off + i * 4)[0] for i in (0, 2, 4)]
            if all((x & 0xFC000000) == 0x94000000 for x in w):
                s1_hits.append(off)
    if len(s1_hits) != 1:
        return None, f"dynamic Site 1 expected 1 match, got {[hex(x) for x in s1_hits]}"
    site1 = s1_hits[0]

    s2_funcs = sorted({f for x in find_string_xrefs(stock, b"BOOT Error Code") if (f := find_enclosing_func(stock, x)) is not None})
    if len(s2_funcs) != 1:
        return None, f"dynamic Site 2 expected 1 function for 'BOOT Error Code', got {[hex(x) for x in s2_funcs]}"
    site2 = s2_funcs[0]

    adc_funcs = sorted({f for x in find_string_xrefs(stock, b"AdcDeviceInit") if (f := find_enclosing_func(stock, x)) is not None})
    if len(adc_funcs) != 1:
        return None, f"dynamic Site 3 expected 1 AdcDeviceInit function, got {[hex(x) for x in adc_funcs]}"
    adc_callers = sorted({
        f for x in find_bl_callers(stock, adc_funcs[0])
        if (f := find_enclosing_func(stock, x)) is not None and site1 < f < site1 + 0x400
    })
    if len(adc_callers) != 1:
        return None, f"dynamic Site 3 expected 1 init caller of AdcDeviceInit, got {[hex(x) for x in adc_callers]}"
    site3 = adc_callers[0]

    return [
        (site1, None, NOP + "f303002a" + NOP + "1400132a" + NOP),
        (site2, "fd7bbea9" + "f30b00f9", MOV_W0_WZR + RET),
        (site3, "prologue", MOV_W0_WZR + RET),
    ], None


def site_error(data, off, expect, new):
    new_b = bytes.fromhex(new)
    cur = bytes(data[off:off + len(new_b)])
    if expect == "prologue":
        if not is_prologue(data, off):
            return f"0x{off:x}: not a function start ({cur.hex()}); nothing written"
    elif expect is not None and cur != bytes.fromhex(expect):
        return f"0x{off:x}: unexpected original bytes {cur.hex()} (want {expect}); nothing written"
    if expect is None:
        # The call site: words 0, 2 and 4 must be bl, words 1 and 3 the movs/orrs kept as-is.
        w = [int.from_bytes(cur[i:i + 4], "little") for i in range(0, len(new_b), 4)]
        if not all((w[i] & 0xFC000000) == 0x94000000 for i in (0, 2, 4)) or cur[4:8] != new_b[4:8] or cur[12:16] != new_b[12:16]:
            return f"0x{off:x}: not the expected bl/mov/bl/orr/bl sequence ({cur.hex()}); nothing written"
    return None


def main():
    stock = STOCK.read_bytes()
    failures = []
    for patches in PATCH_SETS:
        data = bytearray(stock)
        errs = []
        for off, expect, new in patches:
            err = site_error(data, off, expect, new)
            if err:
                errs.append(err)
                continue
            new_b = bytes.fromhex(new)
            data[off:off + len(new_b)] = new_b
        if not errs:
            for off, expect, new in patches:
                new_b = bytes.fromhex(new)
                print(f"0x{off:x}: {stock[off:off + len(new_b)].hex()} -> {new}")
            OUT.write_bytes(data)
            INF.write_text(INF.read_text().replace("PE32|PmicDxeLa.efi|", "PE32|PmicDxeLa.patched.efi|"))
            print(f"wrote {OUT.name}; {INF.name} -> {OUT.name}")
            return
        failures.append(errs)
    dyn_patches, dyn_err = resolve_dynamic_patches(stock)
    if dyn_patches is not None:
        data = bytearray(stock)
        errs = []
        for off, expect, new in dyn_patches:
            err = site_error(data, off, expect, new)
            if err:
                errs.append(err)
                continue
            new_b = bytes.fromhex(new)
            data[off:off + len(new_b)] = new_b
        if not errs:
            for off, expect, new in dyn_patches:
                new_b = bytes.fromhex(new)
                print(f"0x{off:x}: {stock[off:off + len(new_b)].hex()} -> {new} (dynamic)")
            OUT.write_bytes(data)
            INF.write_text(INF.read_text().replace("PE32|PmicDxeLa.efi|", "PE32|PmicDxeLa.patched.efi|"))
            print(f"wrote {OUT.name}; {INF.name} -> {OUT.name}")
            return
        failures.append(errs)
    elif dyn_err:
        failures.append([dyn_err])
    for errs in failures:
        print("\n".join(errs), file=sys.stderr)
    sys.exit("uefi-patch-pmic.py: no known offset set or dynamic pattern fits this PmicDxeLa.efi; nothing written")


if __name__ == "__main__":
    main()
