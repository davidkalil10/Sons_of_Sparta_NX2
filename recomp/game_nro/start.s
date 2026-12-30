/* First 0x98 bytes of Sons of Sparta's standalone AOT game.nro:
 * 0x00..0x7F: NroStart + NroHeader (populated by elf2nro)
 * 0x80..0x97: SosGameStart (magic, dynamic_off, init_off, abi, api_version)
 */
    .section .crt0, "ax"
    .global _start
    .hidden _start
_start:
    ret
    .word 0
    .space 0x80 - 8
    .ascii "SOSSPART"
    .word _DYNAMIC - _start
    .word bb_recomp_init - _start
    .word 1                  /* SOS_GAME_ABI */
    .word 6                  /* BB_RECOMP_API_VERSION */
