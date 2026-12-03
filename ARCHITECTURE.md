# Architecture

Design notes for the renderer. Companion to `issues.md` — that file tracks what's broken; this one tracks what exists and why.

---

## 1. Modules

| File | Responsibility |
| --- | --- |
| `src/renderer.c` | Renderer state (camera, frame buffers, object list), `render()` dispatch, thread pool lifecycle |
| `src/rasterization.c` | Near-plane clip, projection, scanline triangle fill. The worker body. |
| `src/wireframe.c` | `bresenhame_line_algo` — walks one segment, emits one `PixelCord` per step with interpolated z and texture coordinates |
| `src/projection.c` | `perspective_projection` — one axis of the perspective divide |
| `src/interpolation.c` | Scalar and per-channel colour lerps |
| `src/utils.c` | `sort_pixelcords_by_px` (insertion sort), `get_number_of_cores` |
| `src/win_i_o.c` | SDL window, event loop, frame-buffer → texture blit |
| `src/mesh*.c`, `src/json.c` | Mesh file loading — see §9 |
| `src/image.c` | Format sniff and the packed-ARGB conversion both decoders feed |
| `src/png.c`, `src/inflate.c` | PNG container and DEFLATE/zlib (RFC 1951/1950) |
| `src/jpeg.c` | Baseline JPEG (T.81 sequential DCT, Huffman, 8-bit) |

`renderer.c` owns the state; `rasterization.c` reaches it through `get_camera_pos()`, `get_frame_buffer()`, `get_current_object()` and the `screen_width` / `screen_hieght` externs.

---

## 2. Pipeline

```
Object[] ──▶ render() ──▶ connector_pool  (every object's indices, end to end)
                                │
                                └─▶ rasterization_worker  (thread pool, claims 3 indices at a time)
                                        │
                                        ├─ clip_triangle_near   world space, against z = camera.z + 1
                                        ├─ perspective_projection   world ──▶ pixel
                                        ├─ bresenhame_line_algo x3   one strip per edge
                                        ├─ scanline gather      cursor per edge, monotonic in py
                                        └─ span fill + depth test ──▶ frame buffer cells (packed `uint64_t _Atomic`, compare-exchange)
```

There is no per-object dispatch. `render()` copies every object's `connectors_sequence` into one flat `connector_pool`, and `obj_end_idx[i]` records the last pool index that belongs to object `i`; a worker finds a triangle's object by walking `obj_end_idx`. Every index is read three at a time as a triangle, so an object with `len_of_connectors == 0` contributes nothing and is not drawn. **Point clouds are no longer rendered.**

**Wireframe mode is no longer supported.** `render()` has no mode flag and there is no dispatch to a line path; the renderer draws filled triangles only. `bresenhame_line_algo` survives as the edge walker inside the triangle path, which is now its only caller.

---

## 3. API

- `render_init(objs, len, win_w, win_h)` — allocates the frame buffers, records the object array and screen size, derives the camera lens, and caches the worker count. Call once.
- `set_objects(objs, len)` — re-point the renderer at the caller's object array. See §9. Not safe to call concurrently with `render()`.
- `render()` — swaps to the other frame buffer, clears the one just shown on a helper thread, and draws every object's triangles into the new one (§4, §9). Returns false if the frame buffer is NULL or a thread cannot be created or joined.
- `renderer_resize(win_w, win_h)` — updates screen size, re-derives the camera, reallocates the frame buffer.
- `move_camera(unit, direction)` — translates the camera by `unit` world units along one axis. Near value and matching far-plane extent shift together, so the view volume slides rigidly. Does not redraw; the caller calls `render()` afterwards.
- `get_camera_pos()` — snapshot copy of the `Camera`. Mutating the result does nothing.
- `get_frame_buffer()` — raw pointer to the grid of packed `uint64_t _Atomic` cells being drawn (§9).
- `get_current_object()` — the `Object` the worker pool is currently on. Only meaningful between thread spawn and join.

---

## 4. Threading model

Work is partitioned **by triangle**, using a shared atomic cursor rather than a precomputed split:

