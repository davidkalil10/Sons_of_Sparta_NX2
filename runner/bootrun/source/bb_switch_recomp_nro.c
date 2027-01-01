// SPDX-License-Identifier: GPL-3.0-or-later
// Loads an optional AOT-recompiled game.nro (sdmc:/switch/sons-of-sparta-nx2/game.nro)
// into executable memory via kaiHEN's ldrRoLoadNro and returns its bb_recomp_init entry.
// Adapted from GowIIINx2's switch/source/game_file.c + game_reloc.h (GPL-3.0).
#include "bb_switch_recomp_nro.h"
#include "recomp/rc.h"

#include <malloc.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>

enum {
    SOS_DT_NULL     = 0,
    SOS_DT_PLTRELSZ = 2,
    SOS_DT_STRTAB   = 5,
    SOS_DT_SYMTAB   = 6,
    SOS_DT_RELA     = 7,
    SOS_DT_RELASZ   = 8,
    SOS_DT_JMPREL   = 23,
    SOS_SHN_UNDEF   = 0,
};

typedef struct {
    int64_t  d_tag;
    uint64_t d_val;
} SosElf64Dyn;

typedef struct {
    uint64_t r_offset;
    uint64_t r_info;
    int64_t  r_addend;
} SosElf64Rela;

typedef struct {
    uint32_t st_name;
    uint8_t  st_info;
    uint8_t  st_other;
    uint16_t st_shndx;
    uint64_t st_value;
    uint64_t st_size;
} SosElf64Sym;

enum {
    SOS_R_AARCH64_ABS64     = 257,
    SOS_R_AARCH64_GLOB_DAT  = 1025,
    SOS_R_AARCH64_JUMP_SLOT = 1026,
    SOS_R_AARCH64_RELATIVE  = 1027,
};

extern void bbcpu_st1r(void);
extern void bbcpu_st2r(void);
extern void bbcpu_st4r(void);
extern void bbcpu_st8r(void);
extern void bbcpu_note(void);
extern void bb_spin_wait(void);
extern __int128 __divti3(__int128, __int128);
extern unsigned __int128 __udivti3(unsigned __int128, unsigned __int128);
extern __int128 __modti3(__int128, __int128);
extern unsigned __int128 __umodti3(unsigned __int128, unsigned __int128);

static void *sos_memcpy_chk(void *dst, const void *src, size_t len, size_t dstlen) {
    (void)dstlen;
    return memcpy(dst, src, len);
}
static void *sos_memmove_chk(void *dst, const void *src, size_t len, size_t dstlen) {
    (void)dstlen;
    return memmove(dst, src, len);
}
static void *sos_memset_chk(void *dst, int c, size_t len, size_t dstlen) {
    (void)dstlen;
    return memset(dst, c, len);
}

typedef struct {
    const char *name;
    const void *addr;
} SosImport;

