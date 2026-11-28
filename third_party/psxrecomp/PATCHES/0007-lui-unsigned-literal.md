# 0007 — `lui` emits an unsigned literal

**Files:** `recompiler/src/code_generator.cpp` (`translate_lui`)

## Defect

`translate_lui` emitted `rt = 0x8007 << 16;`. The literal is an `int`, so
for an immediate of 0x8000 or above the shift result does not fit in
`int`, and a signed left shift that overflows is undefined in C. Every
`lui` of a KSEG0 address (0x8000-0x807F) is such a site: 16719 of them
ran in the three games' attract demos under UBSan.

## Change

The literal carries a `u` suffix: `rt = 0x8007u << 16;`. The value
assigned to the `uint32_t` register is the same for every immediate.

## Effect on generated C

Every `lui` line gains the `u`; no other line changes. The object code of
the generated modules is unchanged. Two tools that parse `lui` lines out of
the generated C (`tools/check_jumptable_dispatch.py`,
`tools/cutscene_store_enum.py`) accept both forms. Regenerate with
`scripts/regen-recomp.sh` per game.
