# edge_func: two bugs in the inside test

Context: `edge_func` in `src/rasterization.c` is the edge-function rasterizer
that will replace the scanline fill. It is not called yet. The bounding box
and loop-counter bugs are fixed; these two are still open.

## The idea both bugs come from

For an edge from `current_edge[0]` to `current_edge[1]` and a test pixel P:

```c
v1   = edge[1] - edge[0];   // the edge
v2   = P       - edge[0];   // edge start to the pixel
area = v1.px*v2.py - v2.px*v1.py;
```

The sign of `area` does not say which side of a line P is on. It says which
side P is on **relative to the direction you walk along the edge**.

Think of walking down a street with a house on your left. Turn around and walk
back, and the same house is on your right. The house did not move; your
direction did.

A pixel is inside the triangle when it is on the same side of all three edges
**as you walk once around the triangle**: 0 → 1 → 2 → back to 0.

## Bug 3: `e3` walks the wrong way

```c
PixelCord e1[3]={triangle[0],triangle[1]};   // 0 -> 1  follows the loop
PixelCord e2[3]={triangle[1],triangle[2]};   // 1 -> 2  follows the loop
PixelCord e3[3]={triangle[0],triangle[2]};   // 0 -> 2  BACKWARDS, should be 2 -> 0
```

Walking an edge backwards swaps left and right, so for a pixel that really is
inside, `e3` gives the opposite sign to `e1` and `e2`.

Example: triangle A=(0,0), B=(10,0), C=(0,10); P=(2,2) is clearly inside.

| edge            | v1 (edge) | v2 (to P) | area                    | result     |
|-----------------|-----------|-----------|-------------------------|------------|
| e1: A→B         | (10,0)    | (2,2)     | 10·2 − 2·0 = **20**     | pass       |
| e2: B→C         | (−10,10)  | (−8,2)    | −10·2 − (−8)·10 = **60**| pass       |
| e3: A→C (now)   | (0,10)    | (2,2)     | 0·2 − 2·10 = **−20**    | **reject** |
| e3: C→A (fixed) | (0,−10)   | (2,−8)    | 0·(−8) − 2·(−10) = **20**| pass      |

With the current `e3`, every interior pixel is rejected. Within the bounding
box, only the column at x=0 can pass, so the triangle draws as a thin line.

**Fix:** `PixelCord e3[3]={triangle[2],triangle[0]};`

## Bug 4: triangles can come in the other order

Same triangle, but listed as A, C, B. The loop is now A→C→B→A, which goes
around the other way, so every interior pixel lands on the **right** of every
edge:

- A→C: **−20**
- C→B: (10,−10) × (2,−8) = −80 + 20 = **−60**
- B→A: (−10,0) × (−8,2) = **−20**

All three are negative, so `area>=0` rejects every pixel and the whole
triangle vanishes. It is the same triangle; only the vertex order changed.

This happens all the time in this renderer:

- **Viewing side:** in a closed mesh, faces toward the camera come out one way
  round on screen and faces away come out the other way.
- **Clipping:** `clip_triangle_near` can reverse the order. With
  `tri = (in0, out, in1)` it builds `(in0, in1, cross0)`, which goes around
  the opposite way from the original.
- **Model files:** glTF assumes y points up, and screen y points down, which
  mirrors the orientation.

The scanline path does not care about vertex order, so today it draws all of
these.

**Fix:** count a pixel as inside when **all three areas are ≥ 0, or all three
are ≤ 0**. That matches what the scanline path draws now.

Only accepting one sign is a real technique called back-face culling. It skips
faces pointing away from the camera, but it only works once every triangle
reaches the test in a known order, and the clipper does not guarantee that
yet.
