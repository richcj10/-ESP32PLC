# Patch LovyanGFX 1.3.2 SPI DMA for the ESP32-S31.
#
# On chips whose SPI DMA goes through AXI-DMA (P4, S31) the descriptors are 16 bytes
# and must be 8-byte aligned. LovyanGFX allocates them with heap_caps_malloc(MALLOC_CAP_DMA),
# which is cache-line aligned on the P4 (internal RAM is cached there) but only 4-byte
# aligned on the S31 (internal SRAM is not cached). A descriptor at an address with
# addr % 8 == 4 makes the AXI-DMA raise OUT_DSCR_ERR; no data reaches the SPI FIFO and
# Bus_SPI spins forever waiting for it (seen as a boot hang in the first pushImage).
# Whether a build hangs depends on where the allocation lands, so it looks random.
#
# Fix: allocate every DMA descriptor array with heap_caps_aligned_alloc(8, ...).
# heap_caps_free() releases aligned allocations, so the frees stay as they are.
#
# Runs before every build; idempotent. Fails the build if LovyanGFX changed so that
# the patch no longer applies (re-check the fix when upgrading the library).
Import("env")
import os

MARK = "/* ESP32PLC: S31 AXI-DMA descriptor alignment */"

ALIGN_DEF = (
    MARK + "\n"
    "#if defined ( LGFX_SPI_DMA_DESC_ALIGN8 )\n"
    " #define LGFX_DMA_DESC_ALLOC(bytes, caps) heap_caps_aligned_alloc(8, (bytes), (caps))\n"
    "#else\n"
    " #define LGFX_DMA_DESC_ALLOC(bytes, caps) heap_caps_malloc((bytes), (caps))\n"
    "#endif\n"
)

REPLACEMENTS = [
    ("auto new_queue = (dma_desc_t*)heap_caps_malloc(sizeof(dma_desc_t) * _dma_queue_capacity, MALLOC_CAP_DMA);",
     "auto new_queue = (dma_desc_t*)LGFX_DMA_DESC_ALLOC(sizeof(dma_desc_t) * _dma_queue_capacity, MALLOC_CAP_DMA);"),
    ("_dmadesc = (dma_desc_t*)heap_caps_malloc(sizeof(dma_desc_t) * len, MALLOC_CAP_DMA);",
     "_dmadesc = (dma_desc_t*)LGFX_DMA_DESC_ALLOC(sizeof(dma_desc_t) * len, MALLOC_CAP_DMA);"),
    ("_sct_desc = (dma_desc_t*)heap_caps_malloc(sizeof(dma_desc_t) * need, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);",
     "_sct_desc = (dma_desc_t*)LGFX_DMA_DESC_ALLOC(sizeof(dma_desc_t) * need, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);"),
]

# The macro goes right after Bus_SPI.hpp is included (it defines LGFX_SPI_DMA_DESC_ALIGN8).
ANCHOR = '#include "Bus_SPI.hpp"\n'

path = os.path.join(env.subst("$PROJECT_LIBDEPS_DIR"), env.subst("$PIOENV"),
                    "LovyanGFX", "src", "lgfx", "v1", "platforms", "esp32", "Bus_SPI.inl")

if not os.path.isfile(path):
    print("patch_lovyangfx: %s not found yet (libraries not installed?) — skipped" % path)
else:
    with open(path, "r", encoding="utf-8", newline="") as f:
        src = f.read()
    if MARK in src:
        pass  # already patched
    else:
        nl = "\r\n" if "\r\n" in src else "\n"
        anchor = ANCHOR.replace("\n", nl)
        missing = [old for old, _ in REPLACEMENTS if old not in src]
        if anchor not in src or missing:
            env.Exit("patch_lovyangfx: LovyanGFX Bus_SPI.inl changed — patch does not apply "
                     "(missing: %s). Re-check the S31 DMA descriptor alignment fix." %
                     ("anchor" if anchor not in src else missing[0]))
        src = src.replace(anchor, anchor + ALIGN_DEF.replace("\n", nl), 1)
        for old, new in REPLACEMENTS:
            src = src.replace(old, new, 1)
        with open(path, "w", encoding="utf-8", newline="") as f:
            f.write(src)
        print("patch_lovyangfx: applied S31 AXI-DMA descriptor alignment fix")
