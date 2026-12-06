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