- `render_init` sets `num_core = get_number_of_cores() - 1` (one less, because the main thread also rasterizes).
- `render()` copies every object's indices into one flat `connector_pool`, with `obj_end_idx` marking where each object ends. It spawns `num_core` workers with indices `0 … num_core-1`, runs `rasterization_worker` on the main thread with index `num_core`, then joins. Workers only spawn when `num_core > 1`, so a 2-core machine draws on the main thread alone.
- Each worker calls `atomic_fetch_add(&triangle_tracker, 3)` to claim the next triangle, so chunks are handed out as 0, 3, 6, … Threads that finish a cheap triangle immediately claim another — self-balancing, which matters because triangle cost varies by orders of magnitude with screen area.
- The objects and the frame buffer are published before `pthread_create` and read after `pthread_join`, so those are ordered.

Because triangles are handed out freely, two threads routinely draw the same pixel at the same time. Each depth test is therefore made atomic with a compare-exchange on the cell:

```c
uint64_t existing = atomic_load(cell);
float existing_depth = depth_of(existing);   // memcpy of the high 32 bits
bool is_update_correct = false;
while (!is_update_correct) {
    if (!(existing != 0 && existing_depth < pixel.z))
        is_update_correct = store_pixel(cell, pixel, existing);
    else break;                         // a closer pixel is already there
    if (!is_update_correct) {
        existing = atomic_load(cell);   // another thread changed the cell: test again
        existing_depth = depth_of(existing);
    }
}
```

`store_pixel` packs the pixel's depth and colour into one 64-bit word, then calls `atomic_compare_exchange_strong(cell, &expected, stored)`: the new word goes in only if the cell still holds the value the depth test was run against. If another thread got there first, the swap fails and the test is re-run against whatever is there now.

- **Complete pixels only.** Depth and colour are one word, so a cell is always read and written whole; there is nothing outside the cell to follow.
- **ABA is harmless.** A cell can only swing back to a value a thread compared against if that exact depth and colour were written again, and the depth test against that value is still the right answer.
- **Ties are not deterministic.** At equal depth the last successful swap wins, so pixels where two triangles tie (a shared edge, two objects meeting) can differ between runs. Nothing is corrupted; break ties on something stable, such as triangle index, if bit-identical frames matter.

Verified with 1, 3, 4, 6 and 8 threads at `-O0` and `-O2`: every frame identical to the single-threaded frame, and ThreadSanitizer reports no data races. Both this and the measurement below were taken on the earlier version whose cells were `PixelCord *_Atomic` pointers; they have not been re-run on packed cells.

Measured against giving each thread its own rows (every thread walks every triangle and writes only rows where `row % threads == index`, with no atomics): compare-exchange is faster at every thread count above 1 — at 8 threads, 48 vs 60 ms on 240 large triangles and 22 vs 91 ms on 20,000 small ones (Debug build). The row split loses because every thread repeats every triangle's setup, which dominates for small triangles.

---

## 5. Core types

**`Vectex`** — world-space position (`x`,`y`,`z`), a texture coordinate (`u`,`v`), and a 32-bit colour. The input format.

`u` and `v` are the drawn colour; `colour` is not (`issues.md` §9). Both must lie in `[0,1)` — the rasterizer turns them into array subscripts with no bounds check, so `1.0` is one texel past the end. `mesh.h` makes that part of the load contract.

**`PixelCord`** — screen-space position (`px`,`py`), the world-space depth `z` it came from, its texture coordinate, its resolved colour, and a visibility flag. `px` and `py` are `int32_t`: whole pixels, and signed because a vertex of a triangle that hangs off the left or top edge projects to a negative coordinate. `z` is `float`, so the depth fits in a frame-buffer cell's 32 depth bits. Serves three roles: a projected vertex, one step along a Bresenham strip, and the source a frame-buffer cell is packed from.

- `.is_visible` — passed the frustum / screen-bounds test. Pixels failing it are never stored.

Whether a cell has been drawn is not a field: an empty cell is 0 (§9).

**`Object`** — `vertices[]` plus a flat `connectors_sequence[]` of indices into it, read three at a time, plus one texture (`texture`, `texture_width`, `texture_height`) shared by every vertex. An object with `len_of_connectors == 0` is not drawn (§2).

`texture` is dereferenced unconditionally when drawing, so it is never allowed to be NULL: an object with no image gets a 1x1 texture of its flat colour instead. One texture per object is also the whole multi-material limitation (`issues.md` §11).

