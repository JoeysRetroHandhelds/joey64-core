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

#ifndef LOAD_SPAN_SETUP_H_
#define LOAD_SPAN_SETUP_H_

SpanSetup load_span_setup(uint index)
{
#if TB
	int b = int(index) * 4;
	ivec4 e = texelFetch(tb_span, b + 2);
	ivec4 t = texelFetch(tb_span, b + 3);
	return SpanSetup(texelFetch(tb_span, b), texelFetch(tb_span, b + 1),
			u16x4(unpack_mem_u16(e.x, 0), unpack_mem_u16(e.x, 1), unpack_mem_u16(e.y, 0), unpack_mem_u16(e.y, 1)),
			u16x4(unpack_mem_u16(e.z, 0), unpack_mem_u16(e.z, 1), unpack_mem_u16(e.w, 0), unpack_mem_u16(e.w, 1)),
			t.x, t.y, t.z, i16(unpack_mem_i16(t.w, 0)), u16(unpack_mem_u16(t.w, 1)));
#elif SMALL_TYPES && !NO_STORAGE_8BIT
	return span_setups.elems[index];
#else
#if NO_STORAGE_16BIT
	uvec2 xl = span_setups.elems[index].xleft;
	uvec2 xr = span_setups.elems[index].xright;
	uint lv = span_setups.elems[index].lodlength_valid_line;
	return SpanSetup(
			span_setups.elems[index].rgba,
			span_setups.elems[index].stzw,
			u16x4(unpack_mem_u16(xl.x, 0), unpack_mem_u16(xl.x, 1), unpack_mem_u16(xl.y, 0), unpack_mem_u16(xl.y, 1)),
			u16x4(unpack_mem_u16(xr.x, 0), unpack_mem_u16(xr.x, 1), unpack_mem_u16(xr.y, 0), unpack_mem_u16(xr.y, 1)),
			span_setups.elems[index].interpolation_base_x,
			span_setups.elems[index].start_x,
			span_setups.elems[index].end_x,
			i16(unpack_mem_i16(lv, 0)),
			u16(unpack_mem_u16(lv, 1)));
#else
	return SpanSetup(
			span_setups.elems[index].rgba,
			span_setups.elems[index].stzw,
			u16x4(uvec4(span_setups.elems[index].xleft)),
			u16x4(uvec4(span_setups.elems[index].xright)),
			span_setups.elems[index].interpolation_base_x,
			span_setups.elems[index].start_x,
			span_setups.elems[index].end_x,
			i16(span_setups.elems[index].lodlength),
			u16(span_setups.elems[index].valid_line));
#endif
#endif
}

#endif