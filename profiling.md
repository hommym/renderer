# Profiling deep dive: where win-i-o's frame time goes

Measured 2026-12-25 on win-i-o @ `1d0c3b5` (your code) and present @ `4865cfa`.

## The short answer

**Your design is the faster one.** I made a scratch copy of your code and removed its overheads one at a time. At every step I checked the output on one thread, where it is deterministic: the copy draws exactly the same pixels as your current code. That copy renders the five test views in **214 ms** in total, against **594 ms** for present at 8 threads (2.8× faster). On one thread it is 593 ms against 1501 ms (2.5×). Your current code takes 1497 ms.

The time is **not** spent in the parts that make the design yours. The packed 8-byte atomic frame buffer, the dynamic triangle distribution and the edge functions are all cheap. For example, swapping the compare-exchange for a plain store saves only 3%. Your current code spends **about 74% of its CPU time before a triangle even reaches `edge_func`**. At the start view, 63% of those triangles then turn out to have zero area and are thrown away.

Where your 1497 ms goes (8 threads, the five views summed):

| # | Cause | Cost | Share of your frame |
|---|---|---:|---:|
| 1 | One shared atomic counter, taken once per triangle by all 8 threads | 449 ms | 30% |
| 2 | `get_camera_pos()` copies the whole 72-byte camera about 57 times per triangle | 379 ms | 25% |
| 3 | The connector pool is rebuilt (47 MB calloc + copy) and freed every frame, on one thread | 183 ms | 12% |
| 4 | `edge_func` redoes per-triangle work for every pixel, and reads the texture before the depth test | 105 ms | 7% |
| 5 | Every vertex is projected about 4.45 times (once per triangle that uses it) | 85 ms | 6% |
| 6 | Per-vertex frustum test (2 divides per vertex, then the projection does the same work again) | 49 ms | 3% |
| 7 | Calls into other files that can't be inlined, plus an `Object` struct copied per triangle | 32 ms | 2% |
| | What is left after all of the above | 214 ms | 14% |

On one thread the order changes. The camera copies alone are **48%** of the frame there, and the shared counter costs nothing, because it only hurts when more than one thread is fighting over it.

Present already avoided causes 1–3 by construction. It snapshots the camera once per frame, gives each thread a contiguous range of triangles instead of a shared counter, and allocates nothing per frame. That is most of why it beat your current code. Once your code drops the same overheads, it runs about 2.5× fewer instructions per triangle than present.

**One thing to fix today, before any code changes:** your `build/` directory is configured as `Debug`, which means no optimisation (`-g` only). Measured as built, your code took 3403 ms against 1425 ms at `-O2`, 2.4× slower. Present's `CMakeLists.txt` picks `RelWithDebInfo` when no type is given. So if you run each branch as built, you compare `-O0` against `-O2`, and the gap looks like about 7× instead of 3×. To fix it, run `cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo`, or copy present's default block into `CMakeLists.txt`.

## Final numbers per view

Milliseconds per frame (median), with frames per second in brackets for the start view:

| View | Your code now | Your code, optimised (L7) | present |
|---|---:|---:|---:|
| start | 292 (3.4 fps) | 40 (25 fps) | 118 (8.5 fps) |
| closer | 313 | 54 | 130 |
| close-up | 274 | 48 | 107 |
| side | 331 | 44 | 123 |
| far | 288 | 26 | 114 |
| **total, 8 threads** | **1497** | **214** | **594** |
| total, 1 thread | 3182 | 593 | 1501 |

## How this was measured

