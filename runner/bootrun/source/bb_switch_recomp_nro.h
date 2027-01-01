// SPDX-License-Identifier: GPL-3.0-or-later
// Dynamic AOT game.nro loader for Sons_of_Sparta_NX2 via kaiHEN's ldrRoLoadNro.
// Layout & ELF relocation approach inspired by GowIIINx2 (Hope-Goblin, GPL-3.0).
#pragma once

#include <stdint.h>

#define SOS_GAME_MAGIC UINT64_C(0x5452415053534f53) /* "SOSSPART" */
#define SOS_GAME_ABI   1u

typedef struct {
    uint64_t magic;
    uint32_t dynamic_off;
    uint32_t init_off;    /* offset of bb_recomp_init from loaded image base */
    uint32_t abi;
    uint32_t api_version; /* must match BB_RECOMP_API_VERSION */
} SosGameStart;

void bb_switch_recomp_nro_unload(void);
