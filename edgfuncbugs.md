# edge_func: open issues

Context: `edge_func` in `src/rasterization.c` is the edge-function rasterizer.
`rasterizer` calls it for every triangle; the scanline fill is gone.

## 1. The areas overflow `int`

**What breaks:** `total_area` and each `area_l[i]` multiply two coordinate
differences in `int`. The largest `int` is about 2.1 billion, so two
differences of 50,000 already overflow: 50,000 × 50,000 = 2.5 billion. Signed
overflow is undefined behaviour in C. In practice the result wraps around and
can flip sign, so the inside test accepts pixels outside the triangle or
rejects pixels inside it, and the weights come out wrong.

**Why the vertices get that far apart:** near-plane clipping puts vertices
just 1 unit in front of the camera, and projecting a point that close
multiplies its offset by the focal length (about 866 for a 1000-pixel-tall
window with a 60° field of view). A vertex 400 units off-centre lands around
347,000 pixels from the centre of the screen. This happens whenever the camera
moves into or close to the model.

**Why the screen clamp does not fix it:** clamping limits which pixels are
tested, but the vertices themselves are still far away, so the differences
are still huge.

**Fix:** compute `total_area` and `area_l` in `int64_t`. Cast before
multiplying, e.g. `(int64_t)v1.px * v2.py`, because the product of two 32-bit
values always fits in 64 bits. Multiplying first and casting after is too
late: the overflow has already happened.

## Minor: the end clamps compare signed with unsigned

```c
rec_h_end= screen_hieght<rec_h_end?screen_hieght-1:rec_h_end;
rec_w_end= screen_width<rec_w_end?screen_width-1:rec_w_end;
```

Nothing visibly breaks today, but `-Wall -Wextra` warns about both lines.

- **Mixed types:** `screen_hieght` and `screen_width` are `uint32_t`, and the
  box values are `int`. C converts the `int` to unsigned, so a negative end
  turns into a huge number and gets clamped to the last row or column. The
  loops would then scan from 0 to the far edge for a triangle that is entirely
  above or left of the screen. The frustum cull makes that rare, because a
  triangle needs one visible vertex to get here.
- **Off by one:** `screen_hieght < rec_h_end` misses
  `rec_h_end == screen_hieght`, which is already one row past the bottom. The
  `is_visible` range check rejects those pixels, so it only costs one wasted
  row or column.

**Fix:** compare against `(int)screen_hieght-1` and `(int)screen_width-1`:
`rec_h_end > (int)screen_hieght-1 ? (int)screen_hieght-1 : rec_h_end`.