- **Harness.** A small C program links your real `src/` files with no window. It loads the archangel model: 1,963,878 triangles, 1,324,466 vertices, one object, and a 2048×2048 texture. It renders at 1500×1000 and times `render()` at five camera positions: start, closer, close-up, side and far. Each view gets 3 warm-up frames, then the median of 5–10 frames is taken. "Total" is the sum of the five medians.
- **Builds.** gcc with `-O2 -g -std=gnu23`, the same flags for both branches.
- **Machine.** AMD Ryzen 7 PRO 3700U laptop with 4 cores and 2 hardware threads per core. "8 threads" is your default: 7 workers plus the main thread.
- **Timing drift.** The laptop heats up, and the same binary drifted by up to 25% between batches. So every comparison ran interleaved in one batch, 2–3 rounds. Trust ratios within one table, not milliseconds across tables.
- **Tools:**
  - `perf record`, sampled per source line and grouped into stages
  - `perf stat` for hardware counters
  - counters compiled into a copy of `rasterization.c`, for triangle and pixel counts
  - timestamps inside `render()`, for the frame timeline
- **The ladder (L0 → L7).** Each step is a copy of the previous step with one change. Each step's frame was compared cell by cell with the previous step's, on one thread. With 8 threads the output differs from run to run (see side finding 3).

| Step | What changed | 8 threads | 1 thread |
|---|---|---:|---:|
| L0 | your code at `1d0c3b5`, `-O2` | 1497 | 3182 |
| L1 | camera read once per thread | 1118 (−25%) | 1665 (−48%) |
| L2 | 64 triangles per atomic claim | 669 (−40%) | 1627 (−2%) |
| L3 | connector pool built once, not every frame | 486 (−27%) | 1459 (−10%) |
| L4 | frame buffer and object pointers fetched once, projection inlined | 453 (−7%) | 1359 (−7%) |
| L5 | screen-box reject instead of the per-vertex frustum test | 404 (−11%) | 1220 (−10%) |
| L6 | `edge_func`: per-triangle setup, incremental edges, depth test before texture | 299 (−26%) | 861 (−29%) |
| L7 | every vertex projected once per frame | 214 (−29%) | 593 (−31%) |
| present | same flags | 594 | 1501 |

Every step from L1 to L7 draws exactly the same pixels as L0: 0 differing cells at all five views.

## What the workload looks like

| View | Triangles projected | Zero area | Average area of the rest | Pixels tested | Inside | Depth-rejected | Stored | Final pixels | Inside per final pixel |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| start | 1,963,878 | 63.1% | 0.70 px | 3.81 M | 2.43 M | 1.32 M | 1.11 M | 174,592 | 13.9 |
| closer | 1,672,062 | 30.3% | 1.49 px | 10.6 M | 5.19 M | 2.27 M | 2.91 M | 587,042 | 8.8 |
| close-up | 581,500 | 8.6% | 5.91 px | 14.0 M | 5.01 M | 1.75 M | 3.26 M | 1,014,723 | 4.9 |
| side | 1,920,868 | 50.7% | 0.86 px | 5.81 M | 3.42 M | 1.82 M | 1.59 M | 273,645 | 12.5 |
| far | 1,963,878 | 93.4% | 0.51 px | 0.52 M | 0.39 M | 0.27 M | 0.12 M | 23,238 | 16.7 |

This model is **triangle-bound**. Every frame walks all ~2 M triangles, and most of them cover less than one pixel. The pixel loop only sees 0.4–5 M pixels per frame, so the cost per triangle decides the frame time. That is also why your frame time hardly changed between the far view (23 k pixels) and the close-up (1 M pixels).

## Your current code, profiled

### Timeline of one frame (start view, 8 threads)

| Phase | ms |
|---|---:|
| rebuild the connector pool (count, calloc 47 MB, copy): **serial** | 35.1 |
| create 7 threads | 0.3 |
| rasterize (all 8 threads) | 276.0 |
| join | 0.3 |
| free the pool: **serial** | 6.4 |
| *(clear the other buffer: own thread, in parallel)* | *0.7* |

The work is spread evenly: the threads finish within 0.05 ms of each other. So the two serial phases are pure loss, 12–13% of every frame, and everything else is the raster loop. (These timestamps add a little overhead: 319 ms here, against about 290 ms without them.)

### Where the CPU time goes

