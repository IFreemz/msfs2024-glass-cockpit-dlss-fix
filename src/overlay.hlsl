// Post-DLSS cockpit display overlay. Runs on the DLSS command list right after the upscale:
//   zero      - one-time reset of the fit accumulators and per-display parameters
//   fit       - per display, least-squares fit of rendered colour = a * display_texture + b (render resolution),
//               plus per pixel the remainder (scene - a * texture): dirt, sun glare, reflections, shadow edges
//   solve     - turns the sums into a, b per display and smooths them over time
//   composite - redraws the display texture at output resolution over the DLSS output (no history -> no ghosting;
//               the optional temporal anti-aliasing keeps a history that is dropped wherever the screen changes).
//               The glass layer is taken from the DLSS output itself (sharp dirt/shadows), clamped to this frame's
//               remainder range around the pixel, which removes ghost trails of the old screen content (TAA-style clamp).
//   clear     - empties the UV map for the next frame
// Screen edges: where each screen ends is learnt in its texture (edge_bounds), where the camera jitter doesn't move
// it, so edge pixels get a steady partial coverage instead of flipping between the fix and the upscaler every frame.

cbuffer Constants : register(b0)
{
    uint2 map_size;
    uint2 output_size;
    float2 map_per_output;   // render pixels per output pixel
    float2 jitter;           // offset added to map coordinates to undo this frame's camera jitter
    float smoothing;         // weight of the new fit per frame
    uint flags;              // bit 0: reset smoothing, bit 1: debug green tint, bit 2: DLSS output readable (typed UAV load),
                             // bit 3: smooth lines, bit 4: dark screen fix, bit 5: UV seam fix, bit 6: temporal anti-aliasing,
                             // bit 7: soft-edged line smoothing, bit 8: stable screen edges, bit 9: full-size sampling,
                             // bit 14: occlusion check (depth input bound), bit 15: reversed depth (closer = larger),
                             // bit 16: screen capture (fit_input written), bit 23: painted_history is there,
                             // bit 24: the fit, glass filter and clear passes run on the tiles listed by `find`, bit 25: the
                             // composite pass on the output blocks listed by `find_output`
    float line_width;        // smooth lines: footprint scale, percent / 50 (1 = DLSS-like, the 50 % maximum)
    uint layer;              // map layer of this upscaler call (VR: one layer per view, in call order)
    float glass_strength;    // share of the glass layer (dirt, glare, reflections, shadows) kept, 0..1 (Advanced setting)
    float edge_fade;         // experimental: fade into the upscaler's picture over this many render pixels at display edges
    float edge_stretch;      // experimental: extend displays outwards by up to this many render pixels
    float detail_clamp;      // experimental: 0..1, keep the redrawn screen within the sim's own local brightness range this frame
    float angle_soften;      // experimental: 0..1, sample screens seen at a steep angle like the sim does (softer)
    uint history_info;       // temporal anti-aliasing: bit 0 = history slice written this frame (the other is last frame's),
                             // bit 1 = last frame's history belongs to this view and can be used
    uint frame_index;        // temporal anti-aliasing: picks this frame's sample position inside the pixel
    uint bounds_reset;       // stable screen edges: slots whose learnt edges are forgotten (another texture took the slot)
    uint diag_index;         // diagnostics: this upscaler call's number (screen pixels in the map are counted per call)
    float edge_trim;         // experimental: leave the outer edge_trim render pixels of each screen to the upscaler
    uint inverted_slots;     // painted screens: slots read as 1 - texture (a painting whose alpha is black coverage, read as grey)
    uint painted_slots;      // painted screens: their slots (texture not decoded from sRGB, sampled like the sim; see decode)
};

Texture2DArray<float4> map : register(t0);       // xy = display uv, z = depth, w = slot + 1 (0 = not a display)
Texture2D<float4> scene : register(t1);     // DLSS input colour (render resolution, pre-exposed linear)
Texture2D<float4> displays[32] : register(t2);
// The upscaler's depth input (render resolution; occlusion check). An array view starting at the layer this call's upscaler
// reads: in VR one of the sim's two calls per frame gets both eyes' depth in one texture.
Texture2DArray<float> scene_depth : register(t34);
RWTexture2D<float4> output : register(u0);  // DLSS output, R11G11B10_FLOAT
RWTexture2D<uint> tiles : register(u1);     // per 8x8 map tile: display slot + 1 this call (0 = none), see tile_bits
RWStructuredBuffer<float4> params : register(u2); // per slot: [5s] = a.rgb, valid; [5s+1] = b.rgb, samples; [5s+2] = mean screen.rgb, fit quality; [5s+3] = detail quality, last good gain.rgb (negative: known from fine detail only); [5s+4] = brightness reference, brightest, dimmest mesh, frames their brightness didn't explain the picture
RWTexture2DArray<float4> map_rw : register(u3);
RWByteAddressBuffer sums : register(u4);    // per slot 20 x uint64 fixed point
RWTexture2D<float4> residual : register(u5); // per render pixel: scene - a * display, w = slot + 1 (0 = none), + 64 where
                                             // the screen's picture has an edge (a symbol's outline: not trusted, see fit)
// Temporal anti-aliasing history per output pixel, two slices per view (this frame's and last frame's):
RWTexture2DArray<float4> history : register(u6);    // rgb = screen colour (before the brightness match), w = brightness of the
                                                    // screen texture at the pixel's own coordinates (sees content changes)
RWTexture2DArray<float2> history_uv : register(u7); // where the pixel was on its screen texture (0 = not a screen pixel)
// Stable screen edges: per slot a 64x64 grid over the texture; per cell the smallest and largest u and v any render
// pixel of the screen sampled there (24-bit fixed point; min > max = nothing seen). Kept until the slot changes texture.
RWByteAddressBuffer edge_bounds : register(u8);
// Glass layer averaged over the last few frames, per render pixel and view (w = 1: valid). The sim draws its sun glare
// and shadow edges a little differently every frame; DLSS averages that out, a single frame's glass layer flickers.
RWTexture2DArray<float4> glass_history : register(u9);
RWTexture2DArray<float2> glass_history_uv : register(u10); // where on its screen texture that render pixel was then
// Screen capture only: per render pixel the screen texture as the brightness match reads it (rgb), w = slot + 1.
RWTexture2D<float4> fit_input : register(u11);
// Painted readouts, per render pixel and view: where on its painting the pixel was (xy, jitter undone), the painting's
// value there (z) and w = frames since that spot of the painting last changed (up to 255) + 256 * (slot + 1), unorm16.
RWTexture2DArray<float4> painted_history : register(u12);
// How far the glass layer varies around each render pixel this frame (see glass_filter and pack_spread; 0 = not known).
RWTexture2D<uint> glass_spread : register(u13);
// What there is to do this call: the tiles (8x8 render pixels) that hold screens from work_list on, and after room for all of
// them the 8x8 output blocks over them (x + y * 65536). Counted in [0] and [4] while they are listed, and how many there are in
// all in [8] and [12]. work_arguments: the indirect dispatches' arguments, [0] for the tiles, [16] for the blocks.
RWByteAddressBuffer work : register(u14);
RWByteAddressBuffer work_arguments : register(u15);
SamplerState display_sampler : register(s0);

static const uint slot_count = 32;
static const uint terms = 20;
// Each slot's sums are kept so many times, and every group adds to one of them: in one place, the GPU's atomics queued up
// behind each other there, two thirds of the fit pass with one screen filling much of the view. See total.
static const uint sum_banks = 32;
static const uint params_per_slot = 5; // float4s per slot in params
static const float fixed_scale = 16777216.0;
// The sim's picture is summed in 64ths: the sums have the same headroom as when it was clipped at 1024 (until 1.1.0), and it
// goes up to half precision's largest value. Values far over 1024 come with FSR on AMD GPUs (the Fenix A320's tablet in
// daylight at 1500 to 3000): clipped, its brightness match fell from 0.99 to 0.27 and the tablet was drawn washed out.
static const float scene_unit = 64, scene_max = 65504;
static const uint bounds_cells = 64;
// Learnt edges in two halves that take turns (a new one every 128 upscaler calls, about a second): each call learns into
// the current half, which was emptied when its turn began, and uses what both halves have seen. So an edge the camera no
// longer sees (a screen partly hidden behind its bezel from this angle) is forgotten within about two seconds.
static const uint bounds_bytes = slot_count * bounds_cells * bounds_cells * 16;
static const uint diag_base = 2 * bounds_bytes; // after the edge bounds: 64 call counters
uint bounds_half(uint call) { return (call >> 7) & 1; }
static const float3 luma = float3(0.2126, 0.7152, 0.0722);
static const float bounds_scale = 16777215.0;
// Per slot (float bits): the brightness reference this frame uses, the one the stored match was fitted with, and the
// brightest mesh seen this frame (the next frame's reference; meshes drawn black, e.g. unpowered, don't count).
static const uint brightness_base = diag_base + 256;
static const uint brightness_fitted = brightness_base + 128, brightness_next = brightness_base + 256;
static const uint brightness_dimmest = brightness_base + 384; // 1 / the dimmest mesh seen this frame (0: none seen)
// Diagnostics: per upscaler call (64 counters, like the call counters at diag_base), screen pixels the occlusion check
// found something in front of.
static const uint occluded_base = brightness_base + 512;
static const float brightness_floor = 1.0 / 1048576; // below: a mesh drawn black

#if COMPAT
// GPUs without 64-bit integers or double precision in shaders: the sums are kept as two 32-bit halves and read as pairs of
// floats (about 48 bits), as the spread of a screen's brightness is the small difference of two large sums. `precise`: the
// terms below are rounding errors on purpose.
#define real float
struct pair { float h, l; };
pair pair_made(float h, float l) { pair r; r.h = h; r.l = l; return r; }
pair pair_quick(float a, float b) { precise float s = a + b; precise float e = b - (s - a); return pair_made(s, e); }
pair pair_sum(float a, float b)
{
    precise float s = a + b;
    precise float t = s - a;
    precise float e = (a - (s - t)) + (b - t);
    return pair_made(s, e);
}
pair pair_product(float a, float b)
{
    precise float p = a * b;
    precise float ta = 4097 * a, tb = 4097 * b;
    precise float ah = ta - (ta - a), bh = tb - (tb - b);
    precise float al = a - ah, bl = b - bh;
    precise float e = ((ah * bh - p) + ah * bl + al * bh) + al * bl;
    return pair_made(p, e);
}
pair pair_added(pair a, pair b)
{
    pair s = pair_sum(a.h, b.h), t = pair_sum(a.l, b.l);
    precise float c = s.l + t.h;
    pair v = pair_quick(s.h, c);
    precise float w = t.l + v.l;
    return pair_quick(v.h, w);
}
pair pair_less(pair a, pair b) { return pair_added(a, pair_made(-b.h, -b.l)); }
pair pair_times(pair a, pair b)
{
    pair p = pair_product(a.h, b.h);
    precise float e = p.l + (a.h * b.l + a.l * b.h);
    return pair_quick(p.h, e);
}
pair pair_divided(pair a, pair b)
{
    precise float q1 = a.h / b.h;
    pair r = pair_less(a, pair_times(b, pair_made(q1, 0)));
    precise float q2 = r.h / b.h;
    r = pair_less(r, pair_times(b, pair_made(q2, 0)));
    precise float q3 = r.h / b.h;
    return pair_added(pair_quick(q1, q2), pair_made(q3, 0));
}
pair pair_scaled(pair a, float power_of_two) { return pair_made(a.h * power_of_two, a.l * power_of_two); }
float pair_value(pair a) { return a.h + a.l; }
// A 64-bit sum (low half, high half) in units of fixed_scale.
pair pair_of(uint2 raw)
{
    float low = float(raw.x & 0xffffff), middle = float((raw.x >> 24) | ((raw.y & 0xffff) << 8)), high = float(raw.y >> 16);
    pair r = pair_added(pair_sum(high * 16777216.0, middle), pair_made(low * (1.0 / 16777216.0), 0));
    return r;
}
// sum_ab / n - (sum_a / n) * (sum_b / n)
float pair_centred(pair ab, pair a, pair b, pair n)
{
    return pair_value(pair_less(pair_divided(ab, n), pair_times(pair_divided(a, n), pair_divided(b, n))));
}
// A non-negative whole number added to a 64-bit sum: the low halves, then the carry with the high halves.
void add_to_sum(uint address, float value)
{
    uint high = uint(value * (1.0 / 4294967296.0)), low = uint(value - float(high) * 4294967296.0), before, unused;
    sums.InterlockedAdd(address, low, before);
    if (before + low < before) ++high;
    if (high) sums.InterlockedAdd(address + 4, high, unused);
}
void add_count(uint address, uint count)
{
    uint before, unused;
    sums.InterlockedAdd(address, count, before);
    if (before + count < before) sums.InterlockedAdd(address + 4, 1, unused);
}
uint2 sum_added(uint2 a, uint2 b) { uint low = a.x + b.x; return uint2(low, a.y + b.y + (low < a.x ? 1 : 0)); }
#else
#define real double
void add_to_sum(uint address, float value) { sums.InterlockedAdd64(address, uint64_t(value)); }
void add_count(uint address, uint count) { sums.InterlockedAdd64(address, uint64_t(count)); }
#endif

float map_level(float4 m) { return exp2((m.w - round(m.w)) * 64); }

float brightness_ratio(float4 m, uint slot)
{
    if (slot >= slot_count) return 1;
    // A slot that just took another texture: the reference is still the old texture's mesh, so against this frame's meshes
    // (they come from `find`, before the fit pass).
    float reference = asfloat(edge_bounds.Load(((bounds_reset & (1u << slot)) ? brightness_next : brightness_base) + slot * 4));
    return reference > 0 ? clamp(map_level(m) / reference, 0, 16) : 1;
}

float3 srgb_to_linear(float3 c)
{
    // Matches the conversion in the game's display shader.
    return select(c <= 0.04045, c / 12.92, pow(c * 0.947867 + 0.0521327, 2.4));
}
// The screen texture as the sim's shader takes it: decoded from sRGB like the display shader does, but as it is for a
// painted screen (the materials that draw virtual paintings, e.g. the Fenix A320's decal, don't decode it). Decoded
// anyway, a painted screen's half tones came out far too dark: a dark rim around every segment of the Fenix's digits.
float3 decode(uint slot, float3 c) { return (painted_slots >> slot) & 1 ? c : srgb_to_linear(c); }

