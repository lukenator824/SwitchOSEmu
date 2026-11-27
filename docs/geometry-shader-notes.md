# Geometry-shader stage — implementation notes

## Why this matters
The first-time Setup UI's **blue selection cursor** (and other rounded-border elements)
is drawn by a **geometry shader**. The Maxwell command processor
([src/hw/maxwell.c](../src/hw/maxwell.c)) currently *skips* any draw with the geometry
stage enabled (`reg[METHOD(0x2100)] & 1`), so that geometry is dropped before it ever
reaches the rasterizer. Measured with `SWITCHOS_GPU_STATS`: ~2 such draws per frame
(`skipped_geom`), shaders at code offsets `0x50e30` and `0x55e30`, each a 6-vertex quad
(`count=6 topology=4`). `SWITCHOS_TRACE_GEOM` disassembles them (72 instructions each).

Zero draws *fail* on this screen — nothing is dropped by unsupported texture formats,
blend, or draw-state. The only missing geometry is the geometry-shader output.

## Instructions these GS use (and their Maxwell encodings)
Pattern = top bits of the 64-bit opcode, char *i* = bit `(63-i)` (verified against the
existing ALD=0xEFD8 / AST=0xEFF0 handling in [maxwell_draw.c](../src/hw/maxwell_draw.c)).

| Instr | Encoding (top bits) | Hex opcode | Role in GS |
|-------|--------------------|-----------|-----------|
| ISBERD | `1110111111010` | `0xEFD0` | Read input-stage buffer (per-vertex input base/index) |
| ALD    | `1110111111011` | `0xEFD8` | Load input-vertex attribute (indexed by an Rv register) |
| AST    | `1110111111110` | `0xEFF0` | Store output-vertex attribute |
| OUT.R  | `1111101111100` | emit via register | Emit vertex / cut primitive (stream in Ra, mode in Rb) |
| OUT.I  | `1111011x11100` | emit via immediate | " |
| OUT.C  | `1110101111100` | emit via cbuf | " |
| IPA    | `11100000…`      | `0xE000`  | (fragment only) |
| SHF.L/R| `0101101111111`/`0101110011111` (R), `0011011x11111`/`0011100x11111` (I) | shift-funnel |
| SHL    | `0101110001001` (R) / `0011100x01001` (I) | shift left |
| SHR    | `0101110000101` (R) / `0011100x00101` (I) | shift right |
| IMAD   | `010110100…` (R) / `0011010x0…` (I) / `010010100…` (C) | integer multiply-add (output addressing) |
| I2F    | `0101110010111` (R) / `0011100x10111` (I) | int→float |
| F2I    | `0101110010110` (R) / `0011100x10110` (I) | float→int |
| MOV32I | `000000010000`  | `0x0100` | 32-bit immediate move |
| SEL    | `0101110010100` (R) | predicated select |

GS `ALD` reads the vertex index from a register (`Rv`); a known bug in other
implementations is reading the wrong register so every vertex resolves to vertex 0.

## These are real emitting geometry shaders (amplification)
`0x50e30` = 231 instructions, `0x55e30` = 195 (an earlier dump truncated at 96 words,
hiding the tail). The full disassembly contains **156 `AST` output stores and 16 `OUT`
emits** — so these DO emit. Per invocation: read 3 input vertices (`ISBERD` → vertex
index, then `ALD` indexed by it), heavy float + integer math (`FFMA`/`MUFU`/`VMAD`/
`IMAD`), `AST` writes to the output vertex, `OUT.R` (0xFBE0) emits / cuts. SPH byte 15 =
`0x07` → output topology = **TriangleStrip**. So each 3-vertex input primitive is
amplified into a triangle strip (a rounded/inset border — the selection cursor).

Decoded control/math ops (verbatim Ryujinx semantics):
- `ISBERD` (0xEFD0): identity copy of SrcA→Dest; yields the vertex index (PrimitiveIndex
  hardcoded 0). Consumed by `ALD` as the per-vertex index.
- `ALD` (0xEFD8): input-vertex attribute load; vertex index = register `SrcB=(op>>39)&255`,
  attribute offset = `(op>>20)&0x3ff` (0x70=position, 0x80+=user varyings), `AlSize=(op>>47)&3`.
- `AST` (0xEFF0): output-vertex attribute store; source reg = `(op&0xff)`, same offset field.
- `OUT.R` (0xFBE0): `OutType.Emit`→EmitVertex, `OutType.Cut`→EndPrimitive (flags in operand).
- `S2R` (0xF0C8): special register (InvocationId etc.) — return 0 for our single invocation.
- `VMAD` (0x5F04): integer sub-word multiply-add (`src = Extend(reg, VectorSelect)`).

## Remaining work to render the cursor
1. Parse the GS output topology + max-output-vertex count from the 80-byte SPH
   (`load_shader` currently skips the SPH).
2. Run the GS once per input primitive: ISBERD/ALD read input vertices, ALU computes,
   AST writes output-vertex attributes, OUT emits them (assembling a triangle strip).
3. Feed emitted primitives through the existing clip + rasterize path.
4. Gate behind `SWITCHOS_RENDER_GEOM` until verified; any unhandled instruction/case
   must fall back to the current skip (no regression), then flip the default on success.

Source for encodings: Ryujinx `src/Ryujinx.Graphics.Shader/Decoders/InstTable.cs`.
