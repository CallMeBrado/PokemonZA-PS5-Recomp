"""Find the SDK worker stack hook (an inline site) in the game's sdk.

nn::os::RegisterSystemWorkerHandler starts the SDK's system worker on a dedicated 4 KiB stack. The port moves that
stack off the SDK's globals with an inline callout at the call that passes it. The site is found by its instruction
pattern inside the function (by export name), not by a fixed offset, so it works for any SDK that has it.
"""
from pathlib import Path
import struct
import sys

BASE = 0x7500000000
FUNCTION = "_ZN2nn2os27RegisterSystemWorkerHandlerEPNS0_19MultiWaitHolderTypeEPFvvE"
# add x3, x0, #1, lsl #12 / mov x2, x0 / mov w4, #0x1000 / mov w5, wzr / mov w6, w22 ; then bl (the call)
PATTERN = (0x91400403, 0xaa0003e2, 0x52820004, 0x2a1f03e5, 0x2a1603e6)
SEARCH = 0x400


def main():
    sdk, recompiler, output, header = map(Path, sys.argv[1:])
    source = sdk.read_bytes()
    sys.dont_write_bytecode = True
    sys.path.insert(0, str(recompiler.resolve()))
    from nxrecomp.image import Image
    from nxrecomp.nso import nso_info

    segment = nso_info(source)["segments"][0]
    if not segment["sha_ok"]:
        raise SystemExit("SDK code segment integrity check failed")
    exports = {name: value for name, _, _, section, value, _ in Image.from_nso(source, BASE, "sdk").symbols() if section}
    if FUNCTION not in exports:
        raise SystemExit("The SDK has no nn::os::RegisterSystemWorkerHandler export")
    start = exports[FUNCTION]
    code = segment["data"]
    hits = [offset for offset in range(start, min(start + SEARCH, len(code) - 24), 4)
            if struct.unpack_from("<5I", code, offset) == PATTERN]
    if len(hits) != 1:
        raise SystemExit(f"Expected one worker stack call in RegisterSystemWorkerHandler, found {len(hits)}")
    call = hits[0] + 0x14
    if struct.unpack_from("<I", code, call)[0] >> 26 != 0x25:   # BL
        raise SystemExit("The SDK worker's stack call is not a direct call")
    # Before the pattern: adrp x0, thread / add x0, x0, #lo / nop / adr x1, entry
    adrp, add, _, adr = struct.unpack_from("<4I", code, hits[0] - 0x10)
    if adrp & 0x9f00001f != 0x90000000 or add & 0xffc003ff != 0x91000000 or adr & 0x9f00001f != 0x10000001:
        raise SystemExit("Unexpected instructions before the SDK worker's stack call")
    thread = adrp_target(BASE + hits[0] - 0x10, adrp) + ((add >> 10) & 0xfff)
    entry = BASE + hits[0] - 4 + adr_offset(adr)
    output.write_text(f"inline {BASE + call:x} # Isolate the worker's dedicated 4 KiB stack from SDK globals\n",
                      encoding="ascii")
    header.write_text(f"#define POKOPIA_WORKER_SITE UINT64_C({BASE + call:#x})\n"
                      f"#define POKOPIA_WORKER_THREAD UINT64_C({thread:#x})\n"
                      f"#define POKOPIA_WORKER_ENTRY UINT64_C({entry:#x})\n", encoding="ascii")


def adrp_target(pc, word):
    immediate = ((word >> 29) & 3) | (((word >> 5) & 0x7ffff) << 2)
    if immediate & 0x100000:
        immediate -= 0x200000
    return (pc & ~0xfff) + (immediate << 12)


def adr_offset(word):
    immediate = ((word >> 29) & 3) | (((word >> 5) & 0x7ffff) << 2)
    return immediate - 0x200000 if immediate & 0x100000 else immediate


if __name__ == "__main__":
    main()