// Full-size sampling (flags bit 9): the redrawn screens are read at full size only (their smaller mip levels flicker
// when the view moves). Instead, a footprint holding many texels gets more taps, n x n, at most ~1.5 texels apart.
// The fit pass reads them exactly like the sim does (its mip levels, its four taps): the glass layer is the sim's
// picture minus that, and any difference in sampling would show up in it as flicker around thin lines.
static bool sim_sampling = false;

// Per-mesh brightness: several meshes can show one screen texture, each at its own brightness (e.g. the Fenix A320's
// readouts). The map's w carries it beside the slot (w = slot + 1 + log2(brightness) / 64); the screen texture is read
// times this pixel's brightness relative to its slot's reference (the first brightness seen in the slot, kept for the
// session: any fixed value works, the fitted gain absorbs it). 1 where the map has no brightness (other shaders).
static float pixel_brightness = 1;
float3 texture_tap(uint slot, float2 uv, float2 gx, float2 gy)
{
    float3 t = (flags & 512) && !sim_sampling ? displays[NonUniformResourceIndex(slot)].SampleLevel(display_sampler, uv, 0).rgb
                                               : displays[NonUniformResourceIndex(slot)].SampleGrad(display_sampler, uv, gx, gy).rgb;
    // A painting whose alpha is black laid over its lit backing (the Fenix A320's readouts): the picture is where it isn't.
    return (inverted_slots >> slot) & 1 ? 1 - t : t;
}

uint taps_for(uint slot, float2 fx, float2 fy)
{
    float w, h;
    displays[NonUniformResourceIndex(slot)].GetDimensions(w, h);
    float texels = max(length(fx * float2(w, h)), length(fy * float2(w, h)));
    return clamp(uint(ceil(texels / 1.5)), 2, 8);
}

// Texture coordinates that hardly move across a render pixel (dx, dy: per render pixel): the mesh shows less than 1/32 of
// a texel per render pixel, one spot of the texture stretched over it (a bezel band, or the iFly 737's CDU backings and
// radio windows, whose picture comes from elsewhere). No real screen is magnified that much.
bool one_spot(uint slot, float2 dx, float2 dy)
{
    float w, h;
    displays[NonUniformResourceIndex(slot)].GetDimensions(w, h);
    return length(dx * float2(w, h)) + length(dy * float2(w, h)) < 1.0 / 32;
}

// n x n taps over the footprint fx, fy around uv (rotated grid: no two taps share a row or column); soft: Gaussian
// weights (sigma 0.4 of the footprint) over a footprint twice as wide, given as such by the caller.
float3 sample_area(uint slot, float2 uv, float2 fx, float2 fy, uint n, bool soft)
{
    float3 sum = 0;
    float total = 0, step = 1.0 / n;
    [loop] for (uint j = 0; j < n; ++j)
        [loop] for (uint i = 0; i < n; ++i)
        {
            float2 o = (float2(i, j) + (float2(j, i) + 0.5) * step) * step - 0.5;
            float2 r = o * 2;
            float w = soft ? exp(-dot(r, r) / (2 * 0.16)) : 1;
            sum += w * texture_tap(slot, uv + o.x * fx + o.y * fy, fx * step, fy * step);
            total += w;
        }
    return sum / total;
}

// The game averages four half-footprint taps (SampleBias -1) before linearising; do the same at output scale.
float3 sample_display(uint slot, float2 uv, float2 dx, float2 dy)
{
    uint n = sim_sampling || !(flags & 512) ? 2 : taps_for(slot, dx, dy);
    if (n > 2) return decode(slot, saturate(sample_area(slot, uv, dx, dy, n, false))) * pixel_brightness;
    static const float2 offsets[4] = { float2(0.125, 0.375), float2(0.375, -0.125), float2(-0.125, -0.375), float2(-0.375, 0.125) };
    float3 sum = 0;
    [unroll] for (uint i = 0; i < 4; ++i)
        sum += texture_tap(slot, uv + offsets[i].x * dx + offsets[i].y * dy, dx * 0.5, dy * 0.5);
    return decode(slot, saturate(sum * 0.25)) * pixel_brightness;
}

// Smooth lines: what DLSS converges to on a still screen, without its history. DLSS averages each pixel over the area of
// one jittered render pixel across frames; this averages a 4x4 grid over that area (at least 1.25 output pixels) in one
// frame, so stair steps on thin slanted lines in the screen texture are smoothed instead of shown texel-sharp.
float3 sample_display_smooth(uint slot, float2 uv, float2 dx, float2 dy)
{
    float2 width = max(1.0 / map_per_output, 1.25) * line_width;
    // Soft-edged (flags bit 7): Gaussian weights (sigma 0.4 of the width) over twice the area instead of a box. A box's
    // hard edges let through fine detail that flickers as the view moves; a Gaussian passes almost none of it.
    // At least a rotated 4x4 grid (16 distinct coverage levels for near-horizontal and near-vertical lines), more taps
    // where the area holds many texels.
    bool soft = (flags & 128) != 0;
    float spread = soft ? 2.0 : 1.0;
    float2 fx = dx * width.x * spread, fy = dy * width.y * spread;
    return decode(slot, saturate(sample_area(slot, uv, fx, fy, (flags & 512) ? max(taps_for(slot, fx, fy), 4) : 4, soft))) * pixel_brightness;
}

uint map_slot(float4 m)
{
    return m.w > 0.5 && m.w < slot_count + 0.5 ? uint(m.w + 0.5) - 1 : slot_count;
}

[numthreads(64, 1, 1)]
void zero(uint3 id : SV_DispatchThreadID)
{
    for (uint i = id.x; i < sum_banks * slot_count * terms; i += 64) sums.Store2(i * 8, 0);
    for (uint j = id.x; j < slot_count * params_per_slot; j += 64) params[j] = 0;
    for (uint c = id.x; c < 2 * slot_count * bounds_cells * bounds_cells; c += 64) edge_bounds.Store4(c * 16, uint4(0xffffffff, 0xffffffff, 0, 0));
}

// A group of an indirect dispatch, work_row to a row: the listed tile (or output block) instead. Past the end of the list:
// outside of everything.
static const uint work_list = 16, work_row = 64;
uint2 tile_count() { return (map_size + 7) / 8; }
void listed(uint bit, uint counter, uint list, inout uint3 id, inout uint3 group)
{
    if (!(flags & bit)) return;
    const uint2 within = id.xy - group.xy * 8;
    const uint i = group.y * work_row + group.x;
    const uint at = i < work.Load(counter) ? work.Load(list + i * 4) : 0xffffffff;
    group.xy = uint2(at & 0xffff, at >> 16);
    id.xy = group.xy * 8 + within;
}
void listed_tile(inout uint3 id, inout uint3 group) { listed(1u << 24, 8, work_list, id, group); }
void listed_block(inout uint3 id, inout uint3 group) { const uint2 t = tile_count(); listed(1u << 25, 12, work_list + t.x * t.y * 4, id, group); }

static const uint tile_bits = 511; // in `tiles`: what the last call found there (a slot + 1, and whole_tile)
uint layer_bit() { return 1u << (16 + layer); } // and whether this view's last call found something there
static const uint whole_tile = 256; // in `tiles`: every render pixel of the tile is on a screen, with nothing in front of it

uint bounds_address(uint slot, int2 cell) { return (slot * bounds_cells * bounds_cells + cell.y * bounds_cells + cell.x) * 16; }

// Learnt extent (umin, vmin, umax, vmax) of the screen in one texture cell; false if nothing was seen there.
bool cell_bounds(uint slot, int2 cell, out float4 b)
{
    b = 0;
    if (any(cell < 0) || any(cell >= int(bounds_cells))) return false;
    uint4 r = edge_bounds.Load4(bounds_address(slot, cell)), s = edge_bounds.Load4(bounds_bytes + bounds_address(slot, cell));
    r = uint4(min(r.xy, s.xy), max(r.zw, s.zw)); // both halves
    b = float4(r) / bounds_scale;
    return r.x <= r.z && r.y <= r.w;
}

groupshared uint tile_slot;
groupshared uint tile_open; // the tile has a render pixel that shows no screen (or one with something in front of it)

// detail: pooled products of neighbour differences (screen x, scene y): xx, yy, xy (fine detail only, see solve).
void accumulate(uint slot, uint2 group, float3 x, float3 y, float3 detail)
{
    uint base = ((group.x + group.y * 5) % sum_banks * slot_count + slot) * terms * 8;
    uint count = WaveActiveCountBits(true);
    float3 sx = WaveActiveSum(x), sy = WaveActiveSum(y), sxx = WaveActiveSum(x * x), sxy = WaveActiveSum(x * y), syy = WaveActiveSum(y * y);
    float3 sd = WaveActiveSum(float3(detail.x, detail.y, max(detail.z, 0))), sd_negative = WaveActiveSum(max(-detail.z, 0));
    if (WaveIsFirstLane())
    {
        add_count(base, count);
        float values[19] = { sx.r, sx.g, sx.b, sy.r, sy.g, sy.b, sxx.r, sxx.g, sxx.b, sxy.r, sxy.g, sxy.b, syy.r / 1024, syy.g / 1024, syy.b / 1024, // y*y scaled: fixed point headroom
            sd.x, sd.y / 1024, sd.z, sd_negative.x };
        [unroll] for (uint i = 0; i < 19; ++i)
            add_to_sum(base + (i + 1) * 8, max(values[i], 0.0) * fixed_scale);
    }
}

// Occlusion check: something drawn after a screen in front of it (a sidestick, a hand, the yoke) is closer to the camera
// in the sim's final depth buffer than the screen surface the map recorded there. Compared as 1 / distance (reversed depth
// is about that already; for standard depth 1 - depth is), with 1.5 % slack: the map keeps depth at half precision, and
// a screen's cover glass or a decal on it sits only millimetres in front.
bool occluded(int2 p, float screen_depth)
{
    float depth = scene_depth.Load(int4(p, 0, 0));
    bool reversed = (flags & 32768) != 0;
    float scene_near = reversed ? depth : 1 - depth, screen_near = reversed ? screen_depth : 1 - screen_depth;
    return scene_near > screen_near * 1.015 + 1e-6;
}

// The map at render pixel p. With the occlusion check, a screen pixel with something in front of it reads as no screen,
// marked by z = -1.
float4 load_map(int2 p)
{
    if (any(p < 0) || any(p >= int2(map_size))) return 0;
    float4 m = map.Load(int4(p, layer, 0));
    if ((flags & 16384) && m.w > 0.5 && occluded(p, m.z)) return float4(0, 0, -1, 0);
    return m;
}

// Distance in output pixels from texture coordinates uv (per-pixel gradients dx, dy) to the nearest learnt edge of the
// screen's picture in its texture (a cell side with nothing beyond it), positive inside, and the direction on the
// monitor towards that edge. false: no learnt edges around, or no gradients (a band pointing at one texel).
bool edge_distance(uint slot, float2 uv, float2 dx, float2 dy, out float d, out float2 toward)
{
    d = 1e9; toward = 0;
    if (length(dx) + length(dy) < 1e-7) return false;
    int2 cell = int2(floor(saturate(uv) * bounds_cells - 1e-4));
    float4 b;
    bool found = cell_bounds(slot, cell, b);
    static const int2 sides[4] = { int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1) };
    // Past the edge: measure from the neighbouring cell with screen in it.
    [unroll] for (uint k = 0; k < 4; ++k)
        if (!found && cell_bounds(slot, cell + sides[k], b)) { found = true; cell += sides[k]; }
    if (!found) return false;
    float2 gu = float2(dx.x, dy.x), gv = float2(dx.y, dy.y); // change of u and v per output pixel along x and y
    float su = max(length(gu), 1e-9), sv = max(length(gv), 1e-9);
    // A small, distant screen: its cells are only a pixel or two on the monitor, too few samples land in each for an
    // edge to be learnt reliably. Leave its edges to the usual handling.
    if (min(1.0 / bounds_cells / su, 1.0 / bounds_cells / sv) < 3) return false;
    float4 unused;
    float e;
    if (!cell_bounds(slot, cell + sides[0], unused)) { e = (uv.x - b.x) / su; if (e < d) { d = e; toward = -gu / su; } }
    if (!cell_bounds(slot, cell + sides[1], unused)) { e = (b.z - uv.x) / su; if (e < d) { d = e; toward = gu / su; } }
    if (!cell_bounds(slot, cell + sides[2], unused)) { e = (uv.y - b.y) / sv; if (e < d) { d = e; toward = -gv / sv; } }
    if (!cell_bounds(slot, cell + sides[3], unused)) { e = (b.w - uv.y) / sv; if (e < d) { d = e; toward = gv / sv; } }
    return true;
}

// Share of the output pixel at map position `location` (texture coordinates uv) that lies on the screen, from the
// learnt edges. Only where the screen really ends on the monitor: the picture can also end at a UV seam inside one
// screen mesh (e.g. the FSS E-Jets' bezel band), where the screen goes on beyond it (the seam handling blends those).
// -1: unknown (no learnt edges around).
float edge_coverage(uint slot, float2 uv, float2 dx, float2 dy, float2 location, bool mixed)
{
    float d;
    float2 toward;
    if (!edge_distance(slot, uv, dx, dy, d, toward)) return -1;
    // A pixel partly off the screen on the monitor lies within about a render pixel of where the screen ends. No learnt
    // edge that close: the screen's end isn't one in its texture (several screens share one texture, e.g. the A220, A340
    // and A380 displays, and the texture beyond this one's edge belongs to another): leave the pixel to the usual handling.
    if (mixed && d > 1 / min(map_per_output.x, map_per_output.y) + 0.5) return -1;
    if (d > 1.5) return 1;
    // One render pixel past the edge on the monitor: still this screen there means a seam, not its end; another
    // screen there means two textures meet within one display (e.g. the E-Jet PFD's halves): no gap to blend into.
    float2 probe = location + toward * (max(d, 0) * map_per_output + 1.0);
    if (map_slot(load_map(int2(round(probe)))) < slot_count) return 1;
    return saturate(0.5 + d);
}