| Stage | 8 threads | 1 thread |
|---|---:|---:|
| per-vertex frustum test (`is_vectex_visible`) | 28.7% | 27.3% |
| projection (`perspective_projection` + libm `floor`) | 18.8% | 20.5% |
| `get_camera_pos()` itself (copying the camera out) | 12.5% | 9.2% |
| worker loop (atomic claim, object lookup, vertex gather) | 9.4% | 2.8% |
| `rasterizer` copies + near-plane clip | 4.6% | 4.9% |
| `edge_func` setup | 2.1% | 2.5% |
| pixel loop (inside test, weights, visibility, texture, depth, store) | 20.6% | 26.3% |
| kernel | 2.9% | 5.3% |

The worker loop is 9.4% at 8 threads but 2.8% on one thread. The difference is time spent waiting on the shared counter (cause 1).

A sampling profile hides serial phases. The 35 ms pool rebuild runs on one of 8 threads, so it barely shows up in the samples (0.3%), even though it is 12% of the wall-clock frame. That's why the timeline above is measured separately.

### Hardware counters (65 frames, 8 threads)

| | Your code | Your code, optimised (L7) | present |
|---|---:|---:|---:|
| instructions | 285 G | 48 G | 123 G |
| cycles | 387 G | 49 G | 95 G |
| instructions per cycle | 0.74 | 0.99 | 1.29 |
| L1 data loads | 188 G | 19 G | 61 G |
| L1 data misses | 2.02 G | 0.37 G | 0.88 G |
| back-end stall cycles | 49 G | 6.8 G | 15 G |

Per triangle per frame, that is about 2,230 instructions in your current code, 380 in the optimised copy and 960 in present. The main problem is not slow memory. Your code runs about 6× more instructions than it needs to, and the extra ones are the slow kind: calls, struct copies, divides, and an atomic on a contended cache line.

(perf shares a few counters between many events, so these are scaled estimates, good to a few percent.)

## The causes, one by one

The ladder gains depend on the order of the steps: each one is measured on top of the steps before it. The "share of your frame" in the table at the top is the time each step removed, divided by 1497 ms.

### 1. One shared counter, taken once per triangle (30% of your frame)

`rasterization_worker` takes the next triangle with `atomic_fetch_add(&triangle_tracker, 3)`. That happens once per triangle, about 2 M times a frame, from 8 threads.

**Why it is slow.** An atomic add needs the cache line that holds `triangle_tracker` to be owned by the core doing the add. Only one core can own it at a time. With 8 threads hitting it, the line moves from core to core for every single triangle, and the threads queue up behind it. From the measurements this comes out at roughly 45 ns per triangle, about 90 ms per frame, of waiting that cannot overlap. A typical triangle here needs far less work than that.

**A second effect.** Triangles next to each other in the mesh are next to each other on screen. Handing triangle n to thread A and triangle n+1 to thread B at the same moment makes two threads write the same pixels at the same time. That is why compare-exchange failed on 3.3% of stores at the start view (36,386 of 1.1 M). In the optimised copy, which claims triangles in batches, it fails on 0.22%.

**Measured.** Claiming 64 triangles per atomic took 8 threads from 1118 to 669 ms (−40%). One thread went from 1665 to 1627 ms, which is noise: all of the cost is contention.

**Fix path.** Claim a chunk per atomic, e.g. `start = fetch_add(&tracker, 3*64)`, and loop over the chunk locally. Distribution stays dynamic: a thread that finishes early simply claims another chunk. Load balance did not change: the threads still finished within 1–2% of each other.

### 2. `get_camera_pos()` copies the whole camera about 57 times per triangle (25% at 8 threads, 48% on one thread)

`get_camera_pos()` returns the `Camera` struct by value: 9 doubles, 72 bytes.

**Why it is slow.**
- The function lives in `renderer.c`. When `rasterization.c` calls it, the compiler can't see inside it, so it can't inline it.
- Every call is therefore a real call that copies 72 bytes, just so the caller can read one field.
- The compiler can't know the camera hasn't changed since the last call, so it can't reuse the previous result either.