**`Camera`** — axis-aligned frustum: position `(x,y,z)`, far-plane extents `(x_end,y_end,z_end)`, and lens fields `focal_l`, `v_fov`, `h_fov`. No rotation (`issues.md` §4).

---

## 6. Camera and projection

The camera is a **pinhole**. The lens sits at `camera.z`; magnification of an object at depth `Z` is `focal_l / Z`. The view volume is a cone whose apex is the camera itself — at `camera.z` the visible world width is exactly zero.

`v_fov` is the fixed input (60°); everything else is derived in `setup_camera`:

```c
focal_l = screen_hieght / (2 * tan(v_fov/2))     // 866.03 at a 1000px-high window
h_fov   = 2 * atan(screen_width / (2 * focal_l)) // 81.79° at 1500x1000
```

**`focal_l` is in pixels, not world units.** It is a units conversion between a chosen field of view and a chosen pixel count, which is why `perspective_projection` produces pixels from `world_offset * focal_l / world_depth`. Where the "image plane" sits in world space is a convention, not a fact about the code — slicing the view cone at any distance gives the same picture at a different scale.

`camera.x`/`x_end` and `camera.y`/`y_end` are the frustum's extents **at the far plane**, derived from `focal_l` and `z_end`. `is_vectex_visible` scales them back to a point's own depth to test containment.

### Screen-bounds contract

`is_vectex_visible` tests a world-space point against the frustum by scaling `camera.x`/`x_end` and `camera.y`/`y_end` — the extents at the far plane — back to that point's own depth. That test is the algebraic inverse of `perspective_projection`, which gives this invariant:

> a point that passes `is_vectex_visible` always projects to a pixel inside `[0, screen_width)` x `[0, screen_hieght)`.

The point-cloud path relied on it to write `frame_buffer[py][px]` without a bounds check; that path is gone, and today the invariant only backs the triangle path's early cull, which skips a triangle when none of its three vertices passes. Verified against vertices at `z = -50` (behind the lens, frustum interval inverts and rejects), `z = 0` (interval collapses to empty) and `z = 0.001` (interval is a fraction of a world unit wide): all culled, nothing out of range.

The invariant is not asserted anywhere. Nothing writes out of bounds if it breaks — Bresenham re-gates every pixel and the span fill clamps to the screen before writing — but any future path that writes projected points directly, as the point-cloud path did, depends on `perspective_projection` and `is_vectex_visible` staying exact inverses.

### Near plane

`NEAR_PLANE_MARGIN` (1.0 world unit, `rasterization.c`) is the **minimum object distance** — nothing may come closer than that to the lens. It is not a surface anything is drawn on, and it is unrelated to `focal_l`.

It exists because the perspective divide degenerates at the lens: magnification runs to infinity as depth → 0, `depth == 0` bypasses the divide entirely and leaks a world coordinate into a pixel coordinate, and negative depth flips the sign so geometry behind the camera projects *mirrored onto the screen* rather than disappearing. Worse, a segment that crosses the camera plane has no straight-line image at all — its true image runs off to infinity in one direction and returns from the other — so no clamp applied after the divide can fix it.

`clip_triangle_near` therefore cuts in **world space, before projecting**, where the geometry is still linear. It returns 0, 1 or 2 triangles:

| inside corners | result |
| --- | --- |
| 0 | dropped |
| 1 | a smaller triangle: the survivor plus two edge crossings |
| 2 | a quad (2 survivors + 2 crossings), split on a diagonal into 2 triangles |

Surviving vertices are copied verbatim; new vertices are lerped along the original edges, so the output is a genuine sub-region of the source triangle — a cut, not a relocation. `lerp_vectex` solves for `t` from z alone, then applies that same `t` to x, y and colour. Any future per-vertex attribute rides the same `t`.

The clip bounds magnification at `focal_l / margin` and guarantees a positive divisor, but it does **not** bound the projected coordinate — a vertex on the near plane far off-axis still projects tens of thousands of pixels away. Row and span clamping in the fill loop handle that separately.

---

## 7. Coordinate system