// Finds the tiles of render pixels that hold screens: those are all that the passes after it look at. Tiles that held one in
// the call before, or in this view's call before (VR), are listed too: what the passes keep per render pixel is emptied there.
// And a slot that took another texture gets its meshes' brightness this frame, which the fit pass reads the texture against:
// read while the fit pass itself was still filling it (until 1.1.0), what came out of a swap frame's fit was a matter of timing.
groupshared uint tile_found;
[numthreads(8, 8, 1)]
void find(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint index : SV_GroupIndex)
{
    if (index == 0) tile_found = 0;
    GroupMemoryBarrierWithGroupSync();
    const int2 p = int2(id.xy);
    const bool held = all(id.xy < map_size) && map_slot(map.Load(int4(p, layer, 0))) < slot_count;
    if (held) InterlockedOr(tile_found, 1);
    if (bounds_reset)
    {
        // The pixels the fit pass takes.
        const float4 m = held ? load_map(p) : 0;
        const uint slot = map_slot(m);
        const float level = map_level(m);
        bool counted = slot < slot_count && ((bounds_reset >> slot) & 1) && level >= brightness_floor && isfinite(level) && all(isfinite(scene.Load(int3(p, 0)).rgb));
        if (counted)
        {
            const float4 r = load_map(p + int2(1, 0)), l = load_map(p - int2(1, 0));
            const float4 d = load_map(p + int2(0, 1)), u = load_map(p - int2(0, 1));
            counted = !one_spot(slot, map_slot(r) == slot ? r.xy - m.xy : map_slot(l) == slot ? m.xy - l.xy : 0,
                                      map_slot(d) == slot ? d.xy - m.xy : map_slot(u) == slot ? m.xy - u.xy : 0);
        }
        while (WaveActiveAnyTrue(counted))
            if (counted && slot == WaveReadLaneFirst(slot))
            {
                const uint brightest = asuint(WaveActiveMax(level));
                uint unused;
                if (WaveIsFirstLane()) edge_bounds.InterlockedMax(brightness_next + slot * 4, brightest, unused);
                counted = false;
            }
    }
    GroupMemoryBarrierWithGroupSync();
    if (index != 0 || any(group.xy >= tile_count())) return;
    const bool found = tile_found != 0;
    const uint before = tiles[group.xy];
    if (!found && !(before & (tile_bits | layer_bit()))) return;
    tiles[group.xy] = found ? before | layer_bit() : before & ~(tile_bits | layer_bit()); // the fit pass writes the rest
    uint at;
    work.InterlockedAdd(0, 1, at);
    work.Store(work_list + at * 4, group.x | group.y << 16);
}

// The 8x8 blocks of the output whose pixels can meet such a tile (see the composite's first lines), one thread each.
[numthreads(8, 8, 1)]
void find_output(uint3 id : SV_DispatchThreadID)
{
    const uint2 first = id.xy * 8;
    if (any(first >= output_size)) return;
    const uint2 last = min(first + 7, output_size - 1);
    const int2 low = max(int2(floor((float2(first) + 0.5) * map_per_output - 0.5 + jitter)), 0);
    const int2 high = min(int2(floor((float2(last) + 0.5) * map_per_output - 0.5 + jitter)) + 1, int2(map_size) - 1);
    if (any(high < low)) return;
    bool any_screen = false;
    for (int y = low.y / 8; y <= high.y / 8 && !any_screen; ++y)
        for (int x = low.x / 8; x <= high.x / 8 && !any_screen; ++x)
            any_screen = (tiles[uint2(x, y)] & layer_bit()) != 0;
    if (!any_screen) return;
    uint at;
    work.InterlockedAdd(4, 1, at);
    const uint2 t = tile_count();
    work.Store(work_list + t.x * t.y * 4 + at * 4, id.x | id.y << 16);
}

[numthreads(1, 1, 1)]
void arguments(uint3 id : SV_DispatchThreadID)
{
    const uint2 n = work.Load2(0);
    work.Store4(0, uint4(0, 0, n)); // the counters empty for the next call
    work_arguments.Store3(0, uint3(min(n.x, work_row), (n.x + work_row - 1) / work_row, 1));
    work_arguments.Store3(16, uint3(min(n.y, work_row), (n.y + work_row - 1) / work_row, 1));
}

[numthreads(8, 8, 1)]
void fit(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint index : SV_GroupIndex)
{
    listed_tile(id, group);
    sim_sampling = true;
    if (index == 0) { tile_slot = 0xffffffff; tile_open = 0; }
    GroupMemoryBarrierWithGroupSync();
    int2 p = int2(id.xy);
    float4 m = load_map(p);
    uint slot = map_slot(m);
    // The tile is flagged for what the map holds, also where something is in front of the screen (z = -1): the clear pass
    // empties flagged tiles only. A screen left in the map under a hand or the yoke counted as screen once they moved apart:
    // drawn for a frame where it no longer was, and matched against what the sim showed there, which put the screen's
    // brightness off for several frames.
    const uint held = m.z < 0 ? map_slot(map.Load(int4(p, layer, 0))) : slot;
    if (held < slot_count) InterlockedMin(tile_slot, held);
    if (slot >= slot_count) InterlockedOr(tile_open, 1);

    bool active = slot < slot_count;
    bool outline = false;
    float3 x = 0, y = 0, detail = 0;
    if (active)
    {
        // UV footprint of this render pixel from neighbours on the same display.
        float4 r = load_map(p + int2(1, 0)), l = load_map(p - int2(1, 0));
        float4 d = load_map(p + int2(0, 1)), u = load_map(p - int2(0, 1));
        float2 dx = map_slot(r) == slot ? r.xy - m.xy : map_slot(l) == slot ? m.xy - l.xy : 0;
        float2 dy = map_slot(d) == slot ? d.xy - m.xy : map_slot(u) == slot ? m.xy - u.xy : 0;
        pixel_brightness = brightness_ratio(m, slot);
        x = sample_display(slot, m.xy, dx, dy);
        y = scene.Load(int3(p, 0)).rgb;
        // Parts of the mesh that show one spot of the texture (see one_spot) carry no picture of it: the composite leaves
        // them to the upscaler, and what the sim shows there would only drag the brightness match down.
        active = all(isfinite(y)) && !one_spot(slot, dx, dy);
        y = clamp(y, 0, scene_max);
        // Fine detail: differences to the right and lower neighbour on the same display. Sun glare and other smooth
        // light on the glass hardly changes these, so dark screens with thin symbols still score well in the sun.
        [unroll] for (uint k = 0; k < 2; ++k)
        {
            float4 n = k ? d : r;
            int2 np = p + int2(1 - k, k);
            if (map_slot(n) != slot) continue;
            float3 hy = clamp(scene.Load(int3(np, 0)).rgb, 0, scene_max) - y;
            float3 hx = sample_display(slot, n.xy, dx, dy) - x;
            if (all(isfinite(hy))) detail += float3(dot(hx, hx), dot(hy, hy), dot(hx, hy));
            outline = outline || abs(dot(hx, luma)) > 0.02;
        }
        // Next to a symbol's outline the remainder below is mostly how differently the sim and this pass sample the
        // texture there, and that changes with the jitter every frame. Glass effects (dirt, glare, reflections) change
        // slowly across a screen: the composite takes them from the pixels around, not from outlines.
        [unroll] for (uint k2 = 0; k2 < 2; ++k2)
        {
            float4 n = k2 ? u : l;
            if (map_slot(n) == slot) outline = outline || abs(dot(sample_display(slot, n.xy, dx, dy) - x, luma)) > 0.02;
        }
    }
    GroupMemoryBarrierWithGroupSync();

    // Per-pixel remainder against last frame's gain (glass layer: dirt, glare, reflections, shadows). That gain was fitted
    // with the brightness reference then: rescaled to this call's, as the solve pass does (in VR the eyes can see
    // different meshes of one screen texture, so the reference changes with every call).
    // A slot that just took another texture has the old texture's gain: no remainder from it this frame. Tagged (+128) so
    // the glass layer of these pixels stays last frame's: the glass in front of the screen didn't change with the texture,
    // and without it the screen's background dropped to the plain offset for a frame (iniBuilds A380: a flash at each swap).
    // The same on the frame after, when the new texture's first fit wasn't used: there's no gain yet, and the solve pass's
    // fit comes after this one, so the screen is back this frame with no remainder to show its glass.
    bool swapped_slot = active && ((bounds_reset & (1u << slot)) || params[slot * params_per_slot].w == 0);
    float4 gain = active && !swapped_slot ? params[slot * params_per_slot] : 0;
    if (active)
    {
        float reference = asfloat(edge_bounds.Load(brightness_base + slot * 4)), fitted = asfloat(edge_bounds.Load(brightness_fitted + slot * 4));
        if (reference > 0 && fitted > 0) gain.rgb *= reference / fitted;
    }
    if (all(p < int2(map_size))) residual[p] = swapped_slot ? float4(0, 0, 0, slot + 1 + 128) : active && gain.w > 0 ? float4(y - gain.rgb * x, slot + 1 + (outline ? 64 : 0)) : 0;
    if ((flags & 65536) && all(p < int2(map_size))) fit_input[p] = active ? float4(x, slot + 1) : 0;
    if (index == 0 && all(group.xy < (map_size + 7) / 8)) tiles[group.xy] = (tiles[group.xy] & ~(tile_bits | layer_bit())) | (tile_slot < slot_count ? tile_slot + 1 + (tile_open ? 0 : whole_tile) + layer_bit() : 0);
    // Diagnostics: screen pixels in the map at this call (the GPU's view: were this frame's screens drawn before it?).
    uint screen_pixels = WaveActiveCountBits(slot < slot_count && all(p < int2(map_size)));
    if (WaveIsFirstLane() && screen_pixels) { uint unused; edge_bounds.InterlockedAdd(diag_base + (diag_index & 63) * 4, screen_pixels, unused); }
    uint occluded_pixels = WaveActiveCountBits(m.z < 0 && all(p < int2(map_size))); // see load_map
    if (WaveIsFirstLane() && occluded_pixels) { uint unused; edge_bounds.InterlockedAdd(occluded_base + (diag_index & 63) * 4, occluded_pixels, unused); }

    // Stable screen edges: widen the bounds of the texture cell this render pixel sampled (one set of atomics per cell
    // and wave). With the camera jitter the samples move every frame, so the bounds close in on the screen's real edge.
    if (flags & 256)
    {
        bool pending = slot < slot_count;
        uint key = pending ? slot * bounds_cells * bounds_cells + uint(clamp(m.y, 0, 1) * bounds_cells - 1e-4) * bounds_cells + uint(clamp(m.x, 0, 1) * bounds_cells - 1e-4) : 0;
        uint2 q = uint2(saturate(m.xy) * bounds_scale + 0.5);
        while (WaveActiveAnyTrue(pending))
        {
            if (pending)
            {
                uint first = WaveReadLaneFirst(key);
                if (key == first)
                {
                    uint2 low = WaveActiveMin(q), high = WaveActiveMax(q);
                    if (WaveIsFirstLane())
                    {
                        uint address = key * 16 + bounds_half(diag_index) * bounds_bytes, unused;
                        edge_bounds.InterlockedMin(address, low.x, unused);
                        edge_bounds.InterlockedMin(address + 4, low.y, unused);
                        edge_bounds.InterlockedMax(address + 8, high.x, unused);
                        edge_bounds.InterlockedMax(address + 12, high.y, unused);
                    }
                    pending = false;
                }
            }
        }
    }

    // Waterfall: each pass handles the lanes of one display slot.
    bool done = !active;
    while (WaveActiveAnyTrue(!done))
    {
        if (!done)
        {
            uint first = WaveReadLaneFirst(slot);
            if (slot == first)
            {
                accumulate(slot, group.xy, x, y / scene_unit, detail / float3(1, scene_unit * scene_unit, scene_unit));
                // The slot's brightest mesh this frame: the next frame's brightness reference.
                float level = map_level(m);
                float brightest = WaveActiveMax(level >= brightness_floor && isfinite(level) ? level : 0);
                float dimmest_inverse = WaveActiveMax(level >= brightness_floor && isfinite(level) ? 1 / level : 0);
                if (WaveIsFirstLane() && brightest > 0)
                {
                    uint unused;
                    edge_bounds.InterlockedMax(brightness_next + slot * 4, asuint(brightest), unused);
                    edge_bounds.InterlockedMax(brightness_dimmest + slot * 4, asuint(dimmest_inverse), unused);
                }
                done = true;
            }
        }
    }
}

// Painted screens: their readouts are lit, not only emissive (the sun and the shadows across the Fenix A320's FCU),
// so the light changes across a readout, and with it the colour (whiter in the sun). The light this frame around
// `location` (render pixels), per channel: the slope of the sim's picture against the brightness match over the 8x8
// render pixels around `cell` (Gaussian weighted least squares; the intercept is glass, added light such as glare).
// Where the readout has little contrast around, the ratio of the two above the slot's black level instead, and with
// little lit around either, 1. The glass layer is then what the light doesn't explain. around: false if none of this
// readout's remainder is around (it wasn't drawn last frame).
float3 painted_light(uint slot, int2 cell, float2 location, out bool around)
{
    float4 gain = params[slot * params_per_slot], offset = params[slot * params_per_slot + 1];
    float3 sm = 0, sy = 0, smm = 0, smy = 0;
    float sw = 0;
    [loop] for (int j = 0; j < 64; ++j)
    {
        int2 q = cell + int2(j % 8 - 3, j / 8 - 3);
        if (any(q < 0) || any(q >= int2(map_size))) continue;
        float4 rv = residual[q];
        if ((uint(rv.w + 0.5) & 63) != slot + 1) continue;
        float3 y = scene.Load(int3(q, 0)).rgb;
        if (!all(isfinite(y))) continue;
        float3 model = y - rv.rgb; // the brightness match there
        float2 t = float2(q) - location;
        float w = exp(-dot(t, t) / (2 * 1.7 * 1.7));
        sw += w; sm += w * model; sy += w * y; smm += w * model * model; smy += w * model * y;
    }
    around = sw > 1e-3;
    if (!around) return 1;
    float3 mean_m = sm / sw, mean_y = sy / sw;
    float3 variance = max(smm / sw - mean_m * mean_m, 0), covariance = smy / sw - mean_m * mean_y;
    float3 prior = 0.02 * gain.rgb * gain.rgb; // a readout 2 % lit around, at light 1
    float3 ratio = (smy / sw - offset.rgb * mean_m + prior) / (smm / sw + prior);
    return clamp((covariance + prior * ratio) / (variance + prior), 0.1, 10);
}