static const SosImport sos_imports[] = {
    {"bbcpu_write_watch",     &bbcpu_write_watch},
    {"bbcpu_write_watch_lo",  &bbcpu_write_watch_lo},
    {"bbcpu_write_watch_hi",  &bbcpu_write_watch_hi},
    {"bbcpu_write_watch_hit", (const void *)bbcpu_write_watch_hit},
    {"bbcpu_watch_bytes",     bbcpu_watch_bytes},
    {"bbcpu_watch_filter",   bbcpu_watch_filter},
    {"bbcpu_tsc",            (const void *)bbcpu_tsc},
    {"bbcpu_st1r",           (const void *)bbcpu_st1r},
    {"bbcpu_st2r",           (const void *)bbcpu_st2r},
    {"bbcpu_st4r",           (const void *)bbcpu_st4r},
    {"bbcpu_st8r",            (const void *)bbcpu_st8r},
    {"bbcpu_note",            (const void *)bbcpu_note},
    {"bb_spin_wait",          (const void *)bb_spin_wait},
    {"__divti3",              (const void *)__divti3},
    {"__udivti3",             (const void *)__udivti3},
    {"__modti3",              (const void *)__modti3},
    {"__umodti3",             (const void *)__umodti3},
    {"memcpy",                (const void *)memcpy},
    {"__memcpy_chk",          (const void *)sos_memcpy_chk},
    {"memmove",               (const void *)memmove},
    {"__memmove_chk",         (const void *)sos_memmove_chk},
    {"memset",                (const void *)memset},
    {"__memset_chk",          (const void *)sos_memset_chk},
    {"memcmp",               (const void *)memcmp},
    {"sqrt",                 (const void *)sqrt},
    {"sqrtf",                (const void *)sqrtf},
    {"floor",                (const void *)floor},
    {"floorf",               (const void *)floorf},
    {"ceil",                 (const void *)ceil},
    {"ceilf",                (const void *)ceilf},
    {"trunc",                (const void *)trunc},
    {"truncf",               (const void *)truncf},
    {"rint",                 (const void *)rint},
    {"rintf",                (const void *)rintf},
    {"nearbyint",            (const void *)nearbyint},
    {"nearbyintf",           (const void *)nearbyintf},
    {"fma",                  (const void *)fma},
    {"fmaf",                 (const void *)fmaf},
    {"fmod",                 (const void *)fmod},
    {"fmodf",                (const void *)fmodf},
    {"pow",                  (const void *)pow},
    {"powf",                 (const void *)powf},
    {"sin",                  (const void *)sin},
    {"sinf",                 (const void *)sinf},
    {"cos",                  (const void *)cos},
    {"cosf",                 (const void *)cosf},
    {"tan",                  (const void *)tan},
    {"tanf",                 (const void *)tanf},
    {"atan2",                (const void *)atan2},
    {"atan2f",               (const void *)atan2f},
    {"exp",                  (const void *)exp},
    {"expf",                 (const void *)expf},
    {"log",                  (const void *)log},
    {"logf",                 (const void *)logf},
    {"ldexp",                (const void *)ldexp},
    {"ldexpf",               (const void *)ldexpf},
    {"fabs",                 (const void *)fabs},
    {"fabsf",                (const void *)fabsf},
};

static uint64_t sos_find_import(const char *name) {
    for (size_t i = 0; i < sizeof(sos_imports) / sizeof(sos_imports[0]); ++i) {
        if (strcmp(sos_imports[i].name, name) == 0)
            return (uint64_t)(uintptr_t)sos_imports[i].addr;
    }
    return 0;
}

static const char *sos_relocate_nro(uint8_t *image, uint64_t size, uint64_t base,
                                    const SosGameStart *start, const char **missing) {
    *missing = NULL;
    if (start->dynamic_off >= size) return "invalid dynamic offset";
    uint64_t rela = 0, rela_size = 0, plt = 0, plt_size = 0, symbols = 0, strings = 0;
    for (const SosElf64Dyn *d = (const SosElf64Dyn *)(image + start->dynamic_off);
         (uint64_t)((const uint8_t *)(d + 1) - image) <= size && d->d_tag != SOS_DT_NULL; ++d) {
        const uint64_t v = d->d_val;
        if (d->d_tag == SOS_DT_RELA) rela = v;
        else if (d->d_tag == SOS_DT_RELASZ) rela_size = v;
        else if (d->d_tag == SOS_DT_JMPREL) plt = v;
        else if (d->d_tag == SOS_DT_PLTRELSZ) plt_size = v;
        else if (d->d_tag == SOS_DT_SYMTAB) symbols = v;
        else if (d->d_tag == SOS_DT_STRTAB) strings = v;
    }
    if (!symbols || !strings || rela + rela_size > size || plt + plt_size > size || strings >= size)
        return "damaged dynamic table";

    for (int part = 0; part < 2; ++part) {
        const SosElf64Rela *r = (const SosElf64Rela *)(image + (part ? plt : rela));
        const uint64_t count = (part ? plt_size : rela_size) / sizeof(*r);
        for (uint64_t n = 0; n < count; ++n, ++r) {
            if (r->r_offset + 8 > size) return "reloc out of bounds";
            const uint32_t type = (uint32_t)(r->r_info & 0xffffffffu);
            const uint32_t sym_idx = (uint32_t)(r->r_info >> 32);
            uint64_t value = 0;
            if (type == SOS_R_AARCH64_RELATIVE) {
                value = base + (uint64_t)r->r_addend;
            } else if (type == SOS_R_AARCH64_ABS64 || type == SOS_R_AARCH64_GLOB_DAT ||
                       type == SOS_R_AARCH64_JUMP_SLOT) {
                const uint64_t at = symbols + (uint64_t)sym_idx * sizeof(SosElf64Sym);
                if (at + sizeof(SosElf64Sym) > size) return "sym out of bounds";
                const SosElf64Sym *s = (const SosElf64Sym *)(image + at);
                if (s->st_shndx != SOS_SHN_UNDEF) {
                    value = base + s->st_value;
                } else {
                    const char *name = (const char *)(image + strings + s->st_name);
                    value = sos_find_import(name);
                    if (!value) {
                        *missing = name;
                        return "missing runtime import";
                    }
                }
                value += (uint64_t)r->r_addend;
            } else {
                return "unsupported relocation type";
            }
            memcpy(image + r->r_offset, &value, 8);
        }
    }
    return NULL;
}

