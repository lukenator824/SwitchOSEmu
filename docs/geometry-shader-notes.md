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

## Key finding: these are PASS-THROUGH geometry shaders
Decoding all 72 instructions of `0x50e30`/`0x55e30` with the encodings above shows:
~16 `ALD` (input attribute loads) + heavy float math (`FFMA`/`MUFU`/`FADD`/`IMAD`),
but **zero `AST` output stores** and **zero `OUT` emits** (the OUT encodings are
`0xFBE0`/`0xEBE0`/`0xF6E0`; none appear). Instead each shader has one `0xf0c8` control
op and three `0x5f04` ops. This signature matches `NV_geometry_shader_passthrough`:
the GS modifies vertex attributes in place and the primitive is forwarded implicitly,
rather than calling EmitVertex. **`0x5f04` and `0xf0c8` are the still-undecoded
pass-through/forwarding control ops** — their *semantics* (not just encoding) are the
remaining blocker. Naively running the draw's VS+FS without applying the GS math
(`SWITCHOS_RENDER_GEOM=1`) blanks the UI, so the GS math IS needed.

Next authoritative source needed: envytools `gm107` instruction *semantics* for ISBERD
and the pass-through control ops, or yuzu/Ryujinx's `InstEmit.Isberd`/`InstEmit.Out`
emitter bodies (not just the encoding table).

## Remaining work to render the cursor
1. Parse the GS output topology + max-output-vertex count from the 80-byte SPH
   (`load_shader` currently skips the SPH).
2. Run the GS once per input primitive: ISBERD/ALD read input vertices, ALU computes,
   AST writes output-vertex attributes, OUT emits them (assembling a triangle strip).
3. Feed emitted primitives through the existing clip + rasterize path.
4. Gate behind `SWITCHOS_RENDER_GEOM` until verified; any unhandled instruction/case
   must fall back to the current skip (no regression), then flip the default on success.

Source for encodings: Ryujinx `src/Ryujinx.Graphics.Shader/Decoders/InstTable.cs`.