// Glass layer around a render pixel: Gaussian average (sigma 1.7 render pixels) of the remainder over the 8x8 render
// pixels around `location`, from any screen's pixels (the glass is one sheet, also where two screen textures meet) and
// not at symbol outlines; there only if hardly anything else is around (text in a small box). spread: its local
// standard deviation. False: no screen pixels around.
// painted_tag (slot + 1, 0 for none): that painted readout's remainder counts less the part its light explains.
bool glass_around(float2 location, uint painted_tag, float3 light, out float3 glass, out float3 spread, out float outline_share)
{
    float3 smooth = 0, m2 = 0, outline_sum = 0, outline_m2 = 0;
    float smooth_weight = 0, outline_weight = 0;
    int2 centre = int2(floor(location));
    [loop] for (int j = 0; j < 64; ++j)
    {
        int2 q = centre + int2(j % 8 - 3, j / 8 - 3);
        if (any(q < 0) || any(q >= int2(map_size))) continue;
        float4 rv = residual[q];
        uint tag = uint(rv.w + 0.5);
        if ((tag & 63) == 0 || (tag & 128)) continue;
        float2 t = float2(q) - location;
        float w = exp(-dot(t, t) / (2 * 1.7 * 1.7));
        if (painted_tag != 0 && (tag & 63) == painted_tag)
        {
            float3 y = scene.Load(int3(q, 0)).rgb;
            if (all(isfinite(y))) rv.rgb -= (light - 1) * (y - rv.rgb);
        }
        if (tag & 64) { outline_weight += w; outline_sum += w * rv.rgb; outline_m2 += w * rv.rgb * rv.rgb; continue; }
        smooth += w * rv.rgb; m2 += w * rv.rgb * rv.rgb; smooth_weight += w;
    }
    outline_share = outline_weight / max(outline_weight + smooth_weight, 1e-6);
    if (smooth_weight < 0.5 && outline_weight > 0)
    {
        float extra = outline_weight * saturate(1 - 2 * smooth_weight);
        smooth += outline_sum * (extra / outline_weight); m2 += outline_m2 * (extra / outline_weight); smooth_weight += extra;
    }
    glass = smooth / max(smooth_weight, 1e-6);
    spread = sqrt(max(m2 / max(smooth_weight, 1e-6) - glass * glass, 0)) + 0.002;
    return smooth_weight > 1e-3;
}

// The glass layer's spread in one value: per channel 10 bits of its logarithm, 1/512 to 65536 (steps of 1.6 %).
uint pack_spread(float3 spread)
{
    uint3 v = uint3(saturate((log2(spread) + 9) / 25) * 1022 + 1.5);
    return v.x | v.y << 10 | v.z << 20;
}
float3 unpack_spread(uint v) { return exp2((float3(v & 1023, v >> 10 & 1023, v >> 20 & 1023) - 1) * (25.0 / 1022) - 9); }

// Steady glass: this frame's glass layer around each render pixel, blended into its average over the last few frames
// (a fifth per frame). The average may differ from this frame's by the local spread plus a
// quarter of the glass itself (the frame-to-frame wobble of the sim's glare); beyond that, the light really changed (or
// the view moved) and the average follows at once, so there are no trails.
static const float glass_blend = 0.2;
// Painted readouts: drawn for painted_hold frames after their content changed at a spot, then faded to the upscaler's
// picture over painted_fade frames (the upscaler has caught up by then: no trail of the old content).
static const float painted_hold = 24, painted_fade = 24;
float painted_value(uint slot, float2 uv, float2 gx, float2 gy)
{
    return dot(displays[NonUniformResourceIndex(slot)].SampleGrad(display_sampler, uv, gx, gy), 0.25);
}
// The painting at this render pixel's spot now against what was there last frame (at that spot: the same comparison
// when the view moves). A spot seen for the first time counts as unchanged: the sim's own picture until it changes.
void update_painted_history(uint2 p, uint3 h)
{
    if (flags & (1u << 22)) return; // a repeated upscaler call for the same frame: aged already
    if (!(flags & (1u << 23))) return; // no painted readout yet: the history isn't there
    const uint own = uint(residual[p].w + 0.5) & 63;
    if (own == 0 || !((painted_slots >> (own - 1)) & 1)) { painted_history[h] = 0; return; }
    const uint slot = own - 1;
    // The footprint from the neighbours on either side (at the readout's edge, the one on it), so that it doesn't change
    // from frame to frame as the jitter moves the edge: a different mip there would read as a change.
    float4 m = load_map(int2(p)), r = load_map(int2(p) + int2(1, 0)), l = load_map(int2(p) - int2(1, 0));
    float4 d = load_map(int2(p) + int2(0, 1)), u = load_map(int2(p) - int2(0, 1));
    const uint ms = map_slot(m);
    float2 gx = map_slot(r) == ms ? r.xy - m.xy : map_slot(l) == ms ? m.xy - l.xy : 0;
    float2 gy = map_slot(d) == ms ? d.xy - m.xy : map_slot(u) == ms ? m.xy - u.xy : 0;
    float2 here = saturate(m.xy + jitter.x * gx + jitter.y * gy);
    float4 old = painted_history[h];
    uint packed = uint(old.w * 65535 + 0.5), age = 255;
    if ((packed >> 8) == own) age = abs(painted_value(slot, old.xy, gx, gy) - old.z) > 0.02 ? 0 : min((packed & 255) + 1, 255);
    painted_history[h] = float4(here, painted_value(slot, here, gx, gy), float(age + 256 * own) / 65535);
}
// The same average as glass_around takes it, for the 8x8 render pixels of a group at once: the 15x15 pixels they take in
// are read once, summed over 8 in each row, and the sums over 8 rows (the Gaussian weight is a product of one for each).
groupshared uint2 near_residual[15][15];                      // the remainder and its tag as stored (half precision)
groupshared float4 row_smooth[15][8], row_outline[15][8];     // colour and weight
groupshared float3 row_smooth_m2[15][8], row_outline_m2[15][8];
static const float row_weight[8] = { 0.210747736, 0.500553135, 0.841128883, 1, 0.841128883, 0.500553135, 0.210747736, 0.062777027 }; // exp(-t * t / (2 * 1.7 * 1.7)), t = -3..4

bool glass_summed(uint2 at, out float3 glass, out float3 spread)
{
    float4 smooth_sum = 0, outline_sum = 0;
    float3 m2 = 0, outline_m2 = 0;
    [unroll] for (uint i = 0; i < 8; ++i)
    {
        const float w = row_weight[i];
        smooth_sum += w * row_smooth[at.y + i][at.x]; m2 += w * row_smooth_m2[at.y + i][at.x];
        outline_sum += w * row_outline[at.y + i][at.x]; outline_m2 += w * row_outline_m2[at.y + i][at.x];
    }
    if (smooth_sum.w < 0.5 && outline_sum.w > 0)
    {
        const float extra = outline_sum.w * saturate(1 - 2 * smooth_sum.w), share = extra / outline_sum.w;
        smooth_sum += float4(outline_sum.rgb * share, extra); m2 += outline_m2 * share;
    }
    glass = smooth_sum.rgb / max(smooth_sum.w, 1e-6);
    spread = sqrt(max(m2 / max(smooth_sum.w, 1e-6) - glass * glass, 0)) + 0.002;
    return smooth_sum.w > 1e-3;
}

[numthreads(8, 8, 1)]
void glass_filter(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint index : SV_GroupIndex)
{
    listed_tile(id, group);
    const bool screen = all(group.xy < tile_count()) && (tiles[group.xy] & tile_bits);
    const int2 corner = int2(group.xy * 8) - 3;
    if (screen)
        for (uint n = index; n < 225; n += 64)
        {
            const uint2 at = uint2(n % 15, n / 15);
            const int2 q = corner + int2(at);
            const float4 v = all(q >= 0) && all(q < int2(map_size)) ? residual[q] : 0;
            const uint4 halves = f32tof16(v);
            near_residual[at.y][at.x] = halves.xz | halves.yw << 16;
        }
    GroupMemoryBarrierWithGroupSync();
    if (screen)
        for (uint n = index; n < 120; n += 64)
        {
            const uint row = n / 8, column = n % 8;
            float4 smooth_sum = 0, outline_sum = 0;
            float3 smooth_m2 = 0, outline_m2 = 0;
            [unroll] for (uint i = 0; i < 8; ++i)
            {
                const uint2 packed = near_residual[row][column + i];
                const uint tag = uint(f16tof32(packed.y >> 16) + 0.5);
                if ((tag & 63) == 0 || (tag & 128)) continue;
                const float3 v = float3(f16tof32(packed.x), f16tof32(packed.x >> 16), f16tof32(packed.y));
                const float w = row_weight[i];
                if (tag & 64) { outline_sum += w * float4(v, 1); outline_m2 += w * v * v; }
                else { smooth_sum += w * float4(v, 1); smooth_m2 += w * v * v; }
            }
            row_smooth[row][column] = smooth_sum; row_smooth_m2[row][column] = smooth_m2;
            row_outline[row][column] = outline_sum; row_outline_m2[row][column] = outline_m2;
        }
    GroupMemoryBarrierWithGroupSync();
    if (any(id.xy >= map_size)) return;
    uint3 h = uint3(id.xy, layer);
    update_painted_history(id.xy, h);
    float3 now, spread;
    float outline_share;
    if (uint(residual[id.xy].w + 0.5) & 128) { glass_spread[id.xy] = 0; return; } // the slot just took another texture: the average stays
    // A painted readout's: its glass less the part its light explains here, as the composite draws it (see painted_light).
    uint own = uint(residual[id.xy].w + 0.5) & 63, painted_tag = 0;
    float3 light = 1;
    if (own != 0 && ((painted_slots >> (own - 1)) & 1))
    {
        bool around;
        light = painted_light(own - 1, int2(id.xy), float2(id.xy), around);
        painted_tag = around ? own : 0;
    }
    if (own == 0 || !(painted_tag ? glass_around(float2(id.xy), painted_tag, light, now, spread, outline_share) : glass_summed(id.xy % 8, now, spread))) { glass_history[h] = 0; glass_spread[id.xy] = 0; return; }
    glass_spread[id.xy] = own != 0 && ((painted_slots >> (own - 1)) & 1) ? 0 : pack_spread(spread); // a painted readout's depends on its light at the pixel drawn
    // The view moved (the pixel shows another spot of its screen than last frame, by more than a quarter of a render
    // pixel): start over, the average belongs elsewhere now.
    float4 m = load_map(int2(id.xy)), r = load_map(int2(id.xy) + int2(1, 0)), d = load_map(int2(id.xy) + int2(0, 1));
    float2 gx = map_slot(r) == map_slot(m) ? r.xy - m.xy : 0, gy = map_slot(d) == map_slot(m) ? d.xy - m.xy : 0;
    float step = max(length(gx), length(gy));
    // The map is drawn with this frame's camera jitter: the spot at the unjittered pixel position.
    float2 here = saturate(m.xy + jitter.x * gx + jitter.y * gy);
    float2 then = glass_history_uv[h];
    bool same_spot = step > 0 && length(here - then) < 0.25 * step;
    float4 old = glass_history[h];
    // A painted readout's light changes with the sun's (glare wobbles, the sim's sun moves) and its glass carries
    // that: the average follows beyond the local spread.
    float3 range = spread + (painted_tag != 0 ? 0 : 0.25) * abs(now) + 0.002;
    float3 value = old.w > 0 && same_spot && !(flags & 8192) ? lerp(clamp(old.rgb, now - range, now + range), now, glass_blend) : now;
    glass_history[h] = float4(value, 1);
    glass_history_uv[h] = here;
}

// The banks of sums added up into the first one, for the solve pass, and the others emptied (slot_count * terms threads).
[numthreads(64, 1, 1)]
void total(uint3 id : SV_DispatchThreadID)
{
#if COMPAT
    uint2 sum = 0;
    [unroll] for (uint i = 0; i < sum_banks; ++i) sum = sum_added(sum, sums.Load2((i * slot_count * terms + id.x) * 8));
    sums.Store2(id.x * 8, sum);
#else
    uint64_t sum = 0;
    [unroll] for (uint i = 0; i < sum_banks; ++i) sum += sums.Load<uint64_t>((i * slot_count * terms + id.x) * 8);
    sums.Store<uint64_t>(id.x * 8, sum);
#endif
    [unroll] for (uint j = 1; j < sum_banks; ++j) sums.Store2((j * slot_count * terms + id.x) * 8, 0);
}