static uint64_t sos_nro_base = 0;
static uint8_t *sos_nro_mem = NULL;

void bb_switch_recomp_nro_unload(void) {
    if (sos_nro_base) {
        const Result rc = ldrRoUnloadNro(sos_nro_base);
        printf("Recompiled NRO: unload 0x%llx -> 0x%x\n",
               (unsigned long long)sos_nro_base, (unsigned)rc);
        sos_nro_base = 0;
        ldrRoExit();
    }
    if (sos_nro_mem) {
        free(sos_nro_mem);
        sos_nro_mem = NULL;
    }
}

// Weakly referenced by runner/bbcpu/src/cpu/recomp.c on __SWITCH__.
RcInit bb_switch_recomp_nro_init(const char *path) {
    if (!path || !*path) return NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;

    uint8_t head[sizeof(NroStart) + sizeof(NroHeader)];
    NroHeader h;
    if (fread(head, 1, sizeof(head), f) != sizeof(head)) {
        fclose(f);
        printf("Recompiled NRO: %s: short header\n", path);
        return NULL;
    }
    memcpy(&h, head + sizeof(NroStart), sizeof(h));
    if (h.magic != NROHEADER_MAGIC || h.size <= 0x1000 ||
        ((h.size | h.bss_size) & 0xfffu) ||
        h.size > (256u << 20) || h.bss_size > (256u << 20)) {
        fclose(f);
        printf("Recompiled NRO: %s: invalid NRO0 header (size=0x%x bss=0x%x)\n",
               path, h.size, h.bss_size);
        return NULL;
    }

    uint8_t *memory = memalign(0x1000, (size_t)h.size + h.bss_size);
    if (!memory || fseek(f, 0, SEEK_SET) != 0 || fread(memory, 1, h.size, f) != h.size) {
        fclose(f);
        free(memory);
        printf("Recompiled NRO: %s: failed to read %u KiB\n", path, h.size >> 10);
        return NULL;
    }
    fclose(f);
    memset(memory + h.size, 0, h.bss_size);

    SosGameStart start;
    memcpy(&start, memory + 0x80, sizeof(start));
    if (start.magic != SOS_GAME_MAGIC || start.abi != SOS_GAME_ABI ||
        start.api_version != BB_RECOMP_API_VERSION || start.init_off >= h.size) {
        free(memory);
        printf("Recompiled NRO: %s: ABI/magic mismatch (magic=0x%llx abi=%u api=%u)\n",
               path, (unsigned long long)start.magic, start.abi, start.api_version);
        return NULL;
    }

    Result rc = ldrRoInitialize();
    uint64_t base = 0;
    if (R_SUCCEEDED(rc)) {
        rc = ldrRoLoadNro(&base, (uint64_t)(uintptr_t)memory, h.size,
                          (uint64_t)(uintptr_t)memory + h.size, h.bss_size);
    }
    if (R_FAILED(rc)) {
        free(memory);
        printf("Recompiled NRO: %s: ldrRoLoadNro failed (0x%08x)\n", path, (unsigned)rc);
        return NULL;
    }

    const char *missing = NULL;
    const char *err = sos_relocate_nro((uint8_t *)(uintptr_t)base,
                                       (uint64_t)h.size + h.bss_size, base, &start, &missing);
    if (err) {
        ldrRoUnloadNro(base);
        ldrRoExit();
        free(memory);
        printf("Recompiled NRO: %s: relocate failed: %s%s%s\n",
               path, err, missing ? " -> " : "", missing ? missing : "");
        return NULL;
    }

    sos_nro_base = base;
    sos_nro_mem = memory;
    printf("Recompiled NRO: loaded %s (%u KiB + %u KiB bss) at 0x%llx\n",
           path, h.size >> 10, h.bss_size >> 10, (unsigned long long)base);
    return (RcInit)(uintptr_t)(base + start.init_off);
}
