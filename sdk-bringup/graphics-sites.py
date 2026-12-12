"""Resolve the SDK's graphics and thread entry points by export name, for the port's hooks.

Writes entry-hook sites (appended to the sites file) and a header of addresses (gfx-bridge/sdk-graphics.inc) that
the game module passes to the runtime (ps5/game-api). Works across SDK versions: every function is found by its
export name; functions an SDK lacks are left out (their address is 0), and the two pieces of graphics state are
found from the code that reads them:
  POKOPIA_NV_DRIVER_SLOT  the driver pointer nvnBootstrapLoader loads (adrp xN / ldr x0, [xN, #lo])
  POKOPIA_GS_FLAG         nn::gs::sdk's "graphics initialized" word, when the SDK has that check (else 0)
"""
from pathlib import Path
import struct
import sys

BASE = 0x7500000000
INIT = (
    ("POKOPIA_NV_INITIALIZE", "_ZN2nv18InitializeGraphicsEPvm"),
    ("POKOPIA_NV_INITIALIZE_DEFAULT", "_ZN2nv18InitializeGraphicsEv"),
    ("POKOPIA_NV_INITIALIZE_DEVTOOLS", "_ZN2nv26InitializeGraphicsDevtoolsEPvm"),
)
NVN = (
    ("POKOPIA_NVN_BOOTSTRAP", "nvnBootstrapLoader"),
    ("POKOPIA_NVN_BOOTSTRAP_INTERNAL", "nvnBootstrapLoaderInternal"),
)
# The display calls vi_adapter.c handles, in its order (gfx-bridge/vi_adapter.h, ViAdapterCall).
VI = (
    ("POKOPIA_VI_INITIALIZE", "_ZN2nn2vi10InitializeEv"),
    ("POKOPIA_VI_FINALIZE", "_ZN2nn2vi8FinalizeEv"),
    ("POKOPIA_VI_OPEN_DEFAULT_DISPLAY", "_ZN2nn2vi18OpenDefaultDisplayEPPNS0_7DisplayE"),
    ("POKOPIA_VI_CLOSE_DISPLAY", "_ZN2nn2vi12CloseDisplayEPNS0_7DisplayE"),
    ("POKOPIA_VI_CREATE_LAYER", "_ZN2nn2vi11CreateLayerEPPNS0_5LayerEPNS0_7DisplayE"),
    ("POKOPIA_VI_DESTROY_LAYER", "_ZN2nn2vi12DestroyLayerEPNS0_5LayerE"),
    ("POKOPIA_VI_GET_NATIVE_WINDOW", "_ZN2nn2vi15GetNativeWindowEPPvPNS0_5LayerE"),
    ("POKOPIA_VI_SET_DISPLAY_VRR", "_ZN2nn2vi23SetDisplayVrrCapabilityEPNS0_7DisplayEb"),
    ("POKOPIA_VI_SET_EXTENDED_LUMINANCE",
     "_ZN2nn2vi52SetLayerNextHdrExtendedContentLuminanceRangeMetadataEPNS0_5LayerEtt"),
    ("POKOPIA_VI_SET_STANDARD_LUMINANCE",
     "_ZN2nn2vi52SetLayerNextHdrStandardContentLuminanceRangeMetadataEPNS0_5LayerEtt"),
    ("POKOPIA_STREAMPLAY_CREATE_INDIVIDUAL_DISPLAYS", "_ZN2nn10streamplay24CreateIndividualDisplaysEv"),
    ("POKOPIA_STREAMPLAY_GET_NATIVE_WINDOW", "_ZN2nn10streamplay22GetNativeWindowHandleEv"),
)
STACK = (
    ("POKOPIA_THREAD_CREATE", "_ZN2nn2os6detail13ThreadManager12CreateThreadEPNS0_10ThreadTypeEPFvPvES5_S5_mii"),
    ("POKOPIA_THREAD_DESTROY", "_ZN2nn2os6detail13ThreadManager13DestroyThreadEPNS0_10ThreadTypeE"),
)
REQUIRED = {"POKOPIA_NV_INITIALIZE", "POKOPIA_NVN_BOOTSTRAP", "POKOPIA_THREAD_CREATE", "POKOPIA_THREAD_DESTROY",
            "POKOPIA_VI_INITIALIZE", "POKOPIA_VI_OPEN_DEFAULT_DISPLAY", "POKOPIA_VI_CREATE_LAYER",
            "POKOPIA_VI_GET_NATIVE_WINDOW"}