- World units and pixel units coincide only at depth `focal_l`. Elsewhere the ratio is `focal_l / depth`.
- `+Y is down` on screen (importers must flip glTF's +Y-up).
- Row 0 is the top of the window.
- Colour is packed `0xAARRGGBB`, matching SDL's `SDL_PIXELFORMAT_ARGB8888`. Interpolation unpacks and lerps per channel — blending the packed word would carry bits between channels.

---

## 8. Scanline fill

Per triangle, after clipping and projecting:

1. Bresenham each of the 3 edges into its own heap strip, one `PixelCord` per step carrying interpolated z and `u`/`v`.
2. Walk rows from `min_y` to `max_y`, clamped to the screen.
3. Gather each row's pixels using **one cursor per edge**. Bresenham strips are monotonic in `py`, so a cursor only ever advances — no rescanning. The cursor direction is chosen once per edge from whether the strip ascends or descends.
4. Sort the row's pixels by `px` (insertion sort; rows are short).
5. Fill between every consecutive pair, so a row ends up painted from its leftmost edge pixel to its rightmost.

The row table is sized from the **summed edge lengths**, not the bounding-box width: a near-horizontal edge can deposit an entire strip onto one row, so bbox width is not an upper bound on a row's occupancy.

Colour is resolved last, per pixel: the span lerp carries `u`/`v`, and `texture[(size_t)(h*v)][(size_t)(w*u)]` is read at the write site. Interpolation across the span is linear in screen space, which is not perspective-correct (`issues.md` §6) and shows up more sharply on a texture than it did on a colour gradient.

---

## 9. Frame buffer ownership

- Two buffers, `frame1` and `frame2`, each `screen_width * screen_hieght` cells of type `uint64_t _Atomic`. Allocated by `create_frame_buffer(w,h)` with `calloc`, so every cell starts 0 (a 64-bit atomic is lock-free and plain-sized here, so all-zero bytes are 0). Stored as `void*`; `frame` points at the one being drawn.
- A cell packs one pixel by value: the high 32 bits are the bit pattern of its `float` depth, the low 32 bits its ARGB colour. 0 means nothing has been drawn. The depth is read back with a `memcpy` of the high half into a `float` — a cast would convert the integer instead of reinterpreting the bits.
- `render()` swaps `frame` to the other buffer, then a helper thread `memset`s the one just shown back to 0 while the rasterizers draw. That `memset` is the only non-atomic access to the cells; it is safe because no rasterizer touches that buffer.
- Reinterpreted as `_Atomic uint64_t (*)[screen_width]` inside `rasterizer()` (the `_Atomic(T)` spelling is avoided because VS Code's IntelliSense rejects it), and as a flat `uint64_t _Atomic *` inside `update_win()`.
- Depth arbitration is the load / compare / compare-exchange loop in §4. There is no separate depth array.
- `update_win` flattens it to ARGB: a non-zero cell paints the colour in its low 32 bits, composited over the background by its alpha; a zero cell paints white.
- `Object.vertices`, `Object.connectors_sequence` and `Object.texture` are owned by whoever created the `Object`; the renderer never frees them.

### Scene list

The scene is a flat `Object` array plus a length, held as `objects` / `objects_len` in `renderer.c`. `render()` indexes it directly.

**The renderer only reads it.** Allocating the array, growing it, reallocating it and freeing it are all the caller's job. `set_objects(objs, len)` re-points the renderer afterwards — necessary because `realloc` may move the array, which would leave the renderer's stored base pointer dangling.

The usual caller-side shape:

```c
if(len == cap){ cap = cap ? cap*2 : 8; scene = realloc(scene, cap*sizeof(Object)); }
scene[len++] = obj;
set_objects(scene, len);        // base pointer may have moved
```

Growth is amortised O(1) with doubling, and a contiguous array is what `render()` wants anyway — it walks every object every frame, and a linked list of separately allocated nodes costs roughly 3x at a thousand objects and far more beyond that, because each hop is a dependent load the prefetcher cannot anticipate.

`set_objects(NULL, n)` forces the length to 0 rather than trusting `n`, so a cleared scene cannot be walked through a null pointer. Not synchronised: it must be called from the same thread as `render()`.

### Mesh loading

`include/mesh.h` declares one entry point per format plus a detect-and-dispatch wrapper. Sources: `src/mesh.c` (dispatch, free, fit), `src/mesh_ply.c`, `src/mesh_obj.c`, `src/mesh_gltf.c`, and `src/json.c` — a minimal read-only JSON parser written for the glTF chunk.

One public entry point. Everything else in `mesh.h` is a step it is built from.

```
mesh_import(path, extent, cx,cy,cz, &model)      <-- the one callers use
  |
  +- mesh_detect_format   magic bytes first, filename extension as a fallback
  +- mesh_load_scene      parse + split by material
  |    -> mesh_load_ply     ascii / binary_little_endian / binary_big_endian
  |    -> mesh_load_obj     text
  |    -> mesh_load_gltf    .glb container and .gltf (external or data: URI buffers)
  +- mesh_model_fit       scale the longest axis to `extent`, recentre, flip y

  out: Model { Object* objects; uint64_t len; ... }
       model.objects IS the array render_init() takes.
```

`mesh_load` still exists and still returns a single merged Object, for callers
that want geometry and do not care about colour (a bounding box, a triangle
count, a converter). It is not the default: a caller cannot tell from a filename
whether a file is single-material, so choosing it is a guess that fails silently
when wrong.

Every loader emits a **triangle list**, because `render()` infers the primitive kind from `len_of_connectors` and reads three at a time. n-gons are fan-triangulated at load; anything that cannot be expressed as triangles is refused with `MESH_ERR_UNSUPPORTED` rather than reinterpreted.

Ownership matches the scene-array rule in §9: the loader `malloc`s `vertices`, `connectors_sequence` and `texture`, the caller releases all three with `mesh_free`, and the renderer only reads.

`mesh_model_fit` is separate from parsing on purpose. Loaders return the model in its own units and origin; the fit pass takes one bounding box across every object in the Model, rescales the longest axis to a target extent, recentres, and mirrors y (glTF and OBJ are +y up, this renderer is +y down). Without it a model is either a speck or swallows the screen, since the camera is a fixed pinhole at the world origin.

What the loaders deliberately refuse rather than approximate: glTF sparse accessors, morph targets, skinned meshes, any `extensionsRequired` entry, Draco and meshopt compression, and any primitive mode other than TRIANGLES. Each of those would otherwise return geometry that is silently the wrong shape.

#### Colour: texture coordinates and one image

Colour reaches the screen through the texture, not the vertex, so a loader has three jobs past geometry: fill `u`/`v`, keep them inside `[0,1)`, and always produce a texture.

| | texture coordinates | image |
| --- | --- | --- |
| glTF / GLB | `TEXCOORD_0` (FLOAT, or normalized UBYTE/USHORT) | `material.pbrMetallicRoughness.baseColorTexture` → `textures[].source` → a bufferView, a base64 `data:` URI, or a sibling file |
| OBJ | `vt`, indexed separately from `v` | `mtllib` → `usemtl` → `map_Kd` |
| PLY | `s`/`t`, `u`/`v`, `texture_u`/`texture_v`, `texture_s`/`texture_t` | `comment TextureFile <name>` |

Three things follow from the formats rather than from choice:

**OBJ and PLY put the uv origin at the bottom-left**, glTF at the top-left. The renderer indexes texture rows from the top, so the first two are loaded as `1 - v` and glTF is passed through. This is the single line to suspect if a model ever appears vertically mirrored.

**OBJ indexes positions and texture coordinates separately** — `f 4/1413/4` is position 4 with uv 1413 — so a position reused with a different uv is two different vertices here. Corners are keyed on the `(position, uv)` pair and split where the atlas seam runs. The castle OBJ turns 500,665 positions into 555,282 vertices that way. De-duplicating by position alone would pick one of the uvs arbitrarily and smear the texture across the seam.

**Coordinates outside the unit square are ordinary**, not an error — a tiled floor is authored with `u` running 0 to 8. `mesh_wrap_uv` folds those the way a REPEAT sampler would, but leaves a value already inside `[0,1]` alone apart from nudging exactly `1.0` down to the largest float below it. Wrapping `1.0` to `0.0` would be right for a tile boundary and catastrophic for an atlas: every full-range quad would collapse onto texel `(0,0)`.

#### One Object per material

`Object` holds one image, so a file painted with several materials cannot be one Object. Merging them does not lose the colour, it puts the *wrong* colour on most of the mesh: the uv coordinates stay valid numbers, so geometry belonging to material 7 addresses whatever happens to sit at those coordinates in material 2's picture. On the appartement GLB that turned an interior into an almost entirely black shape, because the surviving image is a mostly-black atlas.

So `mesh_load_scene` returns a `Model`: one Object per material, each with its own texture, handed to the renderer as the object array it already walks. Textures are shared *between* those Objects and owned by the scene, because several materials commonly sample one atlas and a 2048x2048 image is 16MB — decoding per material instead of per image would multiply a 40-material model's texture memory by 40.

`mesh_load` still exists and still returns a single Object; it merges the scene and keeps the dominant material's texture. That is the lossy path, kept because a single-material file is the common case and the caller should not need a scene to load one.

A material also chooses *which* uv set it samples, via `baseColorTexture.texCoord`. Baked-lighting exports routinely put the baked atlas on `TEXCOORD_1` and leave `TEXCOORD_0` for a tiling detail map — 4 of the appartement's 5 materials do exactly this — so the loader reads the set the material names rather than assuming set 0.

A file with no usable image — no texture, an undecodable one, or a path that escapes the model's directory — gets a 1x1 texture instead of a NULL pointer, coloured from `baseColorFactor` (glTF), `Kd` (OBJ), the average vertex colour (PLY), or `MESH_DEFAULT_COLOUR`. `mesh.c`'s `validate()` re-checks both invariants before any Object is handed back, the same way it re-checks the index list: the rasterizer trusts them absolutely.

A texture path read out of a model file is resolved against that file's own directory and refused if it is absolute or contains `..` — an mtl is opened with the process's privileges, and a mesh file is untrusted input.

#### Image decoding

`include/image.h` is the one front door; the loaders never branch on PNG vs JPEG.

- **PNG** (`png.c` + `inflate.c`): every non-interlaced file — colour types 0/2/3/4/6, bit depths 1–16, PLTE, tRNS, IDAT across any number of chunks. Adam7 is refused rather than mis-decoded. Verified byte-identical to Pillow.
- **JPEG** (`jpeg.c`): baseline and extended sequential (SOF0/SOF1), 8-bit, 1 or 3 components, any sampling factors, restart intervals. Progressive, arithmetic, lossless and 12-bit are refused with a reason. Within ±3/255 of Pillow on 0.07% of channels — integer-IDCT rounding.

`MESH_TEXTURE_MAX_DIM` (2048) caps the longest side. Model diffuse maps run to 8192x8192, which is 268MB as 32-bit pixels for a rasterizer drawing into a window a fraction of that. The JPEG decoder reduces during its own colour-convert pass, so the full-size buffer is never allocated: the 8192² castle map peaks at 132MB instead of 268MB. PNG is decoded then box-filtered.

---

## 10. Deliberate omissions (see `issues.md`)

- No matrix pipeline → no camera rotation, no per-object transform.
- No back-face culling.
- No perspective-correct interpolation.
- No wireframe rendering. Dropped deliberately when rasterization moved to `rasterization.c`; the Bresenham walker remains as a triangle-edge utility.
- No explicit primitive tag on `Object` — dispatch infers it from connector count, and nothing records indices-per-primitive.
- No texture filtering. Sampling is nearest-neighbour at the texel the truncated `u`/`v` lands on; no bilinear, no mipmaps, so a minified texture aliases.
- No texture wrap or clamp at the sample site — the `[0,1)` invariant is held by the loaders (`issues.md` §8).
- One texture per `Object`. Multi-material files are split into several Objects (`mesh_load_scene`) rather than the renderer growing multi-texture support.
- No alpha. The decoders keep the channel and the frame buffer carries it, but nothing tests it, so a cutout texture paints as a solid card (`issues.md` §11).
- No lighting, so glTF `NORMAL` and OBJ `vn` are parsed past rather than stored.

---

## 11. Open design questions

<!-- your notes here. -->
<!-- - should Object gain an explicit `kind` tag instead of connector-count dispatch? -->
<!-- - when the view matrix lands, does `Camera` become a matrix or keep the frustum box for culling? -->
<!-- - partition rasterization by triangle (current, races on shared pixels) or by screen row/tile (no shared pixels, but every thread clips and projects every triangle)? -->