[numthreads(slot_count, 1, 1)]
void solve(uint3 id : SV_DispatchThreadID)
{
    uint slot = id.x, base = slot * terms * 8;
#if COMPAT
    pair v[terms];
    [unroll] for (uint i = 0; i < terms; ++i)
    {
        v[i] = pair_of(sums.Load2(base + i * 8));
        sums.Store2(base + i * 8, 0);
    }
    v[0] = pair_scaled(v[0], fixed_scale); // a count
    [unroll] for (uint k = 4; k < terms; ++k) // the sim's picture in its own units (see scene_unit)
        if (k < 7 || (k >= 10 && k != 16)) v[k] = pair_scaled(v[k], (k >= 13 && k < 16) || k == 17 ? scene_unit * scene_unit : scene_unit);
#else
    double v[terms];
    [unroll] for (uint i = 0; i < terms; ++i)
    {
        uint64_t raw = sums.Load<uint64_t>(base + i * 8);
        v[i] = i == 0 ? double(raw) : double(raw) / fixed_scale;
        sums.Store<uint64_t>(base + i * 8, 0);
    }
    [unroll] for (uint k = 4; k < terms; ++k) // the sim's picture in its own units (see scene_unit)
        if (k < 7 || (k >= 10 && k != 16)) v[k] *= (k >= 13 && k < 16) || k == 17 ? scene_unit * scene_unit : scene_unit;
#endif
    float4 previous_a = params[slot * params_per_slot], previous_b = params[slot * params_per_slot + 1], previous_q = params[slot * params_per_slot + 2];
    // The screen texture is read times each mesh's brightness relative to the slot's reference: when the reference
    // changed since the stored match was fitted, the match is rescaled to it (the same picture, no jump).
    float reference = asfloat(edge_bounds.Load(brightness_base + slot * 4)), fitted = asfloat(edge_bounds.Load(brightness_fitted + slot * 4));
    // The slot took another screen texture (the sim recycles them): its brightness match belongs to the old one, and
    // the reference is still the old screen's brightest mesh (it follows a frame behind). So the new texture is read and
    // drawn against this frame's meshes (see brightness_ratio), whatever the old one's brightness: its fit is sound at once,
    // used if it matches well (see `fresh` below). The sim swaps some screens' textures every few seconds, and the iniBuilds
    // A380's go between meshes at 1, 360 and more: a frame from the upscaler at each swap showed as a flash.
    // A reference change over 16x on the same texture: leave the screen to the upscaler for this call and start over on the
    // next, with the new reference.
    bool swapped = bounds_reset & (1u << slot);
    float seen = asfloat(edge_bounds.Load(brightness_next + slot * 4));
    bool fresh = swapped && seen > 0;
    bool matched_pre_swap = previous_a.w > 0; // before the swap (its glass layer is there to keep, see the composite)
    // The slot's meshes this frame (read back for the log), and how often their brightness didn't explain the picture (below).
    float dimmest_inverse = asfloat(edge_bounds.Load(brightness_dimmest + slot * 4));
    float4 levels = float4(reference, seen, dimmest_inverse > 0 ? 1 / dimmest_inverse : 0, swapped ? 0 : params[slot * params_per_slot + 4].w);
    params[slot * params_per_slot + 4] = levels;
    bool reference_jump = !swapped && reference > 0 && fitted > 0 && (reference > 16 * fitted || 16 * reference < fitted);
    if ((swapped && !fresh) || reference_jump)
    {
        // The same screen with its brightness knob turned far (A400M glareshield displays: over 16x): the gain to hold stays
        // valid at the new reference, so it comes back like any dropped screen, not as one that never matched.
        float4 kept = params[slot * params_per_slot + 3];
        bool matched = reference_jump && previous_a.w != 0 && any(kept.yzw > 0);
        if (matched)
        {
            kept.yzw *= reference / fitted;
            params[slot * params_per_slot + 3] = kept;
            params[slot * params_per_slot + 2] = float4(previous_q.xyz, 0);
        }
        params[slot * params_per_slot] = float4(0, 0, 0, matched ? -1 : 0);
        edge_bounds.Store(brightness_fitted + slot * 4, 0);
        return;
    }
    if (fresh) { previous_a = 0; fitted = 0; reference = seen; }
    float4 previous_detail = params[slot * params_per_slot + 3];
    if (reference > 0 && fitted > 0 && reference != fitted)
    {
        previous_a.rgb *= reference / fitted;
        previous_detail.yzw *= reference / fitted;
        params[slot * params_per_slot + 3] = previous_detail;
    }
    if (reference > 0) edge_bounds.Store(brightness_fitted + slot * 4, asuint(reference));
    if (flags & 1) previous_a.w = 0;
#if COMPAT
    real n = pair_value(v[0]);
#else
    real n = v[0];
#endif
    if (n < 64) { params[slot * params_per_slot] = previous_a; return; }
    // Per channel: scene = gain * screen + offset (least squares).
    real mx[3], my[3], variance[3], covariance[3], pooled_variance = 0, pooled_covariance = 0, pooled_scene_variance = 0;
    [unroll] for (uint c = 0; c < 3; ++c)
    {
#if COMPAT
        mx[c] = pair_value(pair_divided(v[1 + c], v[0])); my[c] = pair_value(pair_divided(v[4 + c], v[0]));
        variance[c] = pair_centred(v[7 + c], v[1 + c], v[1 + c], v[0]); covariance[c] = pair_centred(v[10 + c], v[1 + c], v[4 + c], v[0]);
        pooled_variance += variance[c]; pooled_covariance += covariance[c]; pooled_scene_variance += max(pair_centred(pair_scaled(v[13 + c], 1024), v[4 + c], v[4 + c], v[0]), 0.0);
#else
        mx[c] = v[1 + c] / n; my[c] = v[4 + c] / n;
        variance[c] = v[7 + c] / n - mx[c] * mx[c]; covariance[c] = v[10 + c] / n - mx[c] * my[c];
        pooled_variance += variance[c]; pooled_covariance += covariance[c]; pooled_scene_variance += max(v[13 + c] * 1024 / n - my[c] * my[c], 0.0);
#endif
    }
    // No contrast in the part of the screen's texture in view (e.g. only the blank side of the A380 EFB, at the edge of
    // the view): nothing to learn the brightness from. A screen already matched keeps its match; one never matched stays
    // with the upscaler (see below).
    if (pooled_variance <= 3e-6 && previous_a.w > 0) { params[slot * params_per_slot] = previous_a; return; }
    // A painted screen in that case has no score (-1): its painting read in colour while the sim holds it in alpha only
    // (until the readbacks tell), or a readout still blank. Its first picture starts its score afresh (see q below).
    bool painted_slot = ((painted_slots >> slot) & 1) != 0;
    if (pooled_variance <= 3e-6 && painted_slot)
    {
        params[slot * params_per_slot] = float4(previous_a.rgb, -1);
        params[slot * params_per_slot + 2] = float4(previous_q.xyz, -1);
        return;
    }
    float3 a, b;
    float fitted_gain = 0;
    [unroll] for (uint c = 0; c < 3; ++c)
        if (variance[c] > 1e-6) fitted_gain = max(fitted_gain, float(max(covariance[c] / variance[c], 0.0)));
    [unroll] for (uint c = 0; c < 3; ++c)
    {
        a[c] = variance[c] > 1e-6 ? float(max(covariance[c] / variance[c], 0.0)) : (mx[c] > 1e-4 ? float(my[c] / mx[c]) : 0);
        // A channel the texture barely has (e.g. green on red digits): the scene's level over a texture level near zero
        // is no gain (it's glare on the glass) and turned any trace of that channel bright (the A2A Comanche's red radio
        // digits came out yellow at a green gain of 13000). At most twice the largest gain fitted on real contrast.
        if (variance[c] <= 1e-6 && fitted_gain > 0) a[c] = min(a[c], 2 * fitted_gain);
        b[c] = float(my[c] - a[c] * mx[c]);
    }
    // Fit quality: how much of the scene's variation on the screen the screen texture explains (r squared, all
    // channels pooled). Healthy screens score about 0.3 to 1 (glare on the glass lowers it), a picture the texture
    // doesn't hold below 0.1: if the sim shows something the texture doesn't (e.g. a tablet
    // whose picture is drawn differently), redrawing the texture would show wrong colours, so that screen is left to
    // the upscaler. A screen texture with no contrast (blank, or a tablet whose picture isn't in it) has no moving
    // content to keep sharp, so it is left to the upscaler too.
    real quality = pooled_variance > 3e-6 && pooled_scene_variance > 1e-9 && pooled_covariance > 0
        ? pooled_covariance * pooled_covariance / (pooled_variance * pooled_scene_variance) : 0.0;
    // The same on fine detail only. Sun glare across a mostly dark screen dwarfs its thin symbols and drags the score
    // above down, but barely touches the detail; a picture the texture doesn't hold still scores low on both.
    // Experimental (dark screen fix): it can also let through a screen whose picture the sim draws differently
    // (reported for the iFly 737 EFB), so it is off by default.
#if COMPAT
    real detail_xx = pair_value(v[16]), detail_yy = pair_value(v[17]) * 1024, detail_xy = pair_value(pair_less(v[18], v[19]));
#else
    real detail_xx = v[16], detail_yy = v[17] * 1024, detail_xy = v[18] - v[19];
#endif
    real detail_quality = pooled_variance > 3e-6 && detail_xx > 0 && detail_yy > 0 && detail_xy > 0
        ? detail_xy * detail_xy / (detail_xx * detail_yy) : 0.0;
    // A swap frame's fit is one frame's, and the reference new: with meshes at several brightnesses it is only used if it
    // matches well. With one brightness (a screen on
    // one mesh, like the Fenix A320's displays) every pixel reads the same ratio either way, so the fit is as sound as any, and
    // for a screen matched before the swap the usual threshold applies: the Fenix swaps its displays' textures several times
    // a minute, and in the sun they score 0.2 to 0.5, so each such swap was left to the upscaler for a frame. The composite
    // still leaves it any pixel without last frame's glass layer. Painted screens keep the stricter test: their light comes
    // from this frame's remainder, which a swap frame doesn't have.
    bool one_level = dimmest_inverse > 0 && seen * dimmest_inverse < 1.01;
    if (fresh && quality <= (one_level && matched_pre_swap && !painted_slot ? 0.15 : 0.5))
    {
        params[slot * params_per_slot] = 0;
        edge_bounds.Store(brightness_fitted + slot * 4, 0);
        return;
    }
    if (flags & 16) quality = max(quality, detail_quality);
    // Painted screens are scored per channel. Their material tints their picture (grey in all three channels when it is
    // held in alpha only), and one gain for all channels explains at most (sum g)^2 / (3 sum g^2) of even a perfect match:
    // about 0.55 for the Fenix A320's amber readouts, which sat at the thresholds below in any light. This is the share of
    // the scene's variation the three channels' own fits explain (the fit drawn is per channel too).
    if (painted_slot)
    {
        real explained = 0;
        [unroll] for (uint c = 0; c < 3; ++c)
            if (variance[c] > 1e-6 && covariance[c] > 0) explained += covariance[c] * covariance[c] / variance[c];
        real per_channel = pooled_variance > 3e-6 && pooled_scene_variance > 1e-9 ? min(explained / pooled_scene_variance, 1.0) : 0.0;
        quality = (flags & 16) ? max(per_channel, detail_quality) : per_channel;
    }
    // Meshes of one texture far apart in brightness and no match: their brightness doesn't explain the picture (A400M: the
    // pedestal readouts share the glareshield's texture but not its knob, and when they come into view the glareshield and
    // radio pixels are read far too dark). Counted here; from a few frames on, each mesh gets a match of its own (see
    // separate_matches in the C++).
    if (seen * dimmest_inverse >= 4 && pooled_variance > 3e-6 && quality < 0.35)
    {
        levels.w += 1;
        params[slot * params_per_slot + 4] = levels;
    }
    float w = previous_a.w > 0 ? smoothing : 1;
    float q = previous_a.w != 0 && previous_q.w >= 0 ? lerp(previous_q.w, float(quality), smoothing) : float(quality);
    float dq = previous_a.w != 0 ? lerp(previous_detail.x, float(detail_quality), smoothing) : float(detail_quality);
    // A screen that matched well and now scores low is held: dark panels and things the texture doesn't hold (A2A Legacy
    // radios, A400M glareshield, a lit LED) are mostly glow, and a fit to that gives a wrong gain, so the last good gain
    // stays and only the offset follows the sim. Never brighter on average than the sim's picture, so a screen switched
    // off goes dark with it. Below 0.08 the sim shows another picture, unless the texture is nearly blank at that gain
    // (its picture would be a small part of what the sim shows there, as when the A400M's digits blink off): then the score
    // means nothing. Otherwise back to the upscaler after about 2 seconds of that (a moment's dip while the camera moves
    // isn't another picture). A dropped screen that matched well before comes back at 0.15, with that gain: such a screen
    // rarely scores more. A screen that never matched well still needs the whole picture to match (the iFly EFB scores under
    // 0.1). From 0.35 down the fit gives way to the held gain gradually: the A2A Legacy's radios sit right at 0.25, and a hard
    // limit there switched between the two gains every few frames, which showed as flicker.
    // A screen that never matched well, as light on its glass hides most of its contrast, but whose fine detail is clearly the
    // sim's (detail quality over 0.8 while it was drawn; the Fenix A320's upper ECAM, mostly black with thin text: 0.2 to 0.25
    // of the picture explained while it's large in the view, detail 0.93 to 0.95): zoomed out, its text gets thin and the score
    // falls under 0.1, but the detail score stays at 0.5 to 0.85. Held like the others with its gain from before, kept as
    // negative values, from 0.2 down only and as long as the detail still is the sim's. Only where the screen's meshes
    // have one brightness: with several the score means less.
    float3 good_gain = previous_a.w != 0 ? previous_detail.yzw : 0;
    bool by_detail = any(good_gain < 0);
    good_gain = abs(good_gain);
    bool matched_before = any(good_gain > 0) && !by_detail;
    float hold_from = by_detail ? 0.2 : 0.35, hold_full = by_detail ? 0.15 : 0.25;
    bool holding = !painted_slot && (previous_a.w > 0 || (previous_a.w < 0 && (q > 0.15 || (by_detail && dq > 0.5)))) && q < hold_from && (matched_before || by_detail);
    bool hold = holding && q <= hold_full;
    // The gain held follows the match slowly, in steps too small for one bad frame to matter: a knob can dim a screen without
    // changing its texture or its mesh's brightness (A2A Legacy radios), and a gain frozen from another knob position showed
    // the digits brighter at the lowest setting than at the highest. About a second to double or halve.
    if (holding && pooled_variance > 3e-6)
    {
        real weighted = 0;
        [unroll] for (uint c = 0; c < 3; ++c) weighted += good_gain[c] * variance[c];
        float held = float(weighted / pooled_variance);
        if (held > 0) good_gain *= exp(0.02 * log(clamp(float(pooled_covariance / pooled_variance) / held, 0.5, 2.0)));
    }
    if (holding)
        [unroll] for (uint c = 0; c < 3; ++c)
        {
            float held_gain = mx[c] > 1e-5 ? min(good_gain[c], max(float(my[c] / mx[c]), 0)) : good_gain[c];
            a[c] = lerp(a[c], held_gain, saturate((hold_from - q) / (hold_from - hold_full)));
            b[c] = float(my[c] - a[c] * mx[c]);
        }
    real held_variance = 0;
    [unroll] for (uint c = 0; c < 3; ++c) held_variance += good_gain[c] * good_gain[c] * variance[c];
    // Painted screens are not held: their light is the sun's as much as their own (the Fenix A320's FCU and clock), and a
    // gain kept from other light drew the digits far too dim or bright (in the sun the clock's gain went between about 1, 20
    // and 800 from one log line to the next: a shimmer), while a weak match there drew them dim with flickering edges. They
    // are drawn while they match, with a margin (it keeps a readout in changing light from
    // switching back and forth). Out of the sun they score 0.8 to 1, in it 0.01 to 0.7. Drawn only around a change of their
    // content (see painted_hold), and even in strong sun far better than the upscaler's trail of the old content, they match
    // from 0.05 until below 0.02: a painting that explains nothing of the sim's picture is left to the upscaler.
    bool matches = painted_slot ? q > (previous_a.w > 0 ? 0.02 : 0.05)
        : previous_a.w < 0 ? q > (matched_before ? 0.15 : 0.2) || (by_detail && hold && dq > 0.5)
        : q > 0.15 || (hold && (by_detail ? dq > 0.25 : q > 0.08 || held_variance < 0.1 * pooled_scene_variance));
    float low_calls = matches || previous_a.w <= 1 ? (matches ? 0 : 1) : previous_a.w;
    bool keep = matches || (hold && low_calls < 120);
    float3 gain = lerp(previous_a.rgb, a, w);
    // The gain to hold: from a strong match only (a brief 0.3 on a dark panel is mostly glow). The sim's gain is about the
    // same in all channels, so one the texture barely has (no blue in amber digits: that fit is noise) takes the others'.
    const bool strong = q > 0.5 && quality > 0.5;
    const bool detail_match = !strong && one_level && !painted_slot && !matched_before && q > 0.2 && quality > 0.2 && dq > 0.8 && detail_quality > 0.8;
    if (keep && (strong || detail_match))
    {
        real strongest = max(variance[0], max(variance[1], variance[2]));
        float strong_gain = 0, strong_channels = 0;
        [unroll] for (uint c = 0; c < 3; ++c)
            if (variance[c] > 0.05 * strongest) { strong_gain += gain[c]; strong_channels += 1; }
        strong_gain /= max(strong_channels, 1);
        [unroll] for (uint c = 0; c < 3; ++c) good_gain[c] = variance[c] > 0.05 * strongest ? gain[c] : strong_gain;
        by_detail = !strong;
    }
    // w: valid (1, or above: calls with a low match so far), rejected (-1)
    params[slot * params_per_slot] = float4(gain, keep ? 1 + (matches ? 0 : low_calls) : -1);
    params[slot * params_per_slot + 1] = float4(lerp(previous_b.rgb, b, w), float(n));
    params[slot * params_per_slot + 2] = float4(float3(mx[0], mx[1], mx[2]), q);
    params[slot * params_per_slot + 3] = float4(dq, by_detail ? -good_gain : good_gain);
}