def adrp_target(pc, word):
    immediate = ((word >> 29) & 3) | (((word >> 5) & 0x7ffff) << 2)
    if immediate & 0x100000:
        immediate -= 0x200000
    return (pc & ~0xfff) + (immediate << 12)


def driver_slot(code, offset):
    """nvnBootstrapLoader's first `adrp xN` followed (within 8 words) by `ldr x0, [xN, #imm]`."""
    words = struct.unpack_from("<16I", code, offset)
    for i, word in enumerate(words):
        if word & 0x9f000000 != 0x90000000:
            continue
        reg = word & 0x1f
        for j in range(i + 1, min(i + 8, len(words))):
            load = words[j]
            if load & 0xffc003ff == 0xf9400000 | (reg << 5):      # ldr x0, [xN, #imm*8]
                return adrp_target(BASE + offset + i * 4, word) + (((load >> 10) & 0xfff) << 3)
    return 0


def gs_flag(code, offset):
    """nn::gs::sdk::CheckGraphicsSystemInitialized: adrp x8 / add x8 / ldapr w8, [x8] / cmp w8, #1."""
    adrp, add, load, compare = struct.unpack_from("<4I", code, offset)
    if adrp & 0x9f00001f != 0x90000008 or add & 0xffc003ff != 0x91000108 or (load, compare) != (0xb8bfc108, 0x7100051f):
        raise SystemExit("The SDK graphics initialization check changed")
    return adrp_target(BASE + offset, adrp) + ((add >> 10) & 0xfff)


def main():
    sdk, recompiler, sites, header = map(Path, sys.argv[1:])
    raw = sdk.read_bytes()
    sys.dont_write_bytecode = True
    sys.path.insert(0, str(recompiler.resolve()))
    from nxrecomp.image import Image
    from nxrecomp.nso import nso_info

    info = nso_info(raw)
    code, _, data = info["segments"]
    if not all(segment["sha_ok"] for segment in info["segments"]):
        raise SystemExit("SDK segment integrity check failed")
    exports = {name: value for name, _, _, section, value, _ in Image.from_nso(raw, BASE, "sdk").symbols()
               if section}

    constants = {}
    for key, name in INIT + NVN + VI + STACK:
        constants[key] = BASE + exports[name] if name in exports else 0
    missing = sorted(key for key in REQUIRED if not constants[key])
    if missing:
        raise SystemExit("The SDK lacks functions the port needs: " + ", ".join(missing))

    slot = driver_slot(code["data"], exports["nvnBootstrapLoader"])
    check = exports.get("_ZN2nn2gs3sdk30CheckGraphicsSystemInitializedEPKcm")
    flag = gs_flag(code["data"], check) if check is not None else 0
    data_start = BASE + data["vaddr"]
    data_end = data_start + data["size"] + info["bss"]
    if not data_start <= slot <= data_end - 8:
        raise SystemExit("Could not find the SDK's graphics driver pointer")
    if flag and not data_start <= flag <= data_end - 4:
        raise SystemExit("SDK graphics state is outside its writable segment")
    constants.update(POKOPIA_GS_FLAG=flag, POKOPIA_NV_DRIVER_SLOT=slot)

    with sites.open("a", encoding="ascii") as output:
        for key, name in INIT + NVN + VI[:10] + STACK:
            if constants[key]:
                output.write(f"entryhook {constants[key]:x} # {name}\n")
    header.write_text("".join(f"#define {name} UINT64_C({address:#x})\n" for name, address in constants.items()),
                      encoding="ascii")
    absent = [key for key, value in constants.items() if not value]
    print("graphics sites: absent in this SDK:", ", ".join(absent) if absent else "none")


if __name__ == "__main__":
    main()
