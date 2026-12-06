# Playing through the game's own radio

Notes for GTA VI PPSA38500 v01.002.001 (the only version these offsets were verified on). Addresses are runtime VAs (RVA + 0x400000). Everything here is plain
memory reads and writes from the payload; no game files are changed.

## Output: `output=radio` (passthru.c)

The game decodes each radio stream into a stream decoder's PCM ring, then mixes it like any other emitter. The
payload follows that chain and overwrites what the decoder writes:

```
radio obj = [0xE0EC6C0]
  +0xF68            tuned station          +0x1008 u8 radio on
  +0xA20 + i*0x10   owner  (i < 8)         a station's track object (station +0x20..+0x38)
  +0xA28 + i*0x10   record                 +0x48 streaming slot
slot index    = (slot - [0xE179E00]) / 0x870
stream player = pool [0xE133F80] (count +8, stride +0xC), entry with +0x68 == slot index (vtable 0xA795598)
decoder       = player +0x60; PCM ring = decoder +0x100 (30,720 bytes = 160 ms, 48 kHz int16 stereo; mono = half)
                header [decoder +0x138]: +4 write offset
```

Every time the target station's decoder commits n new bytes, the same n bytes come from our queue (silence on
underrun). The mixer plays them about 64 ms or more later. The game handles everything else: the car's speakers and
position, door and exterior muffling, radio volume, fades, and a car left running keeps playing. Only PCM inside
the ring is written, never code.

- Target: the tuned station. After getting out, it is the last tuned station, which the parked car keeps streaming.
  For one frame while leaving the car the radio reads on=1, cur=0; that does not count as tuning away.
- The station's mono streams (DJ and link speech) get silence. If the station has no stereo stream, its mono
  stream gets the music mixed down.
- The SDK's kernel read/write primitive is not thread-safe. Two threads using it left the player stuck in the
  kernel. `kwrap.c` serializes every `kernel_*` call through one mutex (`-Wl,--wrap`).

## The GTA6-FM station: `station=vault` (game.c, method after VI-Patch's radio inject)

The passthrough needs a station the game really streams. VI-Patch's host, Thrillbilly Mud Club (0xFD094486), has
no playable audio of its own, so GTA6-FM uses **The Vault** (0x914C61B6), a hidden station that streams normally.

- **On the wheel.** The radio update (around 0x6A9FC09) rebuilds the wheel every frame from the stations whose
  asset flags (u32 at asset+1) are not hidden. Editing the list alone is undone. Instead, The Vault's hidden
  bit 0x4 is cleared and radio +0x978 is set (list changed).
- **Name.** The Vault's UI row (`[obj+8]`, 0x18-byte rows {hash, text key, icon key}) gets text key 0xFD094486.
  The name capture finds that text object, and its string pointer goes to one of two 192-byte bss buffers
  (0xE7C6CC0 and 0xE7C6D80), used in turn: `name~n~title~n~artist~n~~n~controls`. `~n~` is the game's line
  break, and `~INPUT_SCRIPT_LT~` / `_RT~` / `_LS~` are its button glyphs.
- **No song line.** "Current track of a station" (0x1B482B0) returns NULL for The Vault. This is a 25-byte cave at
  0x8F6B5A0, chained in front of whatever jump is already on that site.
- **Wheel buttons**, read only. The radio wheel is open when:
  - slow-time bit 0x04 of [0xADB71AC] is set and [0xADB71AD] == 0, and
  - the wheel script's station callback is registered at radio +0xD88 (function reference 0x0010A92E).

  In a car the tuned station (+0xF68) must be GTA6-FM. At a stationary radio (a radio on a table etc.) nothing is
  tuned (+0xF68 = 0), so the wheel's last selection event says which station is highlighted: its index into the
  station list (radio +0x40). Pad held word [0xE063660]: R2 0x2, L2 0x1, L3 0x200.
- **Live label.** The open wheel builds a label only on a selection event. After a song change, one "focus the
  station already shown" event goes into listener 0x2C790E9C's queue (event manager [0xE7688E0]), so the label is
  built again with no hop.
  - Write order: the slot first, then tail + 1, then count = 1, checked after each write.
  - An event not served within 2 s is taken back out.
  - After two failures the live label is off until the game restarts.

## Album art on the wheel (wheel_art.c)

- **Icon lookup** (read only, from VI-Patch's notes):
  - bucket [0xE379C10 + (key & 0xFFF) * 8], count u16 [0xE377C00 + (key & 0xFFF) * 2];
  - the entry whose low 41 bits == key >> 23;
  - object = [[0xE376C00 + page * 8]] + off;
  - slot = [0xE76F230] + (u16 [object + 6] << 4), and slot +0 = the texture.
- **The Vault's texture:** vtable 0xA398C50, 256x256, format 0x62 (BC7). Pixel memory (+0x18) is 64 KB and CPU
  writable; a write shows at once.
- **Block order:** blocks are GPU-tiled. Block (x, y) of the 64x64 grid sits at address bits
  y0 y1 x0 x1 y2 x2 y3 x3 x4 x5 y4 y5 (bit 0 first).
- **Per Jellyfin track:**
  - the cover at 256x256 (`jf_image`: the track's `/Items/<id>/Images/Primary`, else its album's);
  - decode with stb_image, take the centre square, scale bilinearly to 256x256;
  - encode as BC7 mode 6, tile, and write.
  Any other track puts The Vault's own icon back.
- **Upkeep:** the cover is written again if the game reloads the texture. The game's own icon is saved to
  `/data/gta6-fm/vault_icon.bin` and restored when the player stops.
