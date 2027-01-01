# v58: the canvas copy checks the surface, not only the layer rectangle

`lumiafb_scale`'s copy moves `fScaleStride` bytes (750 * 4 = 3000) out of every source row and
writes them packed.  v57 checked the layer's rectangle in the presented frame (`w`, `h`) but not
the surface those bytes come from, and the two are not the same thing: a 640-wide surface stretched
to a 750-wide rectangle passed the check, every row was read 440 bytes past its end (into the next
row - a sheared image - and the last row past the buffer), and `bytesPerRow < 3000` did the same.

The scale now requires the surface itself to hold the canvas: `width >= 750`, `height >= 1334`,
`bytesPerRow >= 3000`.  Frames the scale takes (one layer that is the whole canvas) are unchanged;
frames it does not take go back to the CPU scale, which handles any rectangle.

`@@fb mode`'s help now names bit 0x10 ("int back to start"), the reading added in v57.

Image (Mac): `loader-xnu-full33-sumire-v58.img`, 57,733,120 B,
sha256 `3407befa60d3fc03a0769669dac2d365056cabdbc24d5820d492cd33696d2d29`,
kernel sha256 `d47cc04ce9c26965f8f4cf9903e29a317895c611c45a037d91eb395442447e93`.
Cmdline unchanged from v55-v57, so with no `@@` command a v58 boot behaves like v56.