**How often it's called, per triangle:**
- `is_vectex_visible` calls it 11 times per vertex: 33 calls.
- Each `perspective_projection` call needs 4 camera fields, and there are 2 projection calls per vertex: 24 calls.

That makes 57 per triangle, about 112 M per frame, plus 2 more per inside pixel in `edge_func`.

**Measured.** Reading the camera once per thread per frame took 8 threads from 1497 to 1118 ms (−25%) and one thread from 3182 to 1665 ms (−48%). It is the biggest single fix on one thread.

**Fix path.**
- The camera doesn't change during a frame. Take one copy at the start of `rasterization_worker`, or have `render()` give the threads a pointer to a snapshot.
- Pass a `const Camera *` down to the functions that need it.
- Bonus: every triangle in a frame is then guaranteed to see the same camera.

The C lesson here: a function in another `.c` file is a black box to the compiler, unless you put a `static inline` version in a header or turn on LTO.

### 3. The connector pool is rebuilt and freed every frame (12% at 8 threads)

**What happens every frame**, all on the main thread:
1. `render()` counts the connectors.
2. It `calloc`s a 47 MB index array: 1.96 M triangles × 3 × 8-byte `uint64_t`.
3. It copies every index into it.
4. It runs the frame.
5. It frees the array again.

Steps 1–3 run before the workers exist and step 5 after they are done: 35 ms + 6 ms per frame while 7 of the 8 hardware threads sit idle. A block that big comes back from the kernel as fresh pages every time, so the copy also takes a page fault every 4 KB.

**Measured.** Building the pool once and keeping it took 8 threads from 669 to 486 ms (−27%) and one thread from 1627 to 1459 ms (−10%).

**Fix path.**
- The meshes don't change between frames. Build the pool when the objects are loaded (`render_init`, or the first frame), and rebuild it only when the object list changes.
- While you're there: `uint32_t` indices would halve the memory traffic. I didn't measure that change separately.

### 4. `edge_func` does per-triangle work for every pixel (7% of your frame, −26% at that step)

**For every pixel in the bounding box**, the loop:
- builds a `PixelCord` for the pixel and copies it into the three edge arrays;
- for each edge, recomputes the edge vector from the two vertices (a constant for the whole triangle), takes the cross product, and branches on the winding.

**For every inside pixel**, it then:
- does 3 divides and interpolates z, u and v;
- runs a visibility check that tests the bounds again and calls `get_camera_pos()` twice;
- reads the texel, then runs the depth test;
- on a compare-exchange failure, loads the cell again. That reload is needed because `store_pixel` takes `expected` by value, so the current value that compare-exchange hands back on failure is lost.

**What can go:**
- **Incremental edges.** An edge function is linear in x and y: `e(x+1, y) = e(x, y) + A` and `e(x, y+1) = e(x, y) + B`. For the edge v0→v1, `A = -(y1 - y0)` and `B = x1 - x0`. Compute A, B and the value at the box corner once per triangle. After that, each pixel costs three additions instead of six subtractions and six multiplies.
- **One test for both windings.** When the total area is negative, flip the signs of A, B and C once per triangle. Then "inside" means all three values are ≥ 0 for either winding, which is one test, `(e0 | e1 | e2) >= 0` (the sign bit of the OR), with no branch on `area_is_positive`.
- **Bounds.** Clamp the box once, correctly (see side finding 2), and the per-pixel bounds test can go.
- **Camera z range.** Read it once into two locals.
- **Depth test before the texture read.** At the start view, 1.32 M of the 2.43 M inside pixels fail the depth test. The texture is 2048×2048×4 bytes = 16 MB, much bigger than the 4 MB L3 cache, so a texel read often goes all the way to RAM. For those 1.32 M pixels the read is wasted.
- **Retry with the returned value.** Let compare-exchange write the current value into your `existing` (pass a pointer to it), so a retry doesn't need a fresh load.
- **`int64_t` areas.** Use `int64_t` for the area and edge values. That fixes edgfuncbugs.md #1 at the same time.