bool tap(int2 p, out float4 value)
{
    value = load_map(p);
    return map_slot(value) < slot_count;
}

// Texture coordinates at `location` continued from map pixel q (value m) along the steps to its neighbours on the
// same side of any UV seam (the smaller step of each pair; a step longer than `limit` crosses a seam and is no step at
// all, e.g. from a bezel band pointing at one texel into the picture next to it), and the per-output-pixel gradients.
// Texture step from render pixel q (map value m) to its neighbour in direction dir on the same screen; long when there is
// none (another screen or nothing there).
float outer_step(int2 q, float4 m, int2 dir)
{
    float4 n = load_map(q + dir);
    return map_slot(n) == map_slot(m) ? length(n.xy - m.xy) : 1e3;
}

void continue_from(int2 q, float4 m, float2 location, float limit, out float2 uv, out float2 dx, out float2 dy)
{
    float4 r = load_map(q + int2(1, 0)), l = load_map(q - int2(1, 0)), down = load_map(q + int2(0, 1)), up = load_map(q - int2(0, 1));
    uint s = map_slot(m);
    float2 to_r = map_slot(r) == s ? r.xy - m.xy : 1e3, to_l = map_slot(l) == s ? m.xy - l.xy : 1e3;
    float2 to_d = map_slot(down) == s ? down.xy - m.xy : 1e3, to_u = map_slot(up) == s ? m.xy - up.xy : 1e3;
    float2 gx = length(to_r) <= length(to_l) ? to_r : to_l, gy = length(to_d) <= length(to_u) ? to_d : to_u;
    if (length(gx) > limit) gx = 0;
    if (length(gy) > limit) gy = 0;
    float2 o = location - float2(q);
    uv = m.xy + o.x * gx + o.y * gy;
    dx = gx * map_per_output.x;
    dy = gy * map_per_output.y;
}

// ---------------------------------------------------------------------------------------------------------------
// Temporal anti-aliasing (experimental). The game's own TAA leaves no trails on the screens: it keeps old frames only
// as long as they agree with the current frame around each pixel. The same here, with two advantages: the current
// frame is the exact screen texture (no render-resolution noise to hide), and a change of the screen's content is seen
// in the texture itself: each history pixel remembers the texture's brightness at its own coordinates, and if the
// texture there reads differently now, the history is dropped the frame a digit changes (not clamped away slowly).
// Each frame samples the texture at another position inside the pixel (8-frame Halton pattern); blended over frames
// that is the screen filtered over the pixel's area, like a still picture with TAA, and stable while the view moves.
static const float temporal_blend = 0.1; // share of the new frame

// Brightness of the screen texture at uv over one pixel's footprint: the change reference stored with the history.
float texture_brightness(uint slot, float2 uv, float2 dx, float2 dy)
{
    return dot(decode(slot, texture_tap(slot, uv, dx, dy)), luma);
}

uint history_slice(bool current) { return layer * 2 + ((history_info & 1) ^ (current ? 0 : 1)); }

float2 halton_offset(uint index)
{
    static const float2 pattern[8] = { float2(0.5, 0.333333), float2(0.25, 0.666667), float2(0.75, 0.111111), float2(0.125, 0.444444),
        float2(0.625, 0.777778), float2(0.375, 0.222222), float2(0.875, 0.555556), float2(0.0625, 0.888889) };
    return pattern[index % 8] - 0.5;
}

// Last frame's texture coordinates at output position q (bilinear between pixel centres); false off a screen.
bool history_uv_at(float2 q, out float2 uv)
{
    uv = 0;
    float2 base = q - 0.5;
    int2 i = int2(floor(base));
    float2 f = base - i;
    if (any(i < 0) || any(i + 1 >= int2(output_size))) return false;
    uint s = history_slice(false);
    float2 a = history_uv[uint3(i, s)], b = history_uv[uint3(i + int2(1, 0), s)], c = history_uv[uint3(i + int2(0, 1), s)], d = history_uv[uint3(i + 1, s)];
    if (!all(float4(a.x, b.x, c.x, d.x) > 0)) return false;
    uv = lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
    return true;
}

float4 history_load(int2 p, out bool valid)
{
    valid = all(p >= 0) && all(p < int2(output_size)) && history_uv[uint3(p, history_slice(false))].x > 0;
    return valid ? history[uint3(p, history_slice(false))] : 0;
}

// Last frame's colour at output position q: Catmull-Rom, which keeps the history sharp although it is resampled every
// frame while the view moves; bilinear where the 4x4 taps run off the screen.
bool history_colour_at(float2 q, uint slot, float2 dx, float2 dy, out float4 value, out bool changed)
{
    changed = false;
    float2 base = q - 0.5;
    int2 i = int2(floor(base));
    float2 f = base - i;
    float2 w[4] = { f * (-0.5 + f * (1 - 0.5 * f)), 1 + f * f * (-2.5 + 1.5 * f), f * (0.5 + f * (2 - 1.5 * f)), f * f * (-0.5 + 0.5 * f) };
    float4 sum = 0, inner = 0;
    float inner_weight = 0;
    bool all_valid = true;
    [unroll] for (int y = 0; y < 4; ++y)
        [unroll] for (int x = 0; x < 4; ++x)
        {
            bool valid;
            float4 v = history_load(i + int2(x - 1, y - 1), valid);
            all_valid = all_valid && valid;
            sum += v * (w[x].x * w[y].y);
            if (x >= 1 && x <= 2 && y >= 1 && y <= 2 && valid)
            {
                float b = (x == 1 ? 1 - f.x : f.x) * (y == 1 ? 1 - f.y : f.y);
                inner += v * b; inner_weight += b;
                // Content change: the texture now, at the coordinates this history pixel had, against what it read then.
                float2 seen = history_uv[uint3(i + int2(x - 1, y - 1), history_slice(false))];
                float now = texture_brightness(slot, seen, dx, dy);
                changed = changed || abs(now - v.w) > 0.01 + 0.05 * max(now, v.w);
            }
        }
    if (all_valid) { value = float4(max(sum.rgb, 0), sum.w); return true; }
    value = inner;
    return inner_weight > 0.999;
}

// A painted screen at the mip level the sim's material reads (from one render pixel's footprint; dx, dy: per output
// pixel), with the display shader's four taps at output pixel spacing. Its painting is far larger than the readouts on
// screen and holds detail the sim never shows there (the Fenix A320's LCD segments: the gaps between them, their
// shading), which full-size sampling and line smoothing brought out as light and dark patches in every digit. Seen
// larger than its painting, it is read at full size anyway, as sharp as the other screens.
float3 sample_painted(uint slot, float2 uv, float2 dx, float2 dy)
{
    const bool was = sim_sampling;
    sim_sampling = true;
    const float2 gx = dx / map_per_output.x * 0.5, gy = dy / map_per_output.y * 0.5; // half footprint: SampleBias -1
    static const float2 offsets[4] = { float2(0.125, 0.375), float2(0.375, -0.125), float2(-0.125, -0.375), float2(-0.375, 0.125) };
    float3 sum = 0;
    [unroll] for (uint i = 0; i < 4; ++i) sum += texture_tap(slot, uv + offsets[i].x * dx + offsets[i].y * dy, gx, gy);
    sim_sampling = was;
    return decode(slot, saturate(sum * 0.25)) * pixel_brightness;
}

float3 sample_lines(uint slot, float2 uv, float2 dx, float2 dy)
{
    if ((painted_slots >> slot) & 1) return sample_painted(slot, uv, dx, dy);
    return (flags & 8) ? sample_display_smooth(slot, uv, dx, dy) : sample_display(slot, uv, dx, dy);
}

// Screen colour (before the brightness match) at output pixel p, accumulated over frames. Writes this frame's history.
float3 temporal_content(uint2 p, uint slot, float2 uv, float2 dx, float2 dy)
{
    float2 j = halton_offset(frame_index);
    float3 current = sample_lines(slot, uv + j.x * dx + j.y * dy, dx, dy);
    float3 still = sample_lines(slot, uv, dx, dy); // without history: as the fix draws it otherwise
    // What the screen shows around this pixel now: history outside that range shows something no longer there.
    float3 low = current, high = current;
    [unroll] for (uint k = 0; k < 4; ++k)
    {
        float2 o = float2(k & 1 ? 0.6 : -0.6, k & 2 ? 0.6 : -0.6);
        float3 n = (painted_slots >> slot) & 1 ? sample_painted(slot, uv + o.x * dx + o.y * dy, dx, dy) : sample_display(slot, uv + o.x * dx + o.y * dy, dx, dy);
        low = min(low, n); high = max(high, n);
    }
    float reference = texture_brightness(slot, uv, dx, dy);

    float3 result = still;
    if (history_info & 2)
    {
        // Where this point of the screen was last frame: follow last frame's texture coordinates from this pixel (Newton
        // steps on this frame's gradients). No motion vectors needed, and it can't take another screen or another part
        // of the same texture by mistake: the coordinates must match at the end.
        float det = dx.x * dy.y - dx.y * dy.x;
        float2 q = float2(p) + 0.5;
        bool found = abs(det) > 1e-14;
        float2 step = 1e3;
        [unroll] for (uint n = 0; n < 4; ++n)
        {
            float2 seen;
            if (!found || !history_uv_at(q, seen)) { found = false; break; }
            float2 e = uv - seen;
            step = float2(e.x * dy.y - e.y * dy.x, dx.x * e.y - dx.y * e.x) / det;
            if (length(step) > 64) { found = false; break; }
            q += step;
            if (length(step) < 0.01) break;
        }
        float4 previous;
        bool changed;
        if (found && length(step) < 0.05 && history_colour_at(q, slot, dx, dy, previous, changed))
        {
            if (!changed)
            {
                // Resampling the history at a fraction of a pixel softens it a little every frame: take more of the new
                // frame the further from a whole pixel the history moved (up to 0.25 at half a pixel).
                float2 moved = abs(q - 0.5 - round(q - 0.5) - (float2(p) - round(float2(p))));
                float blend = temporal_blend + 0.3 * max(moved.x, moved.y);
                float3 margin = (high - low) * 0.05 + 0.001;
                result = lerp(clamp(previous.rgb, low - margin, high + margin), current, blend);
            }
        }
    }
    history[uint3(p, history_slice(true))] = float4(result, reference);
    history_uv[uint3(p, history_slice(true))] = max(uv, 1.0 / 65535);
    return result;
}

