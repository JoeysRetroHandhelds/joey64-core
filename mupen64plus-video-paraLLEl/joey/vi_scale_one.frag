#version 450
// Joey64: vi_scale.frag with up to two more stages of the scan-out in the same draw (N64_VI_ONE_PASS). Changes GPL-3.0-or-later.
/* Copyright (c) 2020 Themaister
 *
 * Permission is hereby granted, free of charge, to any person obtaining
 * a copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sublicense, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice shall be
 * included in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 * IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
 * CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
 * TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
 * SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */
#extension GL_EXT_samplerless_texture_functions : require

#include "small_types.h"
#include "vi_status.h"
#include "noise.h"

layout(set = 0, binding = 0) uniform mediump utexture2DArray uDivotOutput;
layout(set = 0, binding = 1) uniform itextureBuffer uHorizontalInfo;
layout(set = 1, binding = 0) uniform mediump utextureBuffer uGammaTable;
layout(set = 0, binding = 2) uniform texture2D uPrevious;
layout(location = 0) out vec4 FragColor;

layout(push_constant, std430) uniform Registers
{
    ivec2 frag_coord_offset;
    int v_start;
    int y_add;
    int frame_count;

    int serrate_shift;
    int serrate_mask;
    int serrate_select;

    int info_y_shift;
} registers;

uvec3 vi_lerp(uvec3 a, uvec3 b, uint l)
{
    return (a + (((b - a) * l + 16u) >> 5u)) & 0xffu;
}

uvec3 integer_gamma(uvec3 color)
{
    uvec3 res;
    if (GAMMA_DITHER)
    {
        color = (color << 6) + noise_get_full_gamma_dither() + 256u;
        res = uvec3(
            texelFetch(uGammaTable, int(color.r)).r,
            texelFetch(uGammaTable, int(color.g)).r,
            texelFetch(uGammaTable, int(color.b)).r);
    }
    else
    {
        res = uvec3(
            texelFetch(uGammaTable, int(color.r)).r,
            texelFetch(uGammaTable, int(color.g)).r,
            texelFetch(uGammaTable, int(color.b)).r);
    }
    return res;
}

layout(constant_id = 2) const bool FETCH_BUG = false;
// The rows of the other field come from the picture before this one, in this draw (vi_blend_fields.frag's second draw).
layout(constant_id = 3) const bool WEAVE = false;
// The input is the extract itself, two pixels of border around it, and vi_fetch.frag's dither filter runs here, for the
// pixels that are shown only. Every pixel has full coverage (VI AA off).
layout(constant_id = 4) const bool DITHER_HERE = false;

uvec3 fetch_first(ivec2 coord)
{
    if (!DITHER_HERE)
        return texelFetch(uDivotOutput, ivec3(coord, 0), 0).rgb;
    coord += 2;
    uvec3 mid = texelFetch(uDivotOutput, ivec3(coord, 0), 0).rgb;
    ivec3 mid5 = ivec3(mid >> 3u);
    ivec3 sum = ivec3(0);
#define TAP(x, y) sum += clamp(ivec3(texelFetchOffset(uDivotOutput, ivec3(coord, 0), 0, ivec2(x, y)).rgb >> 3u) - mid5, ivec3(-1), ivec3(1))
    TAP(-1, -1); TAP(0, -1); TAP(1, -1);
    TAP(-1, 0); TAP(1, 0);
    TAP(-1, 1); TAP(0, 1); TAP(1, 1);
    return uvec3(ivec3(mid & 0xf8u) + sum);
}