**Measured.** All of the above together took 8 threads from 404 to 299 ms (−26%) and one thread from 1220 to 861 ms (−29%). The output stayed identical, bit for bit: I kept your float divide and your summation order.

**Not worth it (yet).** Replacing the three divides with one reciprocal per triangle made no measurable difference (296 against 302 ms, same batch), and it changes the low bits of depth and uv. The divides overlap with the memory waits.

### 5. Every vertex is projected about 4.45 times (6% of your frame, −29% at that step)

The mesh has 1.32 M vertices and 1.96 M triangles, so each vertex is shared by about 4.45 triangles on average. Your code projects per triangle. Each vertex therefore goes through `perspective_projection` about 4.45 times per frame, and each time costs one divide and one libm `floor()` call per axis.

**Measured.** Adding a vertex pass took 8 threads from 299 to 214 ms (−29%) and one thread from 861 to 593 ms (−31%), with the same output. The vertex pass itself takes about 4.5 ms per frame on 8 threads, including the wait at the barrier.

**Fix path: two phases per frame.**
1. **Vertex phase.** Threads split the vertex array between them, claiming blocks of a few thousand with the same atomic trick. Each vertex is projected once into an array of screen-space vertices: px, py, z, u, v, plus an "in front of the near plane" flag.
2. **Barrier.** `pthread_barrier_wait`, so no thread reads a vertex before it has been written.
3. **Triangle phase.** Each triangle looks up its three projected vertices by index.

Triangles with a vertex behind the near plane still go through `clip_triangle_near` and project the clipped vertices, as they do today. There were none in these views, but that path has to stay correct.

### 6. The per-vertex frustum test (−11% at its step; 28.7% of the samples in your profile)

`is_vectex_visible` works out, for each vertex, the visible x/y range at that vertex's depth: 2 divides and 11 camera copies. Then the projection computes the projected position anyway.

Why it saved so little: most of its 28.7% of samples were the camera copies. Those went away in cause 2, so by the time it was removed only 3% of your frame was left in it.

**It also gets big triangles wrong.** A triangle whose three vertices are all off-screen can still cover part of the screen, like a floor or a wall seen up close, with its vertices off the left and right edges. The test drops it. That didn't happen in these five views (the output was identical), but it will for large triangles near the camera.

**Measured.** Projecting first and rejecting on the screen-space box took 8 threads from 453 to 404 ms (−11%) and one thread from 1359 to 1220 ms (−10%).

**Fix path.**
- Drop the triangle if all three vertices are past the far plane.
- After projecting, drop it if its box misses the screen: `xmax < 0 || ymax < 0 || xmin >= screen_width || ymin >= screen_hieght`.
- The clamp in `edge_func` takes care of triangles that are only partly visible.

### 7. Small things (2%)

**What it is:**
- `perspective_projection` lives in `projection.c`, so it can't be inlined into `rasterization.c`. That's a real call with 7 arguments, 6 times per triangle.
- `obj = *get_current_object(...)` copies the whole `Object` struct for every triangle.
- `get_objects_len()` is called for every triangle in the object-lookup loop.
- `get_frame_buffer()` is called once per triangle in `edge_func`.

**Measured.** Together these took 8 threads from 486 to 453 ms (−7%) and one thread from 1459 to 1359 ms (−7%).

**Fix path.**
- Use a pointer, `Object *obj = get_current_object(...)`.
- Fetch the lengths and the frame buffer once per thread.
- For the projection, either add a `static inline` copy in a header or turn on `-flto`. I measured no extra gain from LTO once the inlining had been done by hand.

## What is left after all seven (the optimised copy, L7)