[numthreads(8, 8, 1)]
void composite(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID)
{
    listed_block(id, group);
    if (any(id.xy >= output_size)) return;
    if (flags & 64) history_uv[uint3(id.xy, history_slice(true))] = 0; // not a screen pixel unless written below
    float2 location = (float2(id.xy) + 0.5) * map_per_output - 0.5 + jitter;
    int2 cell = int2(floor(location));
    if (any(cell < 0) || any(cell + 1 >= int2(map_size))) return;
    uint2 tile_size = (map_size + 7) / 8;
    if (!((tiles[uint2(cell) / 8] | tiles[min(uint2(cell + 1) / 8, tile_size - 1)]) & tile_bits)) return; // both read at once: most pixels of most views end here
    // In the middle of a screen: all render pixels from 3 before to 4 after this one's are on a screen with nothing in front.
    // Nothing needs to be looked up there about what is in front, nor about where the screen ends (an edge is looked for at
    // most 2.5 render pixels away; see edge_coverage, which is 1 or unknown there).
    bool deep = false;
    if (all(map_per_output <= 1.0001) && all(cell >= 3) && all(cell + 4 < int2(map_size)))
    {
        const uint2 first = uint2(cell - 3) / 8, last = uint2(cell + 4) / 8;
        deep = (tiles[first] & tiles[uint2(last.x, first.y)] & tiles[uint2(first.x, last.y)] & tiles[last] & whole_tile) != 0;
    }
    float4 a, b, c, d;
    bool covered = true;
    if (deep)
    {
        a = map.Load(int4(cell, layer, 0)); b = map.Load(int4(cell + int2(1, 0), layer, 0));
        c = map.Load(int4(cell + int2(0, 1), layer, 0)); d = map.Load(int4(cell + int2(1, 1), layer, 0));
    }
    else covered = tap(cell, a) & tap(cell + int2(1, 0), b) & tap(cell + int2(0, 1), c) & tap(cell + int2(1, 1), d);
    // Next to something in front of the screen, the upscaler's picture: the learnt edges and the edge stretcher would
    // continue the screen over it.
    if (!covered && min(min(a.z, b.z), min(c.z, d.z)) < 0) return;
    float2 f = location - cell;
    float2 uv, dx, dy;
    float2 seam_uv = 0, seam_dx = 0, seam_dy = 0; // UV seam: the other side, and its share of this pixel
    float seam_share = 0, seam_upscaler = 0;
    float band_share = 0; // share of this pixel on a bezel band (all of it one texture spot): left to the upscaler
    float2 join_uv = 0, join_dx = 0, join_dy = 0; // two screen textures meeting in this pixel: the other one, and its share
    uint join_slot = slot_count;
    float join_share = 0, join_brightness = 1;
    bool filled = false;
    float coverage = 1; // stable screen edges: share of this pixel on the screen
    bool inside = covered && map_slot(a) == map_slot(b) && map_slot(a) == map_slot(c) && map_slot(a) == map_slot(d);
    bool edge_pixel = false;
    if (inside && params[map_slot(a) * params_per_slot].w <= 0) return; // left to the upscaler: none of the work below
    if (!inside && (flags & 256))
    {
        // A pixel at a screen's edge: continue the texture coordinates of the nearest render pixel on the screen and
        // let the learnt edge decide how much of the pixel is screen.
        float4 taps[4] = { a, b, c, d };
        float weights[4] = { (1 - f.x) * (1 - f.y), f.x * (1 - f.y), (1 - f.x) * f.y, f.x * f.y };
        uint k = 4;
        [unroll] for (uint i = 0; i < 4; ++i)
            if (map_slot(taps[i]) < slot_count && (k == 4 || weights[i] > weights[k])) k = i;
        if (k < 4)
        {
            continue_from(cell + int2(k & 1, k >> 1), taps[k], location, 0.02, uv, dx, dy);
            uint other = 4;
            [unroll] for (uint i2 = 0; i2 < 4; ++i2)
                if (map_slot(taps[i2]) < slot_count && map_slot(taps[i2]) != map_slot(taps[k]) && (other == 4 || weights[i2] > weights[other])) other = i2;
            if (other < 4)
            {
                // Two screen textures meet in this pixel within one display (e.g. the FSS E-Jet PFD's halves). Drawn
                // from the nearest render pixel's texture alone, the pixel would flip between the two with the jitter:
                // both instead, each by its share of the pixel from the learnt edges (which the jitter doesn't move).
                continue_from(cell + int2(other & 1, other >> 1), taps[other], location, 0.02, join_uv, join_dx, join_dy);
                float d_near, d_other;
                float2 unused;
                bool near_known = edge_distance(map_slot(taps[k]), uv, dx, dy, d_near, unused);
                bool other_known = edge_distance(map_slot(taps[other]), join_uv, join_dx, join_dy, d_other, unused);
                float near_share = near_known && other_known ? 0.5 * (saturate(0.5 + d_near) + saturate(0.5 - d_other))
                                 : near_known ? saturate(0.5 + d_near) : other_known ? saturate(0.5 - d_other) : 0.5;
                a = taps[k]; coverage = 1; edge_pixel = true;
                join_slot = map_slot(taps[other]); join_share = 1 - near_share; join_brightness = brightness_ratio(taps[other], join_slot);
            }
            else
            {
                float share = edge_coverage(map_slot(taps[k]), uv, dx, dy, location, true);
                if (share > 0.5) { a = taps[k]; coverage = share; edge_pixel = true; }
            }
        }
    }
    if (edge_pixel)
    {
        if (one_spot(map_slot(a), dx / map_per_output.x, dy / map_per_output.y)) return; // the edge of a bezel band (one texture spot): the upscaler's
    }
    else if (inside)
    {
        uv = lerp(lerp(a.xy, b.xy, f.x), lerp(c.xy, d.xy, f.x), f.y);
        dx = lerp(b.xy - a.xy, d.xy - c.xy, f.y) * map_per_output.x;
        dy = lerp(c.xy - a.xy, d.xy - b.xy, f.x) * map_per_output.y;
        // All four render pixels around point at one texture spot: a bezel band, not screen content (see below).
        if ((flags & 32) && one_spot(map_slot(a), dx / map_per_output.x, dy / map_per_output.y)) return;
        // UV seam: one screen mesh whose texture coordinates jump between neighbouring pixels (e.g. the FSS E-Jets'
        // bezel band points at the texture's corner, right next to the picture). Blending across the jump samples
        // whatever lies between in the texture: a thin line along the seam that the sim never draws. Continue the
        // nearest render pixel's own coordinates instead, along the steps to its neighbours on the same side.
        if (flags & 32)
        {
            float lab = length(b.xy - a.xy), lcd = length(d.xy - c.xy), lac = length(c.xy - a.xy), lbd = length(d.xy - b.xy);
            float jump = max(max(lab, lcd), max(lac, lbd)), step = min(min(lab, lcd), min(lac, lbd));
            // A screen whose texture is squeezed along one axis has long steps along it everywhere, and that's no seam
            // (the C152's BendixKing radio digits: 7 times the texture per pixel vertically as horizontally, so every
            // pixel looked like a seam and the digits shimmered). A seam is a step much longer than the regular steps
            // around in both directions (the shortest one each way, also from the render pixels beyond).
            bool seam = jump > 0.02 && jump > 4 * step;
            if (seam)
            {
                float run_x = min(min(min(lab, lcd), min(outer_step(cell, a, int2(-1, 0)), outer_step(cell + int2(1, 0), b, int2(1, 0)))),
                                  min(outer_step(cell + int2(0, 1), c, int2(-1, 0)), outer_step(cell + int2(1, 1), d, int2(1, 0))));
                float run_y = min(min(min(lac, lbd), min(outer_step(cell, a, int2(0, -1)), outer_step(cell + int2(0, 1), c, int2(0, 1)))),
                                  min(outer_step(cell + int2(1, 0), b, int2(0, -1)), outer_step(cell + int2(1, 1), d, int2(0, 1))));
                seam = jump > 4 * max(run_x, run_y);
            }
            if (seam)
            {
                // Two sides: the taps near the nearest one in the texture, and the rest. Each side continues its own
                // nearest tap; the two samples are blended by how much of this pixel each side covers (bilinear
                // weights), so the seam is as smooth as the upscaler draws it instead of following the render grid.
                float4 taps[4] = { a, b, c, d };
                float weights[4] = { (1 - f.x) * (1 - f.y), f.x * (1 - f.y), (1 - f.x) * f.y, f.x * f.y };
                uint k = 0;
                [unroll] for (uint i = 1; i < 4; ++i) if (weights[i] > weights[k]) k = i;
                uint other = 4;
                float side = 0;
                [unroll] for (uint j = 0; j < 4; ++j)
                {
                    if (length(taps[j].xy - taps[k].xy) < jump * 0.5) side += weights[j];
                    else if (other == 4 || weights[j] > weights[other]) other = j;
                }
                continue_from(cell + int2(k & 1, k >> 1), taps[k], location, jump * 0.5, uv, dx, dy);
                if (other < 4)
                {
                    continue_from(cell + int2(other & 1, other >> 1), taps[other], location, jump * 0.5, seam_uv, seam_dx, seam_dy);
                    seam_share = 1 - side;
                    // Right on the seam the render grid still shows as small steps; the upscaler's picture there is
                    // smooth (it has seen the seam from many jittered frames) and, as nothing moves across a seam,
                    // free of trails. Hand those pixels to it: fully at the middle of the seam, not at all a render
                    // pixel away.
                    seam_upscaler = 1 - abs(2 * side - 1);
                    // Stable screen edges: the split from where the picture ends in its texture (learnt, so the camera
                    // jitter doesn't move it) instead of from which render pixels happen to be on either side. The
                    // picture is the side whose coordinates change across the pixel (a bezel band points at one texel).
                    if (flags & 256)
                    {
                        bool picture_near = length(dx) + length(dy) >= length(seam_dx) + length(seam_dy);
                        float d;
                        float2 toward;
                        if (picture_near ? edge_distance(map_slot(taps[k]), uv, dx, dy, d, toward)
                                         : edge_distance(map_slot(taps[other]), seam_uv, seam_dx, seam_dy, d, toward))
                        {
                            float picture = saturate(0.5 + d);
                            seam_share = picture_near ? 1 - picture : picture;
                            seam_upscaler = 0;
                            // The other side is a bezel band pointing at one texture spot (e.g. the E-Jet ND's top
                            // edge): not screen content, and whatever sits on that spot (a parked mouse cursor) would be
                            // stretched across the band. Its share goes to the upscaler, the picture is drawn alone.
                            float2 band_dx = picture_near ? seam_dx : dx, band_dy = picture_near ? seam_dy : dy;
                            if (length(band_dx) + length(band_dy) < 1e-7)
                            {
                                band_share = picture_near ? seam_share : 1 - seam_share;
                                seam_share = picture_near ? 0 : 1;
                            }
                        }
                    }
                }
            }
        }
        if ((flags & 256) && seam_share == 0 && !deep)
        {
            float share = edge_coverage(map_slot(a), uv, dx, dy, location, false);
            if (share >= 0) coverage = share;
        }
    }
    else
    {
        // Edge stretcher (experimental): pixels at a display's edge are normally left to the upscaler. Fill them when a
        // display lies within edge_stretch render pixels (pushes edges outwards), from the nearest display render
        // pixel, its texture coordinates continued along its gradients.
        float reach = edge_stretch;
        if (reach <= 0) return;
        int radius = min(int(ceil(reach + 0.5)), 4);
        float nearest = 1e9;
        int2 nearest_q = 0;
        [loop] for (int y = -radius; y <= radius + 1; ++y)
            [loop] for (int x = -radius; x <= radius + 1; ++x)
            {
                int2 q = cell + int2(x, y);
                float4 v = load_map(q);
                if (map_slot(v) >= slot_count) continue;
                float dist = length(float2(q) - location);
                if (dist < nearest) { nearest = dist; nearest_q = q; }
            }
        if (nearest > reach + 0.5) return;
        float4 m = load_map(nearest_q);
        if (nearest > edge_stretch) return;
        float4 r = load_map(nearest_q + int2(1, 0)), l = load_map(nearest_q - int2(1, 0));
        float4 down = load_map(nearest_q + int2(0, 1)), up = load_map(nearest_q - int2(0, 1));
        uint ms = map_slot(m);
        float2 gx = map_slot(r) == ms ? r.xy - m.xy : map_slot(l) == ms ? m.xy - l.xy : 0;
        float2 gy = map_slot(down) == ms ? down.xy - m.xy : map_slot(up) == ms ? m.xy - up.xy : 0;
        float2 o = location - float2(nearest_q);
        uv = m.xy + o.x * gx + o.y * gy;
        dx = gx * map_per_output.x;
        dy = gy * map_per_output.y;
        a = m;
        filled = true;
    }
    uint slot = map_slot(a);
    // One mesh (the same brightness at all four): looked up once.
    pixel_brightness = brightness_ratio(a, slot);
    if (inside && (a.w != b.w || a.w != c.w || a.w != d.w))
        pixel_brightness = lerp(lerp(pixel_brightness, brightness_ratio(b, slot), f.x), lerp(brightness_ratio(c, slot), brightness_ratio(d, slot), f.x), f.y);

    // Edge fade: the display's edge in the map moves with the camera jitter every frame, and a hard cut there crawls
    // (and shows thin lines some aircraft have at the edge of their screen picture sharper than the sim does). Fade
    // from the upscaler's (temporally smoothed) picture to the redrawn screen over the outer edge_fade render pixels.
    // Distance to the edge from the share of a tent (radius 3 render pixels) around this pixel that lies on this
    // display: about 2/3 at the outermost redrawn pixel, 1 from two render pixels in. Needs the upscaler output readable.
    float edge = 1;
    if (!filled && !edge_pixel && edge_fade > 0 && (flags & 4))
    {
        float inside = 0;
        [unroll] for (int t = 0; t < 36; ++t)
        {
            int2 q = cell + int2(t % 6 - 2, t / 6 - 2);
            float2 dist = abs(float2(q) - location);
            if (map_slot(load_map(q)) == slot) inside += max(3 - dist.x, 0) * max(3 - dist.y, 0);
        }
        float inside_pixels = saturate((inside / 81 - 2.0 / 3) * 3) * 2;
        // Wider fades: the tent only measures up to 2 render pixels; further in, look for the edge along 8 directions.
        if (inside_pixels >= 2 && edge_fade > 2)
        {
            static const float2 directions[8] = { float2(1, 0), float2(-1, 0), float2(0, 1), float2(0, -1),
                float2(0.7071, 0.7071), float2(-0.7071, 0.7071), float2(0.7071, -0.7071), float2(-0.7071, -0.7071) };
            float nearest = 13;
            int reach = min(int(ceil(edge_fade)) + 1, 13);
            [loop] for (int r = 3; r <= reach && nearest > 12; ++r)
                [unroll] for (int k = 0; k < 8; ++k)
                    if (load_map(int2(round(location + directions[k] * r))).w != a.w) nearest = min(nearest, r - 0.5);
            inside_pixels = nearest;
        }
        edge = saturate(inside_pixels / edge_fade);
    }
    float blend = (flags & 4) ? min(edge, 1 - seam_upscaler) : edge;
    // The upscaler's pixel already holds its share of the screen: a pixel half on the screen stays the upscaler's, from
    // there the redrawn screen takes over, fully on a whole pixel. Steady, as the learnt edge doesn't move with jitter.
    coverage = (flags & 4) ? saturate(2 * coverage - 1) : (coverage >= 0.75 ? 1 : 0);
    if (blend <= 0 || coverage <= 0) return;
    // Edge trim (experimental, the reverse of the edge stretcher): leave the outer edge_trim render pixels of each screen
    // to the upscaler, for screens whose redrawn edge shows a sliver of something that isn't there (another screen's
    // picture next to it in a shared texture, a frame drawn over the screen's edge). Measured from where the screen meets
    // something that isn't a screen (two screens meeting within one display is no edge): from the learnt edge where it is
    // that same edge (it doesn't move with the camera jitter), else from the render pixels around.
    float trim_keep = 1;
    if (edge_trim > 0 && !filled)
    {
        int radius = min(int(ceil(edge_trim + 1)), 5);
        float nearest = 1e9;
        [loop] for (int ty = -radius; ty <= radius + 1; ++ty)
            [loop] for (int tx = -radius; tx <= radius + 1; ++tx)
            {
                int2 q = cell + int2(tx, ty);
                if (any(q < 0) || any(q >= int2(map_size))) continue;
                // Something in front of the screen (occlusion check, z = -1) is not its edge: no trim around it.
                float4 v = load_map(q);
                if (map_slot(v) < slot_count || v.z < 0) continue;
                nearest = min(nearest, length(float2(q) - location));
            }
        float dist = nearest - 0.5; // render pixels from the screen's end (half way to the first pixel off it)
        float learnt;
        float2 toward;
        if (dist < edge_trim + 1.5 && (flags & 256) && edge_distance(slot, uv, dx, dy, learnt, toward))
        {
            learnt *= map_per_output.x;
            if (abs(learnt - dist) < 1.5) dist = learnt;
        }
        trim_keep = saturate(dist - edge_trim + 0.5);
        if (trim_keep <= 0) return;
    }
    float4 gain = params[slot * params_per_slot], offset = params[slot * params_per_slot + 1];
    if (gain.w <= 0) return;
    // Angle softening: on a screen seen at a steep angle the texture footprint of a pixel is long and thin. Anisotropic
    // filtering at output resolution keeps one-texel lines there crisp (they break into dashes); the sim samples at
    // render resolution and its picture is soft there. Move towards an isotropic footprint the size of a render pixel,
    // more the steeper the angle (anisotropy 1.5 -> 4). Screens seen straight on are unchanged.
    if (angle_soften > 0)
    {
        float lx = length(dx), ly = length(dy);
        float major = max(lx, ly), minor = max(min(lx, ly), 1e-9);
        float t = angle_soften * saturate((major / minor - 1.5) / 2.5);
        if (t > 0)
        {
            float2 render_scale = 1 / max(map_per_output, 1e-3);
            float2 sim_dx = (lx > 0 ? dx / lx : float2(1, 0)) * major * render_scale.x;
            float2 sim_dy = (ly > 0 ? dy / ly : float2(0, 1)) * major * render_scale.y;
            dx = lerp(dx, sim_dx, t);
            dy = lerp(dy, sim_dy, t);
        }
    }
    float3 content = ((flags & 64) && !filled && !edge_pixel && seam_share == 0 ? temporal_content(id.xy, slot, uv, dx, dy) : sample_lines(slot, uv, dx, dy)) * gain.rgb;
    if (seam_share > 0)
    {
        float3 other_side = (flags & 8) ? sample_display_smooth(slot, seam_uv, seam_dx, seam_dy) : sample_display(slot, seam_uv, seam_dx, seam_dy);
        content = lerp(content, other_side * gain.rgb, seam_share);
    }
    if (join_share > 0)
    {
        float4 join_gain = params[join_slot * params_per_slot];
        float own_brightness = pixel_brightness;
        pixel_brightness = join_brightness;
        if (join_gain.w > 0) content = lerp(content, sample_lines(join_slot, join_uv, join_dx, join_dy) * join_gain.rgb, join_share);
        pixel_brightness = own_brightness;
    }
    // Painted screens: lit, not only emissive (see painted_light).
    const bool painted = ((painted_slots >> slot) & 1) != 0;
    float3 light = 1;
    float painted_keep = 1;
    if (painted && !(flags & (1u << 21))) // bit 21 (offline tests): painted readouts drawn whether they changed or not
    {
        // Drawn only where the readout's content changed lately (see painted_hold): the most recent change at the 4 render
        // pixels around. Elsewhere the upscaler's picture, the sim's own: a painted readout is a lit material (ambient
        // light, reflections, the sun and the shadows across it) that the brightness match can only approximate.
        float age = 255;
        [unroll] for (uint k = 0; k < 4; ++k)
        {
            int2 q = cell + int2(k & 1, k >> 1);
            if (any(q < 0) || any(q >= int2(map_size))) continue;
            uint packed = uint(painted_history[uint3(q, layer)].w * 65535 + 0.5);
            if ((packed >> 8) == slot + 1) age = min(age, float(packed & 255));
        }
        painted_keep = saturate((painted_hold + painted_fade - age) / painted_fade);
        if (painted_keep <= 0)
        {
            if (flags & 2) output[id.xy] = float4(output[id.xy].rgb * float3(0.4, 1.0, 0.4) + float3(0, 0.02, 0), 1);
            return;
        }
    }
    if (painted)
    {
        bool around;
        light = painted_light(slot, cell, location, around);
        // None of this readout's remainder around: it wasn't drawn last frame (see matches in the solve), so there is no
        // light or glass layer to draw it with, and on its brightness match alone it came back far off for a frame (lit
        // across, or in the sun). The upscaler's until the next frame.
        if (!around) return;
        content *= light;
    }

    // Glass layer (dirt, glare, reflections, shadows) = this frame's remainder around this pixel: its soft average and
    // spread over the 5x5 render pixels around it (Gaussian weights, same display only, not at symbol outlines). A soft
    // average of the jittered render pixels hardly changes from frame to frame; the nearest few would, wherever the
    // remainder has fine detail. The sharp glass detail itself comes from the upscaler's (temporally stable) picture.
    float3 smooth = 0, m1 = 0, m2 = 0, scene_low = 1e9, scene_high = -1e9;
    float smooth_weight = 0, count = 0, outline_weight = 0;
    float3 outline_sum = 0, outline_m2 = 0;
    int2 centre = int2(floor(location));
    // Steady glass (debug bit 13 off): the centre from the averaged glass layer of the 4 render pixels around; and how far
    // the layer varies, from what the glass filter found at them.
    float3 steady = 0, spread_around = 0;
    float steady_weight = 0, spread_weight = 0;
    if (!(flags & 8192)) // a painted readout's too: the glass filter takes its light's part out as below
        [unroll] for (uint k = 0; k < 4; ++k)
        {
            int2 q = cell + int2(k & 1, k >> 1);
            float w = ((k & 1) ? f.x : 1 - f.x) * ((k >> 1) ? f.y : 1 - f.y);
            float4 v = glass_history[uint3(q, layer)];
            if (v.w <= 0 || w <= 0) continue;
            steady += w * v.rgb; steady_weight += w;
            uint packed_spread = glass_spread[q];
            if (packed_spread) { spread_around += w * unpack_spread(packed_spread); spread_weight += w; }
        }
    // Known at all of them (not next to a readout, nor where a screen just took another texture): the 64 render pixels
    // around need not be read again. They were the larger part of this pass.
    const float3 upscaled = (flags & 4) ? output[id.xy].rgb : 0; // read once
    const bool spread_known = !painted && !(flags & 4096) && spread_weight > 0.05 && spread_weight > 0.999 * steady_weight;
    if (spread_known) { smooth_weight = 1; count = 1; }
    else [loop] for (int j = 0; j < 64; ++j)
    {
        int2 q = centre + int2(j % 8 - 3, j / 8 - 3);
        if (any(q < 0) || any(q >= int2(map_size))) continue;
        float4 rv = residual[q];
        uint tag = uint(rv.w + 0.5);
        // Any screen's pixels: the glass is one sheet, also where two screen textures meet within one display (e.g.
        // the E-Jet PFD's halves); taken from this slot's alone, a small box at such a join has almost none.
        if ((tag & 63) == 0) continue;
        if (tag & 128) { count += 1; continue; }
        float2 t = float2(q) - location;
        float w = exp(-dot(t, t) / (2 * 1.7 * 1.7));
        // A painted screen's: less the part the light explains (see above).
        if (painted && (tag & 63) == slot + 1)
        {
            float3 y = scene.Load(int3(q, 0)).rgb;
            if (all(isfinite(y))) rv.rgb -= (light - 1) * (y - rv.rgb);
        }
        if (tag & 64) { outline_weight += w; outline_sum += w * rv.rgb; outline_m2 += w * rv.rgb * rv.rgb; continue; }
        smooth += w * rv.rgb; m2 += w * rv.rgb * rv.rgb; smooth_weight += w; count += 1;
    }
    // Detail clamp range: what the sim drew in the 5x5 render pixels around this one (same display). A wider window
    // than 3x3 changes less from frame to frame as the jitter moves, so the clamp doesn't flicker.
    if (detail_clamp > 0)
        [unroll] for (int s = 0; s < 25; ++s)
        {
            int2 q = centre + int2(s % 5 - 2, s / 5 - 2);
            if (any(q < 0) || any(q >= int2(map_size)) || (uint(residual[q].w + 0.5) & 63) != slot + 1) continue;
            float3 y = scene.Load(int3(q, 0)).rgb;
            if (all(isfinite(y))) { scene_low = min(scene_low, y); scene_high = max(scene_high, y); }
        }
    float3 glass = offset.rgb;
    // Hardly any pixels away from outlines around (text in a small box): use the outline pixels too, rather than
    // a value from one or two pixels that changes every frame.
    if (smooth_weight < 0.5 && outline_weight > 0)
    {
        float extra = outline_weight * saturate(1 - 2 * smooth_weight);
        smooth += outline_sum * (extra / outline_weight); m2 += outline_m2 * (extra / outline_weight); smooth_weight += extra;
    }
    if (smooth_weight > 1e-3)
    {
        glass = smooth / smooth_weight;
        float3 spread_now = spread_known ? spread_around / spread_weight : sqrt(max(m2 / smooth_weight - glass * glass, 0)) + 0.002;
        if (steady_weight > 0.05) glass = steady / steady_weight;
        if (flags & 4)
        {
            // DLSS output minus the clean content = sharp glass detail + ghost of old content. Keep it only within the
            // local spread of this frame's glass layer (variance clipping, as in TAA); ghost trails fall outside.
            float3 spread = spread_now;
            // Bit 12, calm glass at symbols: not next to symbol outlines (their share around this pixel, Gaussian weighted,
            // hardly changes with the jitter): DLSS's lines sit slightly elsewhere than the redrawn ones, differently every
            // frame. Debug bit 11: the smooth part only, everywhere.
            float detail = (flags & 2048) ? 0 : (flags & 4096) ? saturate(1 - 3 * outline_weight / (outline_weight + smooth_weight)) : 1;
            glass = lerp(glass, clamp(upscaled - content, glass - spread, glass + spread), detail);
        }
    }
    else if (steady_weight > 0.05)
    {
        // The slot just took another texture: last frame's glass, and the fine detail from DLSS within the range the steady
        // glass allows a frame (there is no remainder this frame to tell the local spread).
        glass = steady / steady_weight;
        float3 spread = 0.25 * abs(glass) + 0.002;
        if ((flags & 4) && !(flags & 2048)) glass = clamp(upscaled - content, glass - spread, glass + spread);
    }
    // A swap frame matched below 0.5 (see solve) with no glass layer here to keep: drawn on that fit alone, a screen in the
    // sun would come back without its glare for a frame. The upscaler's, as before.
    else if ((bounds_reset & (1u << slot)) && params[slot * params_per_slot + 2].w <= 0.5)
        return;
    float3 colour = content + glass;
    // Detail clamp: the redrawn screen may not be brighter or darker than what the sim itself drew in the 5x5 render
    // pixels around this one this frame. Content the sim shows survives; texture detail too thin for the sim to show
    // (e.g. a one-texel line where a screen's picture meets its bezel band) is held to the sim's level. Done with the
    // full glass layer, which the sim's picture contains, before the glass layer setting takes its share away.
    if (detail_clamp > 0 && count > 0 && all(scene_high >= scene_low))
    {
        float3 margin = (scene_high - scene_low) * 0.1 + 0.002;
        colour = lerp(colour, clamp(colour, scene_low - margin, scene_high + margin), detail_clamp);
    }
    if (glass_strength < 1) colour -= (1 - glass_strength) * (glass - offset.rgb);
    if (flags & 2) colour = colour * float3(0.4, 1.0, 0.4) + float3(0, 0.02, 0);
    float keep = (blend < 1 ? blend * blend * (3 - 2 * blend) : 1) * coverage * trim_keep * painted_keep;
    if (band_share > 0 && (flags & 4)) keep *= 1 - band_share;
    float3 under = (flags & 4) ? upscaled : output[id.xy].rgb;
    if (painted && (flags & 2)) under = under * float3(0.4, 1.0, 0.4) + float3(0, 0.02, 0); // fading: tinted throughout
    if (keep < 1) colour = lerp(under, colour, keep);
    if (all(isfinite(colour))) output[id.xy] = float4(max(colour, 0), 1);
}

