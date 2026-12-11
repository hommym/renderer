# edge_func: open issues

Context: `edge_func` in `src/rasterization.c` is the edge-function rasterizer
that will replace the scanline fill. It is not called yet, so the scanline
path still draws every frame. The inside test accepts both vertex orders, and
z, u and v are interpolated with barycentric weights. These are still open.

## 1. Flat triangles produce NaN

**What breaks:** when all three vertices land on one line (or on the same
pixel), every pixel on that line gets three areas of 0. It passes the inside
test, then `total_area` is 0, and `0 / 0.0` is NaN, so z, u and v are all NaN.

**Why it happens:** the projection rounds vertices down to whole pixels, so
small or distant triangles (the mech model has many) and faces seen edge-on
often collapse flat.

**Why it matters:** nothing uses those values yet. Once something does, turning
a NaN u or v into a texture index is undefined behaviour (it can read far
outside the texture), and a NaN z fails every depth comparison.

**Fix:** compute the triangle's area once, before the loops, and return if it
is 0. See "One fix for 1 and 2" below.

## 2. A pixel on edge 0→1 depends on vertex order

The sign of an area says which side of an edge a pixel is on **relative to the
direction you walk along the edge**. A pixel is inside when it is on the same
side of all three edges as you walk once around the triangle. Triangles arrive
in both orders, so "same side" means all areas ≥ 0 or all ≤ 0.

**What breaks:** `edge_func` decides which of the two by looking at the first
area alone: `area_is_positive = area_l[0] >= 0`. When the pixel sits exactly
on edge 0→1, that area is 0, so "positive" is picked even when the triangle
goes the other way round. The other two areas are then negative, and the pixel
is rejected.

Example: triangle listed A=(0,0), C=(0,10), B=(10,0), which is the negative
order. P=(0,5) lies on edge A→C.

| edge | v1 (edge) | v2 (to P) | area                          | result            |
|------|-----------|-----------|-------------------------------|-------------------|
| A→C  | (0,10)    | (0,5)     | 0·5 − 0·10 = **0**            | picks "positive"  |
| C→B  | (10,−10)  | (0,−5)    | 10·(−5) − 0·(−10) = **−50**   | **reject**        |

List the same triangle as A, B, C and the same pixel is drawn. So some pixels
along edges go missing depending only on vertex order.

**Fix:** take the orientation from the triangle's own area, not from the first
edge. See below.

## One fix for 1 and 2

Compute the triangle's area once, before the pixel loops, with the same
formula: v1 = vertex 1 − vertex 0, v2 = vertex 2 − vertex 0. It is the same
for every pixel.

- If it is **0**, the triangle is flat: return. No NaN.
- Its **sign** is the triangle's orientation. A pixel is inside when each of
  its three areas is 0 or has the same sign as the triangle's area. The first
  edge no longer decides anything.
- The weights become `area_l[i] / (float)tri_area`. The signs cancel, so no
  `abs` is needed, and you no longer sum the three areas for every pixel.

## 3. The bounding box is not clamped to the screen

**What breaks:** if a vertex is off-screen, the box reaches past the screen.
The loops then visit pixels that do not exist. Once you write to the frame
buffer, those writes land outside it (a negative or past-the-end index). A
vertex just in front of the near plane can project very far off-screen, which
also makes the loops very long.

**Fix:** after building the box, clamp the starts to at least 0 and the ends to
at most width − 1 and height − 1. If a start ends up past its end, the triangle
is entirely off-screen and the loops simply do not run.

## Still to do

- Write the pixel to the frame buffer (the `TODO`), using the same depth test
  the scanline path uses.
- Call `edge_func` from `rasterizer` in place of the scanline fill.