| Stage (8 threads) | Share |
|---|---:|
| triangle pass: read 3 indices, read 3 projected vertices, box reject | 26.4% |
| `edge_func` setup (area, box, edge coefficients) | 12.6% |
| pixel loop: texture read + pack + compare-exchange store | 14.7% |
| pixel loop: z interpolation + z range check | 9.3% |
| pixel loop: the 3 divides for the weights | 5.6% |
| pixel loop: walk + inside test | 5.6% |
| pixel loop: frame-buffer read + depth compare | 5.5% |
| pixel loop: edge stepping | 5.0% |
| vertex pass (projection, `floor`) | 10.8% |
| kernel | 3.5% |

Roughly 39% of the time is per triangle, 46% per pixel and 11% per vertex. Much of the per-triangle part is memory traffic: each frame streams 47 MB of indices, and each triangle makes three lookups into a 32 MB array of projected vertices.

**Your frame-buffer design, measured on its own:**
- **Cost of the atomic.** Compare-exchange against a plain store (only valid on one thread, used here as a cost probe) is 563 against 545 ms. The atomic costs 3%.
- **Compare-exchange failures in the optimised copy.** 0.01–1.6% of stores, depending on the view; 0.22% at start.
- **Cell size.** 8 bytes against present's 40, so you clear 12 MB per buffer per frame against present's 60 MB.

## More speed, if you want it (these change the image a little)

Measured on top of L7. This batch ran while the machine was cooler, so compare only within this table:

| Variant | 8 threads | 1 thread | Image compared with L7 |
|---|---:|---:|---|
| L7 | 169 | 569 | — |
| + back-face cull | 132 (−22%) | 415 (−27%) | 544 cells differ in total (0.02%), same coverage |
| + edge tie-break rule | 151 (−11%) | 489 (−14%) | ~2% of silhouette pixels lost; many vertex pixels take a neighbour's texel |
| + both | 119 (−30%) | 369 (−35%) | |
| present | 494 | 1452 | |
| present, back-face cull forced on | 358 | 983 | |

### Back-face culling

50–57% of the non-zero triangles face away from the camera: with your projection, their total area is < 0. On a closed mesh, back faces are always hidden behind front faces, so skipping them changes nothing visible. Coverage stays identical. Across the five views, 544 cells (0.02%) differ in total: pixels where a back face had the same depth as the front face and happened to be drawn last.

**Fix path.** `if (total_area < 0) return;` in `edge_func`, for this winding.

**Limits.**
- This only works for closed meshes with consistent winding.
- A double-sided material (leaves, cloth, a single-sheet cape) needs both sides. Present reads glTF's `double_sided` flag for that, which is why it does not cull this model by default.

With culling on in both branches, your design is still 2.7× faster (132 against 358 ms).

### Pixels on edges and vertices: 98.6% of inside pixels

This counter surprised me. At the start view, **98.6% of the pixels `edge_func` accepts lie exactly on a triangle edge** (one edge function is exactly 0), and **89% lie exactly on a vertex**.

| View | On an edge | On a vertex |
|---|---:|---:|
| start | 98.6% | 89.4% |
| closer | 88.3% | 67.3% |
| close-up | 54.6% | 31.7% |
| side | 96.6% | 83.1% |
| far | 100% | 99.6% |

**Why.**
- Vertices are floored to whole pixels, and the edge functions are evaluated at whole-pixel coordinates. So every vertex sits exactly on a sample point.
- Your inside test accepts `e >= 0`. A pixel that is a vertex is therefore "inside" every triangle that touches that vertex, typically 4 to 6. A pixel on a shared edge is inside both triangles.
- Each of those triangles depth-tests the pixel, and most of them store it. That inflates the 6.3 stores per final pixel at the start view.
- At 8 threads, which triangle wins at equal depth depends on timing, so these pixels can change colour between runs (side finding 3).