void main()
{
    // Handles crop where we start scanning out at an offset.
    // Joey64: info_y_shift's low byte is the row shift, bits 8-9 the column shift (N64_VI_HALF: each drawn column
    // stands for 1 << x_shift columns of the full output).
    int y_shift = registers.info_y_shift & 0xff;
    int x_shift = (registers.info_y_shift >> 8) & 3;
    ivec2 coord = ivec2(int(gl_FragCoord.x) << x_shift, int(gl_FragCoord.y)) + registers.frag_coord_offset;

#if SCALE_ANY
    // The low byte is the rows per line itself.
    int info_index = coord.y / y_shift;
#else
    int info_index = coord.y >> y_shift;
#endif
    ivec4 horiz_info0 = texelFetch(uHorizontalInfo, 2 * info_index + 0);
    ivec4 horiz_info1 = texelFetch(uHorizontalInfo, 2 * info_index + 1);

    int h_start = horiz_info0.x;
    int h_start_clamp = horiz_info0.y;
    int h_end_clamp = horiz_info0.z;
    int x_start = horiz_info0.w;
    int x_add = horiz_info1.x;
    int y_start = horiz_info1.y;
    int y_add = horiz_info1.z;
    int y_base = horiz_info1.w;

    // Rebase Y relative to YStart.
    coord.y -= registers.v_start;

    // Scissor against HStart/End, also handles serrate where we skip every other line.
    if (coord.x < h_start_clamp || coord.x >= h_end_clamp ||
            ((coord.y & registers.serrate_mask) != registers.serrate_select))
    {
        if (!WEAVE)
            discard;
        // Left and right of the picture stay as cleared.
        if (coord.x < h_start_clamp || coord.x >= h_end_clamp)
        {
            FragColor = vec4(0.0);
            return;
        }
        // A persistent pixel does not propagate more than one frame.
        vec4 previous = texelFetch(uPrevious, ivec2(gl_FragCoord.xy), 0);
        FragColor = vec4(previous.rgb * previous.a, 0.0);
        return;
    }

    // Shift the X coord to be relative to sampling, this can change per scanline.
    coord.x -= h_start;

    // Rebase Y in terms of progressive scan.
    coord.y >>= registers.serrate_shift;

    if (GAMMA_DITHER)
        reseed_noise(coord.x, coord.y, registers.frame_count);

    int x = coord.x * x_add + x_start + (x_shift != 0 ? ((x_add << x_shift) - x_add) >> 1 : 0);
    int y = (coord.y - y_base) * y_add + y_start;
    ivec2 base_coord = ivec2(x, y) >> 10;
    uvec3 c00 = fetch_first(base_coord);

    int bug_offset = 0;
    if (FETCH_BUG)
    {
        // This is super awkward.
        // Basically there seems to be some kind of issue where if we interpolate in Y,
        // we're going to get buggy output.
        // If we hit this case, the next line we filter against will come from the "buggy" array slice.
        // Why this makes sense, I have no idea.
        //
        // XXX: This assumes constant YAdd.
        // No idea how this is supposed to work if YAdd can vary per scanline.
        int prev_y = (y - registers.y_add) >> 10;
        int next_y = (y + registers.y_add) >> 10;
        if (coord.y != 0 && base_coord.y == prev_y && base_coord.y != next_y)
            bug_offset = 1;
    }

    if (SCALE_AA)
    {
        int x_frac = (x >> 5) & 31;
        int y_frac = (y >> 5) & 31;

        uvec3 c10 = texelFetchOffset(uDivotOutput, ivec3(base_coord, 0), 0, ivec2(1, 0)).rgb;
        uvec3 c01 = texelFetchOffset(uDivotOutput, ivec3(base_coord, bug_offset), 0, ivec2(0, 1)).rgb;
        uvec3 c11 = texelFetchOffset(uDivotOutput, ivec3(base_coord, bug_offset), 0, ivec2(1)).rgb;

        c00 = vi_lerp(c00, c01, y_frac);
        c10 = vi_lerp(c10, c11, y_frac);
        c00 = vi_lerp(c00, c10, x_frac);
    }

    if (GAMMA_ENABLE)
        c00 = integer_gamma(c00);
    else if (GAMMA_DITHER)
        c00 = min(c00 + noise_get_partial_gamma_dither(), uvec3(0xff));

    FragColor = vec4(vec3(c00) / 255.0, 1.0);
}