[numthreads(8, 8, 1)]
void clear(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID)
{
    listed_tile(id, group);
    if (all(id.xy < map_size) && all(group.xy < (map_size + 7) / 8) && (tiles[group.xy] & tile_bits)) map_rw[uint3(id.xy, layer)] = 0;
}

// After the last pass that reads them: the learnt edges' next turn, and the next call's brightness references and counters.
// One group for those, all groups when edges are to be forgotten (see `bounds` in the C++; in the clear pass, where this
// was, it took twice the clearing's own time).
[numthreads(64, 1, 1)]
void bounds(uint3 id : SV_DispatchThreadID)
{
    const uint index = id.x, cells = bounds_cells * bounds_cells;
    const bool reset = bounds_reset & (1u << (index / cells));
    const uint next = bounds_half(diag_index + 1);
    // The next call starts a new turn: empty that half. A slot that took another texture: empty both.
    if (reset || next != bounds_half(diag_index)) edge_bounds.Store4(next * bounds_bytes + index * 16, uint4(0xffffffff, 0xffffffff, 0, 0));
    if (reset) edge_bounds.Store4((1 - next) * bounds_bytes + index * 16, uint4(0xffffffff, 0xffffffff, 0, 0));
    if (id.x == 0) { edge_bounds.Store(diag_base + ((diag_index + 1) & 63) * 4, 0); edge_bounds.Store(occluded_base + ((diag_index + 1) & 63) * 4, 0); }
    // Brightness references: the brightest mesh of this frame becomes the next frame's (kept if the slot wasn't seen).
    if (id.x < slot_count)
    {
        uint brightest = edge_bounds.Load(brightness_next + id.x * 4);
        if (brightest) edge_bounds.Store(brightness_base + id.x * 4, brightest);
        edge_bounds.Store(brightness_next + id.x * 4, 0);
        edge_bounds.Store(brightness_dimmest + id.x * 4, 0);
    }
}

// A repeated upscaler call for the same frame gets the first call's fixed pixels back (that call's output
// after the fix, bound in place of the scene) wherever the composite pass could have acted: the same early-outs, with the
// first call's constants and its tiles (the fit pass writes them, the clear pass leaves them). No screen is read again.
[numthreads(8, 8, 1)]
void restore(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= output_size)) return;
    float2 location = (float2(id.xy) + 0.5) * map_per_output - 0.5 + jitter;
    int2 cell = int2(floor(location));
    if (any(cell < 0) || any(cell + 1 >= int2(map_size))) return;
    uint2 tile_size = (map_size + 7) / 8;
    if (!((tiles[uint2(cell) / 8] | tiles[min(uint2(cell + 1) / 8, tile_size - 1)]) & tile_bits)) return; // both read at once: most pixels of most views end here
    output[id.xy] = scene.Load(int3(id.xy, 0));
}