**Fix paths:**
- **A tie-break rule** (measured above). A pixel exactly on an edge belongs only to the triangle on one agreed side, for example the triangle that contains the point just to its right. The standard "top-left rule" is the same idea. Two triangles that share an edge see its edge function with opposite signs, so exactly one of them claims the pixel. The cost is one constant per edge per triangle.
- **The real fix** (not measured).
  - Sample at pixel centres (x + 0.5, y + 0.5).
  - Keep vertices with sub-pixel precision: fixed point with, say, 4 fractional bits, instead of `floor()`.
  - Add the tie-break rule on top.

  Then a tiny triangle covers a pixel only if it really contains the pixel's centre, and vertices stop snapping to the grid. The image gets more accurate, not just faster. It means changing projection and `edge_func` together.

### Other things worth knowing

**Measured:**
- **`-march=native`** gave −11% on L6, nothing measurable on L7, and −5% on present. It lets the compiler use FMA and inline `floor`, which changes the low bits of depth: 288 k cells differ, nearly all in depth only. Not a priority.

**Not measured:**
- **Threads created every frame.** `render()` creates and joins 7 threads per frame, about 2 ms of start-up delay plus the join. At ~35 ms frames that is about 5%. A persistent pool, with threads waiting on a barrier between frames, removes it.
- **Zero-area triangles.** 63% (start) to 93% (far) of the triangles cover no pixel at all, because the mesh is denser than the screen. The classic fix is level of detail (a simplified mesh for far views). That's out of scope here.

## Side findings (correctness)

1. **Your `build/` is Debug.** See the top section: it costs 2.4×, and it makes branch comparisons misleading.
2. **The end clamp is still off by one, and right now the per-pixel bounds check hides it.**
   - `rec_h_end= screen_hieght<=rec_h_end-1 ? screen_hieght-1 : rec_h_end;` leaves `rec_h_end == screen_hieght` alone, because `screen_hieght <= screen_hieght-1` is false. The same goes for the width line.
   - So the loop visits one row and one column past the end, and the bounds test inside the visibility check rejects them.
   - If you remove that per-pixel check (cause 4), **fix the clamp first**, or the loop will write past the frame buffer: `rec_h_end = rec_h_end > screen_hieght-1 ? screen_hieght-1 : rec_h_end;`
3. **Equal depths make 8-thread frames non-deterministic.**
   - The depth test keeps the existing pixel only if its depth is strictly smaller. At equal depth the last writer wins, and which thread writes last is down to timing.
   - On shared edges and vertices (98.6% of inside pixels at start), both triangles produce the same depth, so those pixels can take either triangle's texel.
   - That's why frame hashes differ from run to run at 8 threads, and why I compared output on one thread. The tie-break rule above fixes it.
4. **The `int` area overflow (edgfuncbugs.md #1) is still there.** No triangle in these views came near the limit: no coordinate difference was above 46,340. So it didn't affect these numbers.
5. **`rasterization_worker` has no `return NULL;`** at the end. Falling off the end of a function that returns a value hands back garbage. That's harmless while nothing reads it, and `-Wall` warns about it.

## Caveats

- **One model, five views.** This model is dense: the average triangle is under one pixel in most views, so per-triangle cost dominates. A scene made of large triangles shifts the weight to the pixel loop, where your design and present are closer.
- **Only `render()` is timed.** No SDL upload or present, no event handling.
- **Order matters in the ladder.** Each step is measured on top of the previous ones. For example, the frustum test would have saved more if it had gone before the camera fix, because its camera copies would have gone with it.
- **Laptop heat.** Absolute milliseconds moved by up to 25% between batches. Ratios within a batch held to about 5%.
- **4 cores with 2 hardware threads each.** "8 threads" share cores, so going from 1 to 8 threads can't scale 8×. Measured: 2.8× for the optimised copy, 2.5× for present.

## Where the scratch copies are

All of this was done on copies outside the repo; nothing in `src/` was changed. The harness, the variants (one folder per ladder step, each a patched copy of your files) and the raw data are in `/tmp/claude-1000/s/889055797765/scratchpad/dd`. That folder is temporary and disappears on reboot.
