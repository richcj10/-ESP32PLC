# Patch LovyanGFX 1.3.2 SPI DMA for the ESP32-S31.
#
# On chips whose SPI DMA goes through AXI-DMA (P4, S31) the descriptors are
# dma_descriptor_align8_t (16 bytes, aligned(8)). LovyanGFX allocates them with
# heap_caps_malloc(MALLOC_CAP_DMA), which is cache-line aligned on the P4 (internal RAM
# is cached there) but only 4-byte aligned on the S31 (internal SRAM is not cached).
# A descriptor at an address with addr % 8 == 4 makes the AXI-DMA raise OUT_DSCR_ERR;
# no data reaches the SPI FIFO and Bus_SPI spins forever waiting for it (seen as a boot
# hang in the first pushImage). Whether a build hangs depends on where the allocation
# lands, so it looks random.
#
# Fix: allocate every descriptor array with heap_caps_aligned_alloc(alignof(dma_desc_t), ...)
# (4 on GDMA chips, 8 on AXI-DMA chips). heap_caps_free() releases aligned allocations,
# so the frees stay as they are.
#
# Reported upstream: https://github.com/lovyan03/LovyanGFX/issues/1055
# Fix PR:            https://github.com/lovyan03/LovyanGFX/pull/1056
# Drop this script (and its line in platformio.ini) once a LovyanGFX release has the fix.
#
# Runs before every build; idempotent. Fails the build if LovyanGFX changed so that
# the patch no longer applies (re-check the fix when upgrading the library).
Import("env")
import os, re

# (dma_desc_t*)heap_caps_malloc(sizeof(dma_desc_t) * N, CAPS)
#   -> (dma_desc_t*)heap_caps_aligned_alloc(alignof(dma_desc_t), sizeof(dma_desc_t) * N, CAPS)
PATTERN = re.compile(r"\(dma_desc_t\*\)heap_caps_malloc\(sizeof\(dma_desc_t\)")
REPLACE = "(dma_desc_t*)heap_caps_aligned_alloc(alignof(dma_desc_t), sizeof(dma_desc_t)"
EXPECTED = 4   # descriptor allocations in LovyanGFX 1.3.2 Bus_SPI.inl

path = os.path.join(env.subst("$PROJECT_LIBDEPS_DIR"), env.subst("$PIOENV"),
                    "LovyanGFX", "src", "lgfx", "v1", "platforms", "esp32", "Bus_SPI.inl")

if not os.path.isfile(path):
    print("patch_lovyangfx: %s not found yet (libraries not installed?) — skipped" % path)
else:
    with open(path, "r", encoding="utf-8", newline="") as f:
        src = f.read()
    # Undo the first version of this patch (a LGFX_DMA_DESC_ALLOC macro), if present
    src = re.sub(r"/\* ESP32PLC: S31 AXI-DMA descriptor alignment \*/\r?\n(?:.*\r?\n){5}", "", src)
    src = src.replace("LGFX_DMA_DESC_ALLOC(", "heap_caps_malloc(")

    todo = len(PATTERN.findall(src))
    done = src.count(REPLACE)
    if todo == 0 and done == EXPECTED:
        pass  # already patched
    elif todo + done != EXPECTED:
        env.Exit("patch_lovyangfx: LovyanGFX Bus_SPI.inl changed — found %d descriptor "
                 "allocations, expected %d. Re-check the S31 DMA descriptor alignment fix."
                 % (todo + done, EXPECTED))
    else:
        src = PATTERN.sub(lambda m: REPLACE, src)
        with open(path, "w", encoding="utf-8", newline="") as f:
            f.write(src)
        print("patch_lovyangfx: applied S31 AXI-DMA descriptor alignment fix (%d allocations)" % todo)